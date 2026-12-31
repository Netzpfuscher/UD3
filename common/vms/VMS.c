/**
 * @file VMS.c
 * @brief Voice Modulation System implementation
 *
 * See VMS.h for function documentation.
 */

#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#include "FreeRTOS.h"
#include "SignalGenerator.h"

#include "VMS.h"
#include "VMSWrapper.h"

#include "DLL/include/DLL.h"
#include "MidiProcessor.h"
#include "task.h"
#include "semphr.h"
#include "utilH/include/util.h"
#include "tasks/tsk_cli.h"

static DLLObject * VMS_listHead = 0;

//Hard cap per voice: a malformed block graph must not grow without bound.
#define VMS_MAX_BLOCKS_PER_VOICE 64

static void VMS_removeBlockFromList(VMS_listDataObject * target);
static unsigned VMS_hasReachedThreshold(const VMS_Block_t * block, int32_t factor, int32_t targetFactor, int32_t param1);
//static int32_t VMS_getParam(VMS_Block_t * block, uint32_t voiceId, uint8_t param);
static uint32_t VMS_nextBlock(VMS_listDataObject * data, uint32_t blockSet);
static DIRECTION VMS_getThresholdDirection(const VMS_Block_t * block, int32_t param1);
static int32_t VMS_getParameter(uint8_t param, const VMS_Block_t * block, uint32_t voiceId, uint32_t outputId);
static unsigned VMS_calculateValue(VMS_listDataObject * data);

//When a block runs next: VMS_run runs it once the time is past nextRunTime, at the earliest on the next tick, so
//nextRunTime is one ms before the next run (it was now + periodMs: a block of N ms ran every N+1 ms). Never before
//now, so a block never runs twice in one VMS_run pass (blocks added during a pass are appended to the list it walks)
static inline uint32_t VMS_nextRunTime(uint32_t now, uint32_t periodMs){
    return now + (periodMs > 0 ? periodMs - 1 : 0);
}

//Blocks that run at once when they start: a JUMP (whatever its period) and a 0 ms delay. Started by a block during a
//VMS_run pass they run in that pass (VMS_run walks the list again for them), started from outside (a note-on) on the
//next pass. At most VMS_MAX_IMMEDIATE_PER_VOICE of them per voice and pass: more (a loop of jumps) wait for the next
//tick, so a block loop can't hang the VMS task
#define VMS_MAX_IMMEDIATE_PER_VOICE 16
static uint8_t VMS_immediateCount[SIGGEN_OUTPUTCOUNT][SIGGEN_VOICECOUNT];
static uint32_t VMS_inRun = 0;
static uint32_t VMS_immediatePending = 0;

static inline uint32_t VMS_runsAtOnce(const VMS_Block_t * block){
    return block->type == VMS_JUMP || (block->type == VMS_DELAY && block->periodMs == 0);
}

//may a block started now for this voice run at once?
static uint32_t VMS_grantImmediate(uint32_t output, uint32_t voiceId){
    if(!VMS_inRun) return 1;
    if(output >= SIGGEN_OUTPUTCOUNT || voiceId >= SIGGEN_VOICECOUNT) return 0;
    if(VMS_immediateCount[output][voiceId] >= VMS_MAX_IMMEDIATE_PER_VOICE) return 0;
    VMS_immediateCount[output][voiceId]++;
    VMS_immediatePending = 1;
    return 1;
}

//the block math runs in 64 bits and saturates: in 32 bits value x factor overflowed above about 2.1 x unity
static inline int32_t VMS_saturate(int64_t value){
    if(value > INT32_MAX) return INT32_MAX;
    if(value < INT32_MIN) return INT32_MIN;
    return (int32_t)value;
}

SemaphoreHandle_t vmsSemaphore = NULL;

void VMS_init(){
    //initialise the block list
    vmsSemaphore = xSemaphoreCreateMutex(); //priority inheritance: the MIDI task (prio 2) holds it, kills wait for it
            
    VMS_listHead = DLL_create();
}

