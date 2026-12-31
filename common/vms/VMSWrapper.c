/*
 * File:   VMSWrapper.c
 * Author: Thorb
 *
 * Created on 17 January 2023, 20:25
 */

/**
 * @file VMSWrapper.c
 * @brief VMS wrapper implementation
 *
 * See VMSWrapper.h for function documentation.
 */

#include "SignalGenerator.h"
#include "VMS.h"
#include "FreeRTOS.h"
#include "task.h"
#include "VMSWrapper.h"
#include "MidiProcessor.h"
#include "VMSDefaults.h"
#include "NoteMapper.h"
#include "interrupter.h"
#include "cli_common.h"
#include "helper/nvm.h"
#include "TTerm.h"
#include "tasks/tsk_cli.h"

static VMS_VoiceData_t ** voiceData;

static uint32_t VMSW_getNextVoice(uint32_t note, uint32_t output, uint32_t channel);
static void VMSW_task(void * params);

static uint32_t blockMemBlockCount = BLOCKMEM_SIZE/sizeof(VMS_Block_t);

/*
 * Portamento: where a note glides from. Per output and MIDI channel, not per voice: the next note often gets another
 * voice (VMSW_getNextVoice), and with legato its note-on comes before the old note's note-off. A note-on event
 * (VMSW_beginNoteOn) numbers the voices it starts; the next one on the channel glides from the voice of the same map
 * entry (layer) of the event before: from its current glide position if it still sounds, else from its pitch. If that
 * voice was taken by another note meanwhile, layer 0 falls back to the previous event's pitch, other layers don't glide.
 * With porta_mode 1 a note glides only if the previous note on the channel is still held (key or sustain pedal) or was
 * released at most the glide time ago (VMSW_glideConnected); the note-off is kept per event, so it counts also when its
 * voice was taken meanwhile.
 */
typedef struct {
    uint32_t event;     //!< Current note-on event on the channel (0 = none yet)
    uint32_t prevEvent; //!< The note-on event before it
    uint32_t lastFreq;  //!< Pitch (dHz, without bend) of layer 0 of the current event
    uint32_t prevFreq;  //!< The same for the event before
    uint32_t eventOffTime; //!< When the current event's note was released (note-off, ms); valid with eventOff
    uint32_t prevOffTime;  //!< The same for the event before
    uint8_t eventNote;     //!< Note of the current event
    uint8_t prevNote;      //!< Note of the event before
    uint8_t eventOff;      //!< The current event's note-off came
    uint8_t prevOff;       //!< The event before's note-off came
    uint8_t eventOffPedal; //!< The sustain pedal was down at the current event's note-off
    uint8_t prevOffPedal;  //!< The same for the event before
} VMSW_ChannelGlide_t;

static VMSW_ChannelGlide_t channelGlide[SIGGEN_OUTPUTCOUNT][MIDI_CHANNELCOUNT];
static uint32_t noteOnEventCounter = 0;

static uint32_t VMSW_blockGraphTargets(uint32_t startBlockID, KNOWN_VALUE target);
static void VMSW_updateFrequency(VMS_VoiceData_t * vData);

uint32_t VMSW_getBlockMemSizeInBlocks(){
    return blockMemBlockCount;
}

VMS_VoiceData_t * VMSW_getVoiceData(){
    return voiceData[0];
}

void VMSW_init(){
    //add vms memory to conman
    
    voiceData = pvPortMalloc(sizeof(VMS_VoiceData_t *) * SIGGEN_OUTPUTCOUNT);
    for(uint32_t i = 0; i < SIGGEN_OUTPUTCOUNT; i++){
        voiceData[i] = pvPortMalloc(sizeof(VMS_VoiceData_t) * SIGGEN_VOICECOUNT);
        
        //clear memory
        memset(voiceData[i], 0, sizeof(VMS_VoiceData_t) * SIGGEN_VOICECOUNT);
    }
    
    VMS_init();
    
    xTaskCreate(VMSW_task, "VMS Task", configMINIMAL_STACK_SIZE+256, NULL, tskIDLE_PRIORITY + 3, NULL);
}