void VMS_run(){ 
    //get acces permission to the VMS objects
    VMS_getSemaphore();
    
    memset(VMS_immediateCount, 0, sizeof(VMS_immediateCount));
    VMS_inRun = 1;

    //step through the list of blocks. Again while blocks were started to run at once (a jump after a jump): the walk
    //may already be past the end of the list when they are appended. The later walks run only those
    uint32_t firstWalk = 1;
    do{
        VMS_immediatePending = 0;
        DLLObject * currObject = VMS_listHead->next;

        while(currObject != VMS_listHead){
            VMS_listDataObject * currBlock = currObject->data;

            //calculate the next object to be processed before VMS_calculateValue might free the current one
            currObject = currObject->next;

            //do we need to run the block?
            if((firstWalk || currBlock->immediate) && (int32_t)(VMSW_GET_TIME_MS() - currBlock->nextRunTime) > 0){ //wrap-safe
                //update the next run time
                currBlock->nextRunTime = VMS_nextRunTime(VMSW_GET_TIME_MS(), currBlock->periodMs);
                currBlock->immediate = 0;

                //yes :) lets do so then
                VMS_calculateValue(currBlock);
            }
        }
        firstWalk = 0;
    }while(VMS_immediatePending);

    VMS_inRun = 0;

    //and return it for other tasks
    VMS_returnSemaphore();
}

void VMS_getSemaphore(){
    if(vmsSemaphore == NULL) return;
    xSemaphoreTake(vmsSemaphore, portMAX_DELAY);
}

void VMS_returnSemaphore(){
    if(vmsSemaphore == NULL) return;
    xSemaphoreGive(vmsSemaphore);
}

void VMS_removeBlocksWithTargetVoice(uint32_t targetVoice){
    //check for blocks that do something with the targetVoice, if there are any: delete them 
    DLLObject * currObject = VMS_listHead->next;
    
    //step through the list
    while(currObject != VMS_listHead){
        VMS_listDataObject * currBlock = currObject->data;
        
        //calculate the next object to be processed before VMS_calculateValue might free the current one
        currObject = currObject->next;
        
        //does the index match?
        if(currBlock->targetVoiceIndex == targetVoice){
            //yep. Delete that block from ~existence~ the list (kekW)
            VMS_removeBlockFromList(currBlock);
        }
    }
}

uint32_t VMS_isBlockValid(const VMS_Block_t * block){
    //was a NULL pointer given or is the block in unfilled memory?
    if(block == NULL || block->flags == VMS_FLAG_BLOCK_INVALID) return 0;
    
    
    //check for weird PSOC flash being 0 without initialisation
    if(block->flags == 0 && block->type == 0) return 0;
    
    //TODO we should probably make this test more things than just for memory being 0xffffffff
    return 1;
}

static uint32_t VMS_addBlockToListEx(const VMS_Block_t * block, uint32_t output, uint32_t voiceId, uint32_t auxiliary);

uint32_t VMS_addBlockToList(const VMS_Block_t * block, uint32_t output, uint32_t voiceId){
    return VMS_addBlockToListEx(block, output, voiceId, 0);
}

uint32_t VMS_addAuxiliaryBlockToList(const VMS_Block_t * block, uint32_t output, uint32_t voiceId){
    return VMS_addBlockToListEx(block, output, voiceId, 1);
}

static uint32_t VMS_addBlockToListEx(const VMS_Block_t * block, uint32_t output, uint32_t voiceId, uint32_t auxiliary){
    //add a block to the dll

    //is it valid?
    if(block == NULL || block->flags == VMS_FLAG_BLOCK_INVALID) return 0;
    if(VMS_listHead == NULL) return 0;

    //refuse to grow a single voice beyond the hard cap (also breaks block cycles)
    uint32_t activeBlocks = 0;
    DLLObject * currObject = VMS_listHead->next;
    while(currObject != VMS_listHead){
        VMS_listDataObject * currBlock = (VMS_listDataObject *)currObject->data;
        if(currBlock->targetOutputIndex == output && currBlock->targetVoiceIndex == voiceId){
            if(++activeBlocks >= VMS_MAX_BLOCKS_PER_VOICE) return 0;
        }
        currObject = currObject->next;
    }
    
    //allocate and initialize memory
    VMS_listDataObject * data = pvPortMalloc(sizeof(VMS_listDataObject));
    if(data == NULL) return 0;
    memset(data, 0, sizeof(VMS_listDataObject));
    
    data->block = block;
    data->targetOutputIndex = output;
    data->targetVoiceIndex = voiceId;
    data->periodMs = block->periodMs;
    data->auxiliary = auxiliary;
    uint32_t now = VMSW_GET_TIME_MS();
    //a delay checks every ms (the note-off during the wait, the end of the wait)
    if(block->type == VMS_DELAY){
        data->waitUntil = now + block->periodMs;
        data->periodMs = 1;
    }
    if(VMS_runsAtOnce(block)){
        //at once (due already), or on the next tick when the voice has used up its runs at once in this pass
        if(VMS_grantImmediate(output, voiceId)){
            data->nextRunTime = now - 1;
            data->immediate = 1;
        }else{
            data->nextRunTime = now;
        }
    }else{
        data->nextRunTime = VMS_nextRunTime(now, data->periodMs);
    }
    
    //does the block have some custom data associated with it? If so allocate that as well
    switch(block->type){
        case VMS_SIN:
            data->data = pvPortMalloc(sizeof(SINE_DATA));
            if(data->data == NULL){
                vPortFree(data);
                return 0;
            }
            memset(data->data, 0, sizeof(SINE_DATA));
            break;
        default:
            break;
    }
    
    //add it to the list
    DLL_add(data, VMS_listHead);
    return 1;
}

void VMS_killBlocks(){
    //step through the list and KILL EVERYTHING
    DLLObject * currObject = VMS_listHead->next;
    
    while(currObject != VMS_listHead){
        VMS_listDataObject * currBlock = (VMS_listDataObject *) currObject->data;
        
        //calculate the next object to be processed before VMS_calculateValue might free the current one
        currObject = currObject->next;
        
        VMS_removeBlockFromList(currBlock);
    }
}

static unsigned VMS_hasReachedThreshold(const VMS_Block_t * block, int32_t factor, int32_t targetFactor, int32_t param1){
    //check if the block has reached its target value
    
    //is it a VMS_JUMP block? If so just return 1, as it immediately sets the target value anyway
    if(block->type == VMS_JUMP) return 1;
    
    //add a special case for compatibility with old vms blocks:
    //is this an old portamento block? That was a linear one with parameter 1 (aka m/steepness) variable and sourced from ptime
    //first check if p1 is even variable
    if(block->flags & VMS_FLAG_ISVARIABLE_PARAM1){
        //is the source pTime (the scale code bits masked)? If so just say we reached the end of the block
        if((KNOWN_VALUE)((uint32_t)block->param1 & VMS_RANGE_SOURCE_MASK) == pTime) return 1;
    }
    
    //check for threshold direction and return accordingly
    switch(VMS_getThresholdDirection(block, param1)){
        case RISING:
            return factor >= targetFactor;
        case FALLING:
            return factor <= targetFactor;
        case NONE:
            return 0;
        case ANY:
            return 0;
    }
    
    return 1;
}

//remove and free data of a block
static void VMS_removeBlockFromList(VMS_listDataObject * target){
    //UART_print("removing block 0x%08x\r\n", target);
    //does the block have custom data? By the pointer, not the block type: the block in flash can be rewritten
    if(target->data != NULL) vPortFree(target->data);
    
    //remove the block from the list
    DLL_removeData(target, VMS_listHead);
    
    //free the data
    vPortFree(target);
}

//does the voice have a running block (any block if block == NULL)? The automatic portamento block never counts: it
//neither keeps a voice sounding nor watches for the note-off
static uint32_t VMS_voiceHasBlock(uint32_t outputId, uint32_t voiceId, const VMS_Block_t * block){
    DLLObject * currObject = VMS_listHead->next;
    while(currObject != VMS_listHead){
        VMS_listDataObject * currBlock = (VMS_listDataObject *) currObject->data;
        if(currBlock->targetOutputIndex == outputId && currBlock->targetVoiceIndex == voiceId && !currBlock->auxiliary
                && (block == NULL || currBlock->block == block)) return 1;
        currObject = currObject->next;
    }
    return 0;
}