static void VMSW_task(void * params){
    while(1){
        //run VMS service
        
        //does the synth mode require vms?
        if(param.synth == SYNTH_MIDI){
            //yes => run it
            VMS_run();
        }else{
            //no => save some cpu cycles
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        vTaskDelay(1);
    }
}

void VMSW_stopNote(uint32_t output, uint32_t note, uint32_t channel){
    if(output >= SIGGEN_OUTPUTCOUNT) return;
    
    VMS_getSemaphore();
    //portamento (porta_mode 1): when the note of the previous / current note-on event was released. The older event
    //first: with the same note twice the first note-off ends the first one
    if(channel < MIDI_CHANNELCOUNT){
        VMSW_ChannelGlide_t * glide = &channelGlide[output][channel];
        uint8_t pedal = MidiProcessor_getCCValue(channel, MIDI_CC_SUSTAIN_PEDAL) >= 0x40;
        if(glide->prevEvent != 0 && !glide->prevOff && glide->prevNote == note){
            glide->prevOff = 1;
            glide->prevOffTime = xTaskGetTickCount();
            glide->prevOffPedal = pedal;
        }else if(glide->event != 0 && !glide->eventOff && glide->eventNote == note){
            glide->eventOff = 1;
            glide->eventOffTime = xTaskGetTickCount();
            glide->eventOffPedal = pedal;
        }
    }
    //find which voice is playing the note (if one is even doing that...)
    for(uint32_t currVoice = 0; currVoice < SIGGEN_VOICECOUNT; currVoice++){
        //does the channel and the note match? If so => clear the note on bit, VMS should to the rest
        if(voiceData[output][currVoice].on && voiceData[output][currVoice].sourceChannel == channel && voiceData[output][currVoice].sourceNote == note){ 
            voiceData[output][currVoice].on = 0;
        }
    }
    VMS_returnSemaphore();
}

//the frequency a voice's glide is at (dHz, without bend and frequency factor). Only note ranges with portamento enabled
//glide: elsewhere a block on portamento only sets a value that can be read as a source
static int64_t VMSW_glidePosition(const VMS_VoiceData_t * vData){
    if(vData->portamentoCurrent == 0 || !(vData->flags & MAP_ENA_PORTAMENTO)) return vData->freqTarget;
    return (int64_t)vData->freqTarget + (((int64_t)vData->freqLast - (int64_t)vData->freqTarget) * vData->portamentoCurrent) / VMS_UNITY_FACTOR;
}

//where a new note of this channel and map entry glides from (dHz), 0 = nowhere (first note on the channel)
static uint32_t VMSW_glideOrigin(uint32_t output, uint32_t channel, uint32_t layer){
    VMSW_ChannelGlide_t * glide = &channelGlide[output][channel];
    if(glide->prevEvent == 0) return 0;

    for(uint32_t currVoice = 0; currVoice < SIGGEN_VOICECOUNT; currVoice++){
        VMS_VoiceData_t * vData = &(voiceData[output][currVoice]);
        if(vData->noteOnEvent != glide->prevEvent || vData->layer != layer || vData->sourceChannel != channel) continue;

        //still sounding (held, or in its release): from where its own glide is now
        if(VMSW_isVoiceActive(output, currVoice)){
            int64_t position = VMSW_glidePosition(vData);
            if(position < 1) position = 1;
            if(position > 100000) position = 100000;
            return (uint32_t)position;
        }
        return vData->freqTarget;
    }

    return layer == 0 ? glide->prevFreq : 0;
}

void VMSW_beginNoteOn(uint32_t output, uint32_t channel, uint32_t note){
    if(output >= SIGGEN_OUTPUTCOUNT || channel >= MIDI_CHANNELCOUNT) return;

    VMS_getSemaphore();
    VMSW_ChannelGlide_t * glide = &channelGlide[output][channel];
    if(++noteOnEventCounter == 0) noteOnEventCounter = 1; //0 means none
    glide->prevEvent = glide->event;
    glide->prevFreq = glide->lastFreq;
    glide->prevNote = glide->eventNote;
    glide->prevOff = glide->eventOff;
    glide->prevOffTime = glide->eventOffTime;
    glide->prevOffPedal = glide->eventOffPedal;
    glide->event = noteOnEventCounter;
    glide->eventNote = (uint8_t)note;
    glide->eventOff = 0;
    VMS_returnSemaphore();
}

//longest glide time the config parameter porta_max (glide time at CC 5 = 127) may set
#define VMSW_PORTAMENTO_MAX_TIME_MS 2000

//the glide time from the portamento time CC: CC x porta_max / 127 ms
static uint32_t VMSW_portamentoTimeMs(uint32_t channel){
    uint32_t maxTimeMs = configuration.porta_max;
    if(maxTimeMs > VMSW_PORTAMENTO_MAX_TIME_MS) maxTimeMs = VMSW_PORTAMENTO_MAX_TIME_MS;
    return (MidiProcessor_getCCValue(channel, MIDI_CC_PORTAMENTO_TIME) * maxTimeMs) / 127;
}

//the glide factor's change per VMS_PORTAMENTO_PERIOD_MS (5 ms) for the glide time from CC 5: a Linear block on
//portamento with that period and this slope glides in about the glide time (in whole periods; the slope is cut down,
//so the last bit can take one more period). A glide time under one period (and CC 0) is one step (a slope of 0 would
//never reach the end; the automatic glide doesn't start then, see VMSW_startNote)
static int32_t VMSW_portamentoSpeed(uint32_t channel){
    uint32_t timeMs = VMSW_portamentoTimeMs(channel);
    if(timeMs < VMS_PORTAMENTO_PERIOD_MS) return -VMS_UNITY_FACTOR;
    return -(int32_t)(((uint32_t)VMS_UNITY_FACTOR * VMS_PORTAMENTO_PERIOD_MS) / timeMs);
}

//porta_mode 1: does a new note follow the previous one on the channel? Yes while that note is held (its key, or the
//sustain pedal as in VMS_isNoteHeld) and for the glide time (read now) after it was released: at its note-off, or
//when the pedal went up if it was down then. Times are ms ticks, compared wrap-safe
static uint32_t VMSW_glideConnected(const VMSW_ChannelGlide_t * glide, uint32_t channel){
    if(!glide->prevOff) return 1;
    if(MidiProcessor_getCCValue(channel, MIDI_CC_SUSTAIN_PEDAL) >= 0x40) return 1;
    uint32_t released = glide->prevOffPedal ? MidiProcessor_getSustainUpTime(channel) : glide->prevOffTime;
    if(glide->prevOffPedal && (int32_t)(released - glide->prevOffTime) < 0) released = glide->prevOffTime;
    return (uint32_t)(xTaskGetTickCount() - released) <= VMSW_portamentoTimeMs(channel);
}

void VMSW_startNote(uint32_t output, uint32_t startBlockID, uint32_t sourceNote, uint32_t sourceChannel, uint32_t targetOnTime, uint32_t targetVolume, uint32_t targetFrequency, uint32_t flags, uint32_t baseVolume, uint32_t baseVelocity, uint32_t layer){
    //would the note even be on after this? If not just go back without doing anything
    // TEST (stereo): a note whose volume is 0 only because it is panned away from this coil still starts, silently, and
    // comes up when the pan moves towards the coil (VMSW_volumeChangeHandler). baseVolume is the map's volume before the
    // channel modifiers
    if(targetFrequency == 0 || baseVolume == 0) return;

    //we also need to make sure the target frequency is not too high. VMS can only scale frequencies up to 13.7kHz. We will limit at 10kHz just to be sure
    if(targetFrequency > 100000) return;

    if(output >= SIGGEN_OUTPUTCOUNT || sourceChannel >= MIDI_CHANNELCOUNT) return;

    //Held from choosing the voice until the start block is in the list: a kill from a higher priority task (MIN
    //synth command, CLI kill, watchdog) can't run in between and be undone by this note starting afterwards
    VMS_getSemaphore();

    VMSW_ChannelGlide_t * glide = &channelGlide[output][sourceChannel];

    //portamento: where from, and who glides. Read before a voice is reset (it might be the previous note's voice)
    uint32_t glideFrom = 0;
    uint32_t autoGlide = 0;
    if(flags & MAP_ENA_PORTAMENTO){
        glideFrom = VMSW_glideOrigin(output, sourceChannel, layer);
        if(glideFrom == targetFrequency) glideFrom = 0; //nothing to glide
        //porta_mode 1: only a note that follows the previous one glides (also with the map's own glide block: it
        //starts at factor 0 then, nothing to glide)
        if(glideFrom != 0 && configuration.porta_mode == 1 && !VMSW_glideConnected(glide, sourceChannel)) glideFrom = 0;

        if(glideFrom != 0 && !VMSW_blockGraphTargets(startBlockID, portamento)){
            //no portamento block in the map's blocks: the firmware's glide, unless the glide time is under one period
            //of the automatic block (CC 0 too): that would hold the previous pitch for a period and then jump. The
            //note starts on its pitch, as with CC 0. A map's own glide block decides itself (it may not use CC 5)
            if(VMSW_portamentoTimeMs(sourceChannel) < VMS_PORTAMENTO_PERIOD_MS){
                glideFrom = 0;
            }else{
                autoGlide = 1;
            }
        }
    }
    if(layer == 0) glide->lastFreq = targetFrequency;

    //find voice to play the sound
    uint32_t targetVoice = VMSW_getNextVoice(sourceNote, output, sourceChannel);

    VMS_VoiceData_t * vData = &(voiceData[output][targetVoice]);

    //yes, first remove all VMS blocks, then disable the siggen output
    VMS_removeBlocksWithTargetVoice(targetVoice);
    SigGen_setVoiceVMS(targetVoice, 0, 0, 0, 0, 0, 0, 0);

    //reset voice data
    memset(&voiceData[output][targetVoice], 0, sizeof(VMS_VoiceData_t));

    //this is already a factor, no factor value needed. Current value <=> currentFactor
    //portamento: the glide starts at the previous note's pitch (factor 1) and the map's portamento block or the
    //automatic one takes it to 0. Without a previous note (or with the portamento time 0) there is no glide
    vData->freqLast = glideFrom != 0 ? glideFrom : targetFrequency;
    vData->portamentoTarget = 0;
    vData->portamentoCurrent = glideFrom != 0 ? VMS_UNITY_FACTOR : 0;

    vData->freqTarget = targetFrequency;
    vData->freqFactor = 1000000;
    vData->flags = flags;
    vData->sourceChannel = sourceChannel; //vData was just cleared: pitch bend reads the channel from it

    //apply frequency effects (glide, pitch bend)
    VMSW_updateFrequency(vData);
    
    vData->volumeTarget = targetVolume;
    
    //TODO should we perhaps start this off at 0?
    vData->onTimeTarget = targetOnTime;
    vData->onTimeCurrent = targetOnTime;
    vData->onTimeFactor = 1000000;
    
    vData->noiseTarget = 35000; //TODO make this better? idk a fixed value here might be bad especially for low notes, as the period change is relatively minor in relation to the overall period, maybe make this depended on the freq
    
    vData->startTime = xTaskGetTickCount();
    vData->sourceChannel = sourceChannel;
    vData->sourceNote = sourceNote;
    
    vData->hypervoiceVolumeFactor = VMS_UNITY_FACTOR;
    
    //get the current volume from the factor. We need to scale this to prevent overflow :/
    if(vData->volumeTarget == MAX_VOL){
        //volume is max, no need to scale the volume, just write a scaled down version of the factor into the voice
        vData->hypervoiceVolumeCurrent = vData->hypervoiceVolumeFactor >> 4; //LOSSY the axual divisor should be 15.258...
    }else{
        vData->hypervoiceVolumeCurrent = (((uint32_t)vData->hypervoiceVolumeFactor>>4) *  vData->volumeTarget) / 62500; //62500 = 1000000 >> 4
    }
    
    vData->hypervoiceCount = 0;
    vData->hypervoicePhase = 0;
    
    vData->voiceIndex = targetVoice;
    
    vData->flags = flags;
    vData->baseVelocity = baseVelocity;
    vData->baseVolume = baseVolume;

    vData->noteOnEvent = glide->event;
    vData->layer = layer;

    vData->on = 1;

    SigGen_setVoiceVMS(targetVoice, 0, 0, 0, 0, 0, 0, 0);
    SigGen_setHyperVoiceVMS(targetVoice, 0, 0, 0, 0);
    //no pulse-counted burst from the voice's previous note (vData->burstLength was cleared above)
    SigGen_clearBurstVMS(targetVoice);

    VMS_addBlockToList(VMSW_getBlockPtr(startBlockID), output, targetVoice);
    if(autoGlide) VMS_addAuxiliaryBlockToList(VMSW_getBlockPtr(VMS_BLOCKID_DEFPORTAMENTO), output, targetVoice);
    VMS_returnSemaphore();
}

inline uint32_t VMSW_getSrcChannel(uint32_t output, uint32_t voice){
    return voiceData[output][voice].sourceChannel;
}

inline uint32_t VMSW_isVoiceOn(uint32_t output, uint32_t voice){
    return voiceData[output][voice].on;
}

inline uint32_t VMSW_isVoiceActive(uint32_t output, uint32_t voice){
    //a note that ended with a pulse-counted burst is free once the burst is over (or its voice is off)
    if(voiceData[output][voice].endsWithBurst
            && (SigGen_getBurstState(voice) != SIGGEN_BURST_RUNNING || !SigGen_isVoiceOn(voice))) return 0;
    return voiceData[output][voice].volumeCurrent > 0 || voiceData[output][voice].on;
}

uint32_t VMSW_endWithBurst(uint32_t output, uint32_t voice){
    if(output >= SIGGEN_OUTPUTCOUNT || voice >= SIGGEN_VOICECOUNT) return 0;
    if(SigGen_getBurstState(voice) == SIGGEN_BURST_NONE) return 0;
    voiceData[output][voice].endsWithBurst = 1;
    return 1;
}

uint32_t VMSW_isAnyVoiceOn(){
    for(uint32_t j = 0; j < SIGGEN_OUTPUTCOUNT; j++){
        for(uint32_t i = 0; i < SIGGEN_VOICECOUNT; i++){
            if(voiceData[j][i].on > 0) return 1;
        }
    }
    return 0;
}

inline const VMS_Block_t * VMSW_getBlockPtr(uint32_t index){
    if(index == VMS_BLOCKID_DEFATTACK) return &VMS_DEFAULT_ATTAC;
    if(index == VMS_BLOCKID_DEFSUSTAIN) return &VMS_DEFAULT_SUSTAIN;
    if(index == VMS_BLOCKID_DEFRELEASE) return &VMS_DEFAULT_RELEASE;
    if(index == VMS_BLOCKID_DEFPORTAMENTO) return &VMS_DEFAULT_PORTAMENTO;

    if(index >= blockMemBlockCount) return NULL;
    
    if(!VMS_isBlockValid(&NVM_blocks[index])) return NULL;
    
    //TODO readd block list pointer to nvm... it just makes things easier :3
    return &NVM_blocks[index];
}

int32_t VMSW_getKnownValue(KNOWN_VALUE ID, uint32_t output, uint32_t voiceId){
    //UART_print("get %d\r\n", ID);
    switch(ID){
        case maxOnTime:
            return configuration.max_tr_pw;
        case minOnTime:
            //the minimum ontime the signal generator keeps for a sounding note (min_music_pw, at most max_tr_pw), in us like maxOnTime
            {
                uint32_t minMusic = configuration.min_music_pw;
                if(minMusic > configuration.max_tr_pw) minMusic = configuration.max_tr_pw;
                return minMusic;
            }
        
        case otCurrent:
            return voiceData[output][voiceId].onTimeCurrent;
        case otTarget:
            return voiceData[output][voiceId].onTimeTarget;
        case otFactor:
            return voiceData[output][voiceId].onTimeFactor;
            
        //the values blocks modulate read as their current factor (1000000 = 100 %), like VMSW_getCurrentFactor.
        //They had no case here and read 0
        case onTime:
            return voiceData[output][voiceId].onTimeFactor;
        case volume:
            return voiceData[output][voiceId].volumeFactor;
        case frequency:
            return voiceData[output][voiceId].freqFactor;
        case noise:
            return voiceData[output][voiceId].noiseFactor;
            
        case volumeCurrent:
            return voiceData[output][voiceId].volumeCurrent;
        case volumeTarget:
            return voiceData[output][voiceId].volumeTarget;
        case volumeFactor:
            return voiceData[output][voiceId].volumeFactor;
            
        case freqCurrent:
            return voiceData[output][voiceId].freqCurrent;
        case freqTarget:
            return voiceData[output][voiceId].freqTarget;
        case freqFactor:
            return voiceData[output][voiceId].freqFactor;
        case pTime:
            //TODO!
            return 0;

        case portamento:
            return voiceData[output][voiceId].portamentoCurrent;
        case portamentoSpeed:
            return VMSW_portamentoSpeed(VMSW_getSrcChannel(output, voiceId));
        case CC_5:
            return MidiProcessor_getCCValue(VMSW_getSrcChannel(output, voiceId), MIDI_CC_PORTAMENTO_TIME);

        case circ1 ... circ4:
            return voiceData[output][voiceId].circ[ID - circ1];
            
        case HyperVoice_Volume:
            return voiceData[output][voiceId].hypervoiceVolumeFactor;
            
        case HyperVoice_Count:
            return voiceData[output][voiceId].hypervoiceCount;
            
        case HyperVoice_Phase:
            return voiceData[output][voiceId].hypervoicePhase;  //TODO? map to 0 - 0xff

        case burstLength:
            return voiceData[output][voiceId].burstLength;

        case CC_102 ... CC_119:
            //CC_102 is MIDI CC 102 (ID - CC_102 alone read CC 0..17: bank select, mod wheel, channel volume, pan, ...)
            return MidiProcessor_getCCValue(VMSW_getSrcChannel(output, voiceId), ID - CC_102 + 102);
        default:
            return 0;
    }
    return 0;
}

static uint32_t VMS_clamp_u32(uint64_t value){
    return (value > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)value;
}

void VMSW_setKnownValue(KNOWN_VALUE ID, int32_t value, uint32_t output, uint32_t voiceId){
    //precalculate voice data pointer, as this might be repeated multiple times in the following code otherwise
    VMS_VoiceData_t * vData = &(voiceData[output][voiceId]);
    
    //Modulation factors are unsigned; a negative value would wrap into a huge unsigned factor.
    if(value < 0) value = 0;
    
    switch(ID){
        //all other values can't be written by VMS
        default:
            return;
            
        case onTime:
            //update volume. ontime is no longer used up until the very last stage
            vData->onTimeFactor = value;
            
            vData->onTimeCurrent = VMS_clamp_u32(((uint64_t)((uint32_t)value>>4) *  vData->onTimeTarget) / 62500); //62500 = 1000000 >> 4
            
            //update siggen values
            //TODO implement burst into VMS?
            //TODO add custom hypervoice pulsewidth?
            SigGen_setVoiceVMS(voiceId, 1, vData->onTimeCurrent, vData->volumeCurrent, vData->freqCurrent, vData->noiseCurrent, 0, 0);
            if(vData->hypervoiceCount > 0) SigGen_setHyperVoiceVMS(voiceId, vData->hypervoiceCount / 1000000, vData->onTimeCurrent, vData->hypervoiceVolumeCurrent, vData->hypervoicePhase / 977);
            break;
            
            break;
        
        case volume:
            //update volume. ontime is no longer used up until the very last stage
            vData->volumeFactor = value;
            
            //get the current volume from the factor, scaled in 64 bits and capped at MAX_VOL
            uint64_t scaledVolume;
            if(vData->volumeFactor == VMS_UNITY_FACTOR){
                scaledVolume = vData->volumeTarget; //62500 = 1000000 >> 4
            }else{
                scaledVolume = ((uint64_t)((uint32_t)value>>4) *  vData->volumeTarget) / 62500; //62500 = 1000000 >> 4
            }
            vData->volumeCurrent = (scaledVolume > MAX_VOL) ? MAX_VOL : (uint32_t)scaledVolume;
            
            //is hypervoice enabled? If so also update its volume
            if(vData->hypervoiceCount > 0){
                //get the current volume from the factor. We need to scale this to prevent overflow :/
                
                uint64_t scaledHpvVolume;
                if(vData->hypervoiceVolumeFactor == VMS_UNITY_FACTOR){
                    scaledHpvVolume = vData->volumeCurrent; //62500 = 1000000 >> 4
                }else{
                    scaledHpvVolume = ((uint64_t)((uint32_t)vData->hypervoiceVolumeFactor>>4) *  vData->volumeCurrent) / 62500; //62500 = 1000000 >> 4
                }
                vData->hypervoiceVolumeCurrent = (scaledHpvVolume > MAX_VOL) ? MAX_VOL : (uint32_t)scaledHpvVolume;
                
                SigGen_setHyperVoiceVMS(voiceId, vData->hypervoiceCount / 1000000, vData->onTimeCurrent, vData->hypervoiceVolumeCurrent, vData->hypervoicePhase / 977);
            }
            
            //update siggen values
            SigGen_setVoiceVMS(voiceId, 1, vData->onTimeCurrent, vData->volumeCurrent, vData->freqCurrent, vData->noiseCurrent, 0, 0);
            break;
            
        case freqCurrent:
            vData->freqCurrent = (value > 100000) ? 100000 : (uint32_t)value;
            //an absolute pitch wins over a running glide (its steps would overwrite it every ms)
            vData->freqAbsolute = 1;
            //heard right away (it used to wait for the next volume, ontime or noise write)
            SigGen_setVoiceVMS(voiceId, 1, vData->onTimeCurrent, vData->volumeCurrent, vData->freqCurrent, vData->noiseCurrent, 0, 0);
            break;
            
        case frequency:
            vData->freqFactor = value;
            //the pitch from the note again (glide, bend, factor), also after an absolute one
            vData->freqAbsolute = 0;
            VMSW_updateFrequency(vData);
            SigGen_setVoiceVMS(voiceId, 1, vData->onTimeCurrent, vData->volumeCurrent, vData->freqCurrent, vData->noiseCurrent, 0, 0);
            break;

        case portamento:
            //glide factor: 1000000 = the previous note's pitch (freqLast), 0 = this note's pitch. Without portamento
            //enabled for the note range it is only stored (readable as a source), the pitch stays. After a block wrote
            //freqCurrent (absolute pitch) it is only stored too, until a frequency write or a bend
            vData->portamentoCurrent = value;
            if(!(vData->flags & MAP_ENA_PORTAMENTO) || vData->freqAbsolute) break;
            VMSW_updateFrequency(vData);
            SigGen_setVoiceVMS(voiceId, 1, vData->onTimeCurrent, vData->volumeCurrent, vData->freqCurrent, vData->noiseCurrent, 0, 0);
            break;
            
        case noise:
            vData->noiseFactor = value;
            //The percentage is the depth of the noise: below 100 % the random period offset of 100 % (noiseTarget) is
            //scaled down, 50 % = half the offset, 0 = no noise. From 100 % up the amplitude grows as before (that only
            //matters for very low notes, the signal generator limits it to half the period)
            {
                uint32_t depth = (uint32_t)(((uint64_t)(uint32_t)value * SIGGEN_NOISE_DEPTH_FULL) / VMS_UNITY_FACTOR);
                if(depth >= SIGGEN_NOISE_DEPTH_FULL){
                    vData->noiseCurrent = VMS_clamp_u32(((uint64_t)((uint32_t)value>>4) *  vData->noiseTarget) / 62500); //62500 = 1000000 >> 4
                }else{
                    vData->noiseCurrent = (depth > 0) ? vData->noiseTarget : 0;
                }
                SigGen_setNoiseDepthVMS(voiceId, depth);
            }

            SigGen_setVoiceVMS(voiceId, 1, vData->onTimeCurrent, vData->volumeCurrent, vData->freqCurrent, vData->noiseCurrent, 0, 0);
            break;
            
        case circ1 ... circ4:
            vData->circ[ID - circ1] = value;
            break;

        case HyperVoice_Count:
            vData->hypervoiceCount = value;
            
            SigGen_setHyperVoiceVMS(voiceId, vData->hypervoiceCount / 1000000, vData->onTimeCurrent, vData->hypervoiceVolumeCurrent, vData->hypervoicePhase / 977);
            break;

        case HyperVoice_Volume:
            vData->hypervoiceVolumeFactor = value;
            
            //get the current volume from the factor. We need to scale this to prevent overflow :/
            if(vData->hypervoiceVolumeFactor == 1000000){
                //volume is max, no need to scale the volume, just write a scaled down version of the factor into the voice
                vData->hypervoiceVolumeCurrent = vData->volumeCurrent; //LOSSY the axual divisor should be 15.258...
            }else{
                //in 64 bits and capped at MAX_VOL, like the volume case (32 bits overflowed above about 2 x unity)
                uint64_t scaledHpvVolume = ((uint64_t)((uint32_t)value>>4) *  vData->volumeCurrent) / 62500; //62500 = 1000000 >> 4
                vData->hypervoiceVolumeCurrent = (scaledHpvVolume > MAX_VOL) ? MAX_VOL : (uint32_t)scaledHpvVolume;
            }
            
            SigGen_setHyperVoiceVMS(voiceId, vData->hypervoiceCount / 1000000, vData->onTimeCurrent, vData->hypervoiceVolumeCurrent, vData->hypervoicePhase / 977);
            break;
            
        case HyperVoice_Phase:
            vData->hypervoicePhase = value;  //map to 0 - 0xff
            
            SigGen_setHyperVoiceVMS(voiceId, vData->hypervoiceCount / 1000000, vData->onTimeCurrent, vData->hypervoiceVolumeCurrent, vData->hypervoicePhase / 977);
            break;

        case burstLength:
            //pulse-counted burst: N main pulses, then quiet while the note goes on; every write > 0 starts a new burst,
            //0 = off (continuous). x1000000 like HyperVoice_Count; a value above 0 is at least one pulse
            vData->burstLength = value;
            SigGen_setBurstVMS(voiceId, (value > 0 && value < 1000000) ? 1 : (uint32_t)value / 1000000);
            break;
    }
}

int32_t VMSW_getCurrentFactor(KNOWN_VALUE ID, uint32_t output, uint32_t voiceId){
    switch(ID){
        default:
            return 0;
        case onTime:
            return voiceData[output][voiceId].onTimeFactor;
        case volume:
            return voiceData[output][voiceId].volumeFactor;
        case frequency:
            return voiceData[output][voiceId].freqFactor;
        case freqCurrent:
            //absolute frequency (0.1 Hz): without this case linear and exponential blocks started from 0 every period
            return voiceData[output][voiceId].freqCurrent;
        case noise:
            return voiceData[output][voiceId].noiseFactor;
        case portamento:
            //without this case a linear block on it started from 0 every run
            return voiceData[output][voiceId].portamentoCurrent;

        case circ1 ... circ4:
            return voiceData[output][voiceId].circ[ID - circ1];

        case HyperVoice_Count:
            return voiceData[output][voiceId].hypervoiceCount;
        case HyperVoice_Volume:
            return voiceData[output][voiceId].hypervoiceVolumeFactor;
        case HyperVoice_Phase:
            return voiceData[output][voiceId].hypervoicePhase;
        case burstLength:
            return voiceData[output][voiceId].burstLength;
    }
    return 0;
}

//The voice's current frequency from its pitch, glide (portamento), pitch bend and frequency factor, in 64 bits, limited
//to 0..10 kHz. A write to freqCurrent (absolute pitch) overrides it until the next frequency factor write or bend;
//glide steps in between don't touch it (freqAbsolute)
static void VMSW_updateFrequency(VMS_VoiceData_t * vData){
    int64_t newFrequency = VMSW_glidePosition(vData);

    if(vData->flags & MAP_ENA_PITCHBEND){
        newFrequency = (newFrequency * MidiProcessor_getBendFactor(vData->sourceChannel)) >> 13;
    }

    if(vData->freqFactor != VMS_UNITY_FACTOR){
        newFrequency = (newFrequency * (vData->freqFactor >> 6)) / 15625;
    }

    if(newFrequency < 0) newFrequency = 0;
    if(newFrequency > 100000) newFrequency = 100000;
    vData->freqCurrent = (uint32_t)newFrequency;
}

//Does a block reachable from the start block (next blocks, off blocks) modulate this value? Walks the graph once per
//block (bitmap over the block memory), bounded. Called with the VMS semaphore held (static bitmap)
static uint32_t VMSW_blockGraphTargets(uint32_t startBlockID, KNOWN_VALUE target){
    static uint32_t visited[(BLOCKMEM_SIZE / sizeof(VMS_Block_t) + 31) / 32];
    uint16_t stack[64];
    uint32_t stackSize = 0;
    uint32_t steps = 0;

    memset(visited, 0, sizeof(visited));
    stack[stackSize++] = startBlockID;

    while(stackSize > 0 && steps++ < 1024){
        uint32_t id = stack[--stackSize];

        //blocks in memory are looked at once (the firmware's own blocks 0xfff0.. form no loop)
        if(id < blockMemBlockCount){
            if(visited[id / 32] & (1u << (id % 32))) continue;
            visited[id / 32] |= 1u << (id % 32);
        }

        const VMS_Block_t * block = VMSW_getBlockPtr(id);
        if(block == NULL) continue;
        if(block->type != VMS_DELAY && block->target == target) return 1; //a delay changes no value

        //a persistent block never starts its next blocks
        if(!(block->flags & VMS_FLAG_ISBLOCKPERSISTENT)){
            for(uint32_t c = 0; c < VMS_MAX_BRANCHES; c++){
                if(block->nextBlocks[c] == VMS_BLOCKID_INVALID) break;
                if(stackSize < sizeof(stack) / sizeof(stack[0])) stack[stackSize++] = block->nextBlocks[c];
            }
        }
        if(block->offBlock != 0 && block->offBlock != VMS_BLOCKID_INVALID){
            if(stackSize < sizeof(stack) / sizeof(stack[0])) stack[stackSize++] = block->offBlock;
        }
    }
    return 0;
}

static uint32_t VMSW_getNextVoice(uint32_t note, uint32_t output, uint32_t channel){
    //find the best matching voice to play the next note. Going through criteriums best to worst
    
    /*//is any note decaying that already was already playing this note before?
    for(uint8_t currVoice = 0; currVoice < SIGGEN_VOICECOUNT; currVoice++){
        if(!voiceData[currVoice].on && voiceData[currVoice].sourceNote == note){
            return currVoice;
        }
    }*/
    
    //is any voice completely off at the moment?
    for(uint8_t currVoice = 0; currVoice < SIGGEN_VOICECOUNT; currVoice++){
        if(!VMSW_isVoiceActive(output, currVoice)){
            return currVoice;
        }
    }
    
    //Find the voice to take over: the oldest released one (fading out) first, a held one only when every voice is
    //held. The oldest regardless cut held notes while younger releases kept sounding
    uint32_t oldestAge = 0;
    uint32_t oldestVoice = 0;
    uint32_t oldestIsReleased = 0;
    for(uint8_t currVoice = 0; currVoice < SIGGEN_VOICECOUNT; currVoice++){
        uint32_t currNoteAge = xTaskGetTickCount() - voiceData[output][currVoice].startTime;
        uint32_t isReleased = !voiceData[output][currVoice].on;
        if(isReleased > oldestIsReleased || (isReleased == oldestIsReleased && currNoteAge > oldestAge)){
            oldestAge = currNoteAge;
            oldestVoice = currVoice;
            oldestIsReleased = isReleased;
        }
    }
    
    return oldestVoice;
}

void VMSW_panicHandler(){
    VMS_getSemaphore();
    VMS_killBlocks();
    
    //also kill all voices
    for(uint32_t currOutput = 0; currOutput < SIGGEN_OUTPUTCOUNT; currOutput++){
        for(uint8_t currVoice = 0; currVoice < SIGGEN_VOICECOUNT; currVoice++){
            voiceData[currOutput][currVoice].on = 0;
            voiceData[currOutput][currVoice].volumeCurrent = 0;
            voiceData[currOutput][currVoice].freqCurrent = 0;
            voiceData[currOutput][currVoice].freqLast = 0;
        }
    }
    //the next note on every channel starts without a glide
    memset(channelGlide, 0, sizeof(channelGlide));
    VMS_returnSemaphore();
}

void VMSW_bendHandler(uint32_t channel){
    VMS_getSemaphore();
    //check all notes. Find which ones need to be updated
    for(uint32_t currOutput = 0; currOutput < SIGGEN_OUTPUTCOUNT; currOutput++){
        for(uint8_t currVoice = 0; currVoice < SIGGEN_VOICECOUNT; currVoice++){
            //precalculate voice data pointer, as this might be repeated multiple times in the following code otherwise
            VMS_VoiceData_t * vData = &(voiceData[currOutput][currVoice]);
            
            if(vData->sourceChannel == channel && (vData->on > 0)){
                //call VMSW_setKnownValue to trigger a value recalculation

                //is pitchbend enabled on the current voice? If not just skip calculations
                if(!(vData->flags & MAP_ENA_PITCHBEND)) continue;
                
                VMSW_setKnownValue(frequency, vData->freqFactor, currOutput, currVoice);
            }
        }
    }
    VMS_returnSemaphore();
}

void VMSW_volumeChangeHandler(uint32_t channel){
    VMS_getSemaphore();
    
    for(uint32_t currOutput = 0; currOutput < SIGGEN_OUTPUTCOUNT; currOutput++){
        for(uint8_t currVoice = 0; currVoice < SIGGEN_VOICECOUNT; currVoice++){
            //precalculate voice data pointer, as this might be repeated multiple times in the following code otherwise
            VMS_VoiceData_t * vData = &(voiceData[currOutput][currVoice]);
            
            //is the current block originating from this channel
            if(vData->sourceChannel == channel && (vData->on > 0)){
                //the same as at the note-on, so a volume or pan change drops neither the damper nor midi_volumescale
                uint32_t targetVolume = Mapper_getNoteVolume(vData->baseVolume, vData->flags, channel, vData->baseVelocity);
                
                //TODO we actually need to figure out if the map scaled this volume...
                
                //did we actually change something?
                if(vData->volumeTarget != targetVolume){
                    //yes! update parameters
                    vData->volumeTarget = targetVolume;
                    
                    //call VMSW_setKnownValue to trigger a value recalculation (volumeCurrent fell into its default
                    //case: the change only came with the next run of a volume block)
                    VMSW_setKnownValue(volume, vData->volumeFactor, currOutput, currVoice);
                }

            }
        }
    }
    
    VMS_returnSemaphore();
}

void VMSW_pulseWidthChangeHandler(){
    VMS_getSemaphore();
    
    for(uint32_t currOutput = 0; currOutput < SIGGEN_OUTPUTCOUNT; currOutput++){
        for(uint8_t currVoice = 0; currVoice < SIGGEN_VOICECOUNT; currVoice++){
            //precalculate voice data pointer, as this might be repeated multiple times in the following code otherwise
            VMS_VoiceData_t * vData = &(voiceData[currOutput][currVoice]);
            
            
            //if the voice is off then we won't touch it. 
            //TODO perhaps we should? This means decaying notes won't be affected by pw changes
            if(!vData->on) continue;
            
            volatile uint32_t targetPw = param.pw;

            //did we actually change something?
            if(vData->onTimeTarget != targetPw){
                //yes! update parameters
                vData->onTimeTarget = targetPw;
                
                //call VMSW_setKnownValue to trigger a value recalculation
                VMSW_setKnownValue(onTime, vData->onTimeFactor, currOutput, currVoice);
            }
        }
    }
    
    VMS_returnSemaphore();
}