//is the note of the voice still held (key down, or released while the sustain pedal is down)?
static uint32_t VMS_isNoteHeld(uint32_t outputId, uint32_t voiceId){
    return VMSW_isVoiceOn(outputId, voiceId)
        || MidiProcessor_getCCValue(VMSW_getSrcChannel(outputId, voiceId), MIDI_CC_SUSTAIN_PEDAL) >= 0x40;
}

//Optional hook, called right before the safety net below silences a voice (with the block that ran last, NULL if
//none): the PC preview (Teslaterm's ud3synth) defines it to warn about maps that leave a note sounding. Empty on the coil
#ifndef VMS_ON_VOICE_SILENCED
#define VMS_ON_VOICE_SILENCED(outputId, voiceId, block) ((void) (block))
#endif

//silences a voice that has no block left after its note ended, and sets its volume to 0 so VMSW_getNextVoice sees it
//as free. Not a voice with a pulse-counted burst: the burst ends the note (its remaining pulses play, then the voice is
//free, VMSW_endWithBurst), it is no stuck note
static void VMS_silenceVoice(uint32_t outputId, uint32_t voiceId, const VMS_Block_t * block){
    if(VMSW_endWithBurst(outputId, voiceId)) return;
    VMS_ON_VOICE_SILENCED(outputId, voiceId, block);
    VMSW_setKnownValue(volume, 0, outputId, voiceId);
    SigGen_setVoiceVMS(voiceId, 0, 0, 0, 0, 0, 0, 0);
}

//Returns 1 when the voice must be silenced after the caller's last write: a chain ended after the note ended and the
//voice has no block left (VMS_calculateValue writes the block's target value after this, which would switch it on again)
static uint32_t VMS_nextBlock(VMS_listDataObject * data, uint32_t blockSet){
    //UART_print("loading next block for data 0x%08x\r\n", data);
    //load the next block
    
    uint32_t outputId = data->targetOutputIndex;
    uint32_t voiceId = data->targetVoiceIndex;
    const VMS_Block_t * block = data->block;
    
    //which one of the two sets do we need?
    if(blockSet == VMS_BLOCKSET_NEXTBLOCKS){
        //check if our block is a sustain block
        if(block->flags & VMS_FLAG_ISBLOCKPERSISTENT){
            //yes! that means it will not be removed just by the threshold being reached. Return so VMS_removeBlockFromList will not be called and the block can keep running
            //also we must make sure no next blocks get loaded as the list will explode otherwise ;)
            return 0;
        }
        
        //step through the nextBlock indices
        uint32_t added = 0;
        for(uint32_t c = 0; c < VMS_MAX_BRANCHES; c++){ //kekW
            //is there another block to load?
            if(block->nextBlocks[c] != VMS_BLOCKID_INVALID){
                //add new block to the list
                added += VMS_addBlockToList(VMSW_getBlockPtr(block->nextBlocks[c]), outputId, voiceId);
            }else{
                break;
            }
        }
        
        //The chain ends here (no next block, or none could be started). While the note is held (or for a NORMAL block,
        //which reacts to the note-off itself) this block stays as the voice's note-off watcher: without it no block sees
        //the note-off, no release, the note keeps its last value
        if(added == 0 && (block->behavior == NORMAL || VMS_isNoteHeld(outputId, voiceId))){
            data->finished = 1;
            //a jump's or a delay's period is no wait: as the watcher it checks the note-off every ms
            if(block->type == VMS_JUMP || block->type == VMS_DELAY){
                data->periodMs = 1;
                data->nextRunTime = VMS_nextRunTime(VMSW_GET_TIME_MS(), 1);
            }
            return 0;
        }
    }else{
        //offblocks... no need to check for VMS_SUSTAIN_BLOCK_UNTIL_NOTEOFF, as a inverted note-event (so noteOff for a normal block or noteOn for an inverted one) always kills the block
        if(block->offBlock != 0 && block->offBlock != VMS_BLOCKID_INVALID){
            //add new block to the list. Parallel branches sharing one release start it once: every instance would
            //step the release again (N branches = N times as fast)
            const VMS_Block_t * offBlock = VMSW_getBlockPtr(block->offBlock);
            if(offBlock != NULL && !VMS_voiceHasBlock(outputId, voiceId, offBlock)){
                VMS_addBlockToList(offBlock, outputId, voiceId);
            }
        }
    }
    
    //remove the current block. This won't get called if return is called in the block->nextBlocks[c] == VMS_SUSTAIN_BLOCK_UNTIL_NOTEOFF statement earlier!
    VMS_removeBlockFromList(data);
    
    //Not while other blocks of the voice still run (a branch without an off block used to cut the release of the others)
    if(VMS_voiceHasBlock(outputId, voiceId, NULL)) return 0;

    //The note-off took the voice's last block and no release started (none set, an empty or unknown block id, block
    //cap or heap full): silence the voice
    if(blockSet == VMS_BLOCKSET_OFFBLOCK){
        VMS_silenceVoice(outputId, voiceId, block);
        return 0;
    }

    //A chain ended after the note ended (e.g. a release that stops above 0): the caller silences the voice
    return 1;
}

static unsigned VMS_calculateValue(VMS_listDataObject * data){
    //run VMS calculations
    uint32_t outputId = data->targetOutputIndex;
    uint32_t voiceId = data->targetVoiceIndex;
    const VMS_Block_t * block = data->block;

    //the automatic portamento block glides through the release, but stops without writing once the note has ended and
    //the voice has no envelope block left (silenced, or about to be: a write would switch the voice on again)
    if(data->auxiliary && !VMSW_isVoiceOn(outputId, voiceId) && !VMS_voiceHasBlock(outputId, voiceId, NULL)){
        VMS_removeBlockFromList(data);
        return 0;
    }

    //first check if the block needs to be killed because of a noteOff/noteOn event
    if(block->behavior == NORMAL && !data->auxiliary){
        if(MidiProcessor_getCCValue(VMSW_getSrcChannel(outputId, voiceId), MIDI_CC_SUSTAIN_PEDAL) < 0x40 && !VMSW_isVoiceOn(outputId, voiceId)){
            VMS_nextBlock(data, 0);
            return 0;
        }
    }
    
    //chain ended while the key was held: nothing to compute, only the note-off check above. An INVERTED block (no
    //note-off check above) ends itself when the note ends
    if(data->finished){
        if(block->behavior != NORMAL && !VMS_isNoteHeld(outputId, voiceId)){
            VMS_removeBlockFromList(data);
            if(!VMS_voiceHasBlock(outputId, voiceId, NULL)) VMS_silenceVoice(outputId, voiceId, block);
        }
        return 0;
    }

    //a delay changes no value: once its time is up it starts its next blocks like a block that reached its target. A
    //persistent one never does (VMS_nextBlock keeps it running), it only waits for the note-off
    if(block->type == VMS_DELAY){
        if((int32_t)(VMSW_GET_TIME_MS() - data->waitUntil) < 0) return 1;
        if(VMS_nextBlock(data, VMS_BLOCKSET_NEXTBLOCKS)) VMS_silenceVoice(outputId, voiceId, block);
        return 0;
    }

    //get parameters for calculation. Could be computed from KnownValues
    int32_t param1 = VMS_getParameter(1, block, outputId, voiceId);
    int32_t param2 = VMS_getParameter(2, block, outputId, voiceId);
    int32_t param3 = VMS_getParameter(3, block, outputId, voiceId);
    int32_t targetFactor = VMS_getParameter(4, block, outputId, voiceId);
    
    //get current factor
    int32_t currFactor = VMSW_getCurrentFactor(block->target, outputId, voiceId);
    
    SINE_DATA * d = NULL;
    int64_t currFactorDiff;
    
    //calculate values
    switch(block->type){
        case VMS_EXP:
            //is the exp function increasing the value (aka. is the coefficient larger than 1)?
            if(param1 > 1000 && currFactor < 1000){
                //yes! now we need to make sure, that starting from a very low currentFactor doesn't take forever (or even infinitely long if currFactor == 0)
                //set factor to 1000 (0.001)
                currFactor = 1000;
            }
            currFactor = VMS_saturate(((int64_t)currFactor * param1) / 1000);
            
            //a falling curve ends at 0 below 0.5 %. Only for falling ones (param1 < 5000 also zeroed rising curves with a
            //factor below x5 that start below 0.5 %, like the volume at note start: they never rose)
            if(param1 < 1000 && currFactor < 5000){
                currFactor = 0;
            }
            
            break;
            
        case VMS_EXP_INV:
            currFactorDiff = (int64_t)targetFactor - currFactor;
            if(currFactorDiff < 0) currFactorDiff = -currFactorDiff;
            currFactorDiff = (currFactorDiff * param1) / 1000;
            if(currFactorDiff < 10000){
                currFactorDiff = 0;
            }
            currFactor = VMS_saturate((int64_t)targetFactor - currFactorDiff);
            break;
            
        case VMS_LIN:
            currFactor = VMS_saturate((int64_t)currFactor + param1);
            
            break;
        case VMS_SIN:
            d = (SINE_DATA *) data->data;
            if(d == NULL) break; //became a sine block after it started (flash rewritten)
            d->currCount += param3;
            if(d->currCount > 0xff) d->currCount = -0xff;
            currFactor = VMS_saturate(((int64_t)param1 * qSin(d->currCount)) / 1000 + param2);
            if(currFactor < 0) currFactor = 0;
            break;
        case VMS_JUMP:
            currFactor = targetFactor;
            break;
        case VMS_DELAY: //handled above
        case VMS_INVALID:
            break;
    }
    
    //did the factor reach the designated target threshold?
    if(VMS_hasReachedThreshold(block, currFactor, targetFactor, param1)){
        currFactor = targetFactor;

        //the automatic portamento block: write the end of the glide and go, no next block, never silences
        if(data->auxiliary){
            VMSW_setKnownValue(block->target, currFactor, outputId, voiceId);
            VMS_removeBlockFromList(data);
            return 0;
        }

        //yeah, load the next block
        uint32_t silence = VMS_nextBlock(data, 1);
        VMSW_setKnownValue(block->target, currFactor, outputId, voiceId);
        //the note's last chain ended after the note ended (e.g. a release stopping above 0): don't leave it sounding
        if(silence) VMS_silenceVoice(outputId, voiceId, block);
        return 0;
    }
    
    //and finally write the new value to the buffer
    VMSW_setKnownValue(block->target, currFactor, outputId, voiceId);
    return 1;
}

//A variable parameter's source and range (RangeParameters), decoded with shifts so the layout doesn't depend on the
//compiler's bit-field order: bits 0-5 source, 6-7 scale code, 8-19 range start, 20-31 range end (both signed)
typedef struct {
    KNOWN_VALUE source;
    uint32_t scale;
    int32_t rangeStart;
    int32_t rangeEnd;
} VMS_Range_t;

static VMS_Range_t VMS_decodeRange(int32_t raw){
    uint32_t bits = (uint32_t)raw;
    VMS_Range_t range;
    range.source = (KNOWN_VALUE)(bits & VMS_RANGE_SOURCE_MASK);
    range.scale = (bits >> VMS_RANGE_SCALE_SHIFT) & 0x3;
    range.rangeStart = (int32_t)(bits << 12) >> 20; //bits 8-19, sign-extended
    range.rangeEnd = (int32_t)bits >> 20;            //bits 20-31, sign-extended
    return range;
}

//factor of a scale code: 0 = x1 (raw), 1 = x1000, 2 = x10000, 3 = reserved (x1)
static int64_t VMS_rangeScaleFactor(uint32_t scale){
    switch(scale){
        case VMS_RANGE_SCALE_1000: return 1000;
        case VMS_RANGE_SCALE_10000: return 10000;
        default: return 1;
    }
}

//Load a parameter from the block, or compute it from a known value if the flag is set for it. Range-mapped sources
//(freqCurrent, circ1-4 with start != end, CC 5, CC 102-119) give rangeStart + slope x source / N, multiplied by the scale
//code's factor (in 64 bits, saturated): a 12 bit range can reach factor values (x1000) or more (x10000). Other sources
//are returned as they are (the scale doesn't apply)
static int32_t VMS_getParameter(uint8_t param, const VMS_Block_t * block, uint32_t outputId, uint32_t voiceId){
    int32_t raw;
    uint32_t variable;
    
    switch(param){
        case 1: raw = block->param1; variable = block->flags & VMS_FLAG_ISVARIABLE_PARAM1; break;
        case 2: raw = block->param2; variable = block->flags & VMS_FLAG_ISVARIABLE_PARAM2; break;
        case 3: raw = block->param3; variable = block->flags & VMS_FLAG_ISVARIABLE_PARAM3; break;
        case 4: raw = block->targetFactor; variable = block->flags & VMS_FLAG_ISVARIABLE_TARGETFACTOR; break;
        default: return 0; //out of range parameter access
    }
    if(!variable) return raw;
    
    VMS_Range_t range = VMS_decodeRange(raw);
    KNOWN_VALUE source = range.source;
    int32_t slope = range.rangeEnd - range.rangeStart;
    
    int32_t ret = 0;
    
    //read out value and map it to the range
    if(source == freqCurrent){
        ret = range.rangeStart + (slope * VMSW_getKnownValue(freqCurrent, outputId, voiceId)) / 200000;
        
    }else if(source >= circ1 && source <= circ4){
        //no range: the value as it is
        if(slope == 0) return VMSW_getKnownValue(source, outputId, voiceId);
        ret = range.rangeStart + (slope * (VMSW_getKnownValue(source, outputId, voiceId) >> 4)) / 62500;
        
    }else if((source >= CC_102 && source <= CC_119) || source == CC_5){
        ret = range.rangeStart + (slope * VMSW_getKnownValue(source, outputId, voiceId)) / 127;
        
    //any other parameter doesn't need custom scaling. We can just return them right away
    }else{
        return VMSW_getKnownValue(source, outputId, voiceId);
    }
    
    if(range.scale == VMS_RANGE_SCALE_1) return ret;
    return VMS_saturate((int64_t)ret * VMS_rangeScaleFactor(range.scale));
}

static DIRECTION VMS_getThresholdDirection(const VMS_Block_t * block, int32_t param1){
    //get the direction in which the threshold needs to be checked depending on the type of block, and the parameter 1
    switch(block->type){
        case VMS_EXP:
            if(param1 > 1000){
                return RISING;
            }else{
                return FALLING;
            }
            break;
        case VMS_EXP_INV:
            if(param1 > 1000){
                return FALLING;
            }else{
                return RISING;
            }
            break;
        case VMS_LIN:
            if(param1 > 0){
                return RISING;
            }else{
                return FALLING;
            }
            break;
        case VMS_SIN:
            return NONE;
            break;
        default:
            return 0;
    }
}

//convert a block to or from the old format, needed for communication with the legacy software :/
void VMS_convertToLegacyBlock(VMS_LEGAYBLOCK_t * dst, VMS_Block_t * src){
    //this needs to be set by the calling function as the index of the block that this is coming from
    dst->uid = 0;   
    
    //set the indices of the next blocks. This would have been a pointer whenever the block was in flash, but unlinked to be an index for transfer to the config software, thats why we can just use the index we use now directly
    for(uint32_t i = 0; i < VMS_MAX_BRANCHES; i ++){
        //is the block a sustain block? If so we need to do some magic number foo... yay -.-
        if(src->flags & VMS_FLAG_ISBLOCKPERSISTENT){
            //set all nextBlocks to VMS_DIE (a magic number), which used to indicate a sustain block
            dst->nextBlocks[i] = VMS_DIE;
        }else{
            if(src->nextBlocks[i] == 0){
                dst->nextBlocks[i] = src->nextBlocks[i];
            }else if(src->nextBlocks[i] == VMS_BLOCKID_INVALID){
                dst->nextBlocks[i] = VMS_BLOCKID32_INVALID;
            }else{
                dst->nextBlocks[i] = src->nextBlocks[i]+1;
            }
        }
    }
    
    //same with the offBlock pointer
    if(src->offBlock == 0){
        dst->offBlock = src->offBlock;
    }else if(src->offBlock == VMS_BLOCKID_INVALID){
        dst->offBlock = VMS_BLOCKID32_INVALID;
    }else{
        dst->offBlock = src->offBlock+1;
    }
    
    //these stayed the same, though some data widths are different so no memcpy
    dst->behavior = src->behavior;
    dst->type = src->type;
    dst->target = src->target;
    
    dst->targetFactor = src->targetFactor;
    dst->param1 = src->param1;
    dst->param2 = src->param2;
    dst->param3 = src->param3;
    
    //TODO maybe mask out the newly added flags to not confuse the old software?
    dst->flags = src->flags;
    
    //this was a legacy option even in the old software... should not be necessary anymore
    dst->thresholdDirection = NONE;
    
    //convert to the new time scale
    dst->period = src->periodMs * 1000;
    
}

/*void VMS_convertFromLegacyBlock(VMS_Block_t * dst, VMS_LEGAYBLOCK_t * src){
    VMS_convertFromLegacyBlockWith63Bytes(dst, src);
    
    //copy the remaining byte into the flags, but make sure we don't overwrite any of our newly added ones
    //TODO verify this idea... maybe we don't even need this. This function is dead code anyway btw :/
    dst->flags &= 0x7fffffff;
    dst->flags |= src->flags & 0x7fffffff;
}*/

void VMS_convertFromLegacyBlockWith63Bytes(VMS_Block_t * dst, VMS_LEGAYBLOCK_t * src){
    uint32_t isSustainBlock = 0;
    
    //set the indices of the next blocks. This would have been a pointer whenever the block was in flash, but unlinked to be an index for transfer to the config software, thats why we can just use the index we use now directly
    for(uint32_t i = 0; i < VMS_MAX_BRANCHES; i ++){
        //did we already find one VMS DIE ID?
        if(isSustainBlock){
            //yes, just write the nextBlock ID as invalid and go on
            dst->nextBlocks[i] = VMS_BLOCKID_INVALID;
            continue;
        }
        
        //check for the magic number for sustain blocks
        if(src->nextBlocks[i] == VMS_DIE){
            isSustainBlock = 1;
            dst->nextBlocks[i] = VMS_BLOCKID_INVALID;
            continue;
        }
        
        if(src->nextBlocks[i] == 0 || src->nextBlocks[i] == VMS_BLOCKID32_INVALID){
            dst->nextBlocks[i] = VMS_BLOCKID_INVALID;
        }else{
            dst->nextBlocks[i] = src->nextBlocks[i]-1;
        }
    }
    
    //same with the offBlock pointer
    if(src->offBlock == 0 || src->offBlock == VMS_BLOCKID_INVALID){
        dst->offBlock = src->offBlock & 0xffff;
    }else{
        dst->offBlock = src->offBlock-1;
    }
    
    //these stayed the same, though some data widths are different so no memcpy
    dst->behavior = src->behavior;
    dst->type = src->type;
    dst->target = src->target;
    
    dst->targetFactor = src->targetFactor;
    dst->param1 = src->param1;
    dst->param2 = src->param2;
    dst->param3 = src->param3;
    
    //here is the workaround. We convert the uint32_t flags field to an array of four uint8_t, then only access the first three of that
    uint8_t * flagsBytes = (uint8_t *)&src->flags;
    dst->flags = flagsBytes[0] | (flagsBytes[1] << 8) | (flagsBytes[2] << 16);
    
    //did we get a sustain block?
    if(isSustainBlock){
        //yes, that means that the block is a sustain block. Set the flag to reflect this
        dst->flags |= VMS_FLAG_ISBLOCKPERSISTENT;
    }
    
    //convert to the new time scale and
    dst->periodMs = src->period / 1000;
}
