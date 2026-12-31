/*
 * File:   midiProcessor.c
 * Author: Thorb
 *
 * Created on 10 January 2023, 23:16
 */

/**
 * @file MidiProcessor.c
 * @brief MIDI command processing implementation
 *
 * See MidiProcessor.h for function documentation.
 */

#include <math.h>

#include "FreeRTOS.h"
#include "task.h"
#include "MidiProcessor.h"
#include "SignalGenerator.h"
#include "VMS.h"
#include "VMSWrapper.h"
#include "MidiFilter.h"
#include "NoteMapper.h"
#include "cli_common.h"

#define MIDIPROC_CH_CURR_RPN(CHANNEL) (((channelDescriptors[CHANNEL].parameters[MIDI_CC_RPN_MSB] << 8) & 0xff00) | (channelDescriptors[CHANNEL].parameters[MIDI_CC_RPN_LSB] & 0xff))
#define MIDIPROC_CH_CURR_DATA(CHANNEL) (((channelDescriptors[CHANNEL].parameters[MIDI_CC_DATA_COARSE] << 8) & 0xff00) | (channelDescriptors[CHANNEL].parameters[MIDI_CC_DATA_FINE] & 0xff))

//Note frequency lookup table
static const uint32_t Midi_NoteFreq_dHz[] = {82, 87, 92, 97, 103, 109, 116, 122, 130, 138, 146, 154, 164, 173, 184, 194, 206, 218, 231, 245, 260, 275, 291, 309, 327, 346, 367, 389, 412, 437, 462, 490, 519, 550, 583, 617, 654, 693, 734, 778, 824, 873, 925, 980, 1038, 1100, 1165, 1235, 1308, 1386, 1468, 1556, 1648, 1746, 1850, 1960, 2077, 2200, 2331, 2469, 2616, 2772, 2937, 3111, 3296, 3492, 3700, 3920, 4153, 4400, 4662, 4939, 5233, 5544, 5873, 6223, 6593, 6985, 7400, 7840, 8306, 8800, 9323, 9878, 10465, 11087, 11747, 12445, 13185, 13969, 14800, 15680, 16612, 17600, 18647, 19755, 20930, 22175, 23493, 24890, 26370, 27938, 29600, 31360, 33224, 35200, 37293, 39511, 41860, 44349, 46986, 49780, 52740, 55877, 59199, 62719, 66449, 70400, 74586, 79021, 83720, 88698, 93973, 99561, 105481, 111753, 118398, 125439};

static MidiChannelDescriptor_t * channelDescriptors;

static void MidiProcessor_DataHandler(uint32_t channel, uint32_t parameter);
static void MidiProcessor_updateStereoVolume(uint32_t channel);
static void resetChannelData(uint32_t channel);
static MidiFilterHandle_t * filters[SIGGEN_OUTPUTCOUNT];

void MidiProcessor_init(){
    //TODO add stereo parameters to the UD3
    
    //initialize midi filters
    for(uint32_t i = 0; i < SIGGEN_OUTPUTCOUNT; i++){
        filters[i] = MidiFilter_create(i);
    }
    
    channelDescriptors = pvPortMalloc(sizeof(MidiChannelDescriptor_t)*MIDI_CHANNELCOUNT);
    //cleared first: resetChannelData doesn't set every field (programm, the program before the first program change)
    memset(channelDescriptors, 0, sizeof(MidiChannelDescriptor_t)*MIDI_CHANNELCOUNT);
    for(uint32_t i = 0; i < MIDI_CHANNELCOUNT; i++){
        resetChannelData(i);
    }
}

uint32_t MidiProcessor_noteToFrequency_dHz(uint32_t note){
    return Midi_NoteFreq_dHz[note];
}

uint32_t MidiProcessor_getLastFrequency(uint32_t channel){
    return channelDescriptors[channel].lastFrequency;
}

void MidiProcessor_setLastFrequency(uint32_t channel, uint32_t frequency){
    channelDescriptors[channel].lastFrequency = frequency;
}

uint32_t MidiProcessor_getBendFactor(uint32_t channel){
    return channelDescriptors[channel].bendFactor;
}

uint32_t MidiProcessor_getSustainUpTime(uint32_t channel){
    return channelDescriptors[channel].sustainUpTime;
}

//volume with the damper pedal down, of MIDI_VOLUME_MAX: 76/127 = 60 %. It was 0xd3 = 211, which the mapper uses as
//211/127 = x1.66 (louder)
#define MIDIPROC_DAMPER_VOLUME 76

uint32_t MidiProcessor_getDamperVolume(uint32_t channel){
    return channelDescriptors[channel].parameters[MIDI_CC_DAMPER_PEDAL] ? MIDIPROC_DAMPER_VOLUME : MIDI_VOLUME_MAX;
}

uint32_t MidiProcessor_getVolume(uint32_t channel){
    return channelDescriptors[channel].parameters[MIDI_CC_VOLUME];
}

uint32_t MidiProcessor_getStereoVolume(uint32_t channel){
    return channelDescriptors[channel].stereoVolume;
}

uint32_t MidiProcessor_getCCValue(uint32_t channel, uint32_t id){
    return channelDescriptors[channel].parameters[id];
}

static void resetChannelData(uint32_t channel){
            
    //we also want to reset other dynamic values incase they got messed up and the user hit stop because something sounded wrong
    channelDescriptors[channel].bendRange = 2.0;
    memset(channelDescriptors[channel].parameters, 0, 128);
    channelDescriptors[channel].parameters[MIDI_CC_VOLUME] = MIDI_VOLUME_MAX;

    channelDescriptors[channel].bendFactor = 1<<13;
    channelDescriptors[channel].bendRangeRaw = 0;
    channelDescriptors[channel].bendRange = 2.0;

    // Pan starts in the centre (the MIDI default), not hard left
    channelDescriptors[channel].parameters[MIDI_CC_PAN] = 64;
    MidiProcessor_updateStereoVolume(channel);

    //channelDescriptors[channel].programm = 0; 
}

void MidiProcessor_resetMidi(){
    //reset all midi data
    
    VMSW_panicHandler();
    SigGen_killAudio();
    
    //TODO evaluate if this should affect all channels:
    //reset all bend factors
    for(uint32_t killChannel = 0;killChannel < 16; killChannel++){
        resetChannelData(killChannel);
    }
}

//RP-015 "Reset All Controllers" for one channel. Notes, program, bank, volume (CC 7), pan (CC 10), portamento time
//(CC 5), effect and sound controllers and the RPN values (bend range) stay. The firmware keeps no channel or poly pressure
void MidiProcessor_resetControllers(uint32_t channel){
    if(channel >= MIDI_CHANNELCOUNT) return;
    MidiChannelDescriptor_t * descriptor = &channelDescriptors[channel];
    
    descriptor->parameters[MIDI_CC_MODULATION] = 0;
    descriptor->parameters[MIDI_CC_EXPRESSION] = 127;
    
    //pedals up: notes only the sustain pedal still holds are released by VMS at its next run (it reads CC 64, like for
    //a pedal-up message)
    if(descriptor->parameters[MIDI_CC_SUSTAIN_PEDAL] >= 0x40) descriptor->sustainUpTime = xTaskGetTickCount();
    descriptor->parameters[MIDI_CC_SUSTAIN_PEDAL] = 0;
    descriptor->parameters[MIDI_CC_PORTAMENTO_SWITCH] = 0;
    descriptor->parameters[MIDI_CC_SOSTENUTO_PEDAL] = 0;
    descriptor->parameters[MIDI_CC_DAMPER_PEDAL] = 0;
    
    //no RPN / NRPN selected (null)
    descriptor->parameters[MIDI_CC_NRPN_LSB] = 127;
    descriptor->parameters[MIDI_CC_NRPN_MSB] = 127;
    descriptor->parameters[MIDI_CC_RPN_LSB] = 127;
    descriptor->parameters[MIDI_CC_RPN_MSB] = 127;
    
    //pitch bend to the centre, also for the notes that are playing
    descriptor->bendFactor = 1 << 13;
    Mapper_bendHandler(channel);
}

//velocity 1..127 with the fixed gain, never 0 (0 is a note-off). Clipped here, before channel volume and pan
static uint32_t scaleVelocity(uint32_t velocity){
    velocity = velocity * MIDI_VELOCITY_GAIN_NUM / MIDI_VELOCITY_GAIN_DEN;
    if(velocity > MIDI_VOLUME_MAX) return MIDI_VOLUME_MAX;
    return velocity ? velocity : 1;
}

void MidiProcessor_processCmd(uint32_t cable, uint32_t channel, uint32_t cmd, uint32_t param1, uint32_t param2){
    if(cmd == MIDI_CMD_NOTE_OFF){
        for(uint32_t i = 0; i < SIGGEN_OUTPUTCOUNT; i++){
            MidiFilter_eventHandler(filters[i], MIDI_EVT_NOTEOFF, channel, param1, (uint32_t)NULL, (uint32_t)NULL);
        }
        //send noteOff event to mapper
        
    }else if(cmd == MIDI_CMD_NOTE_ON){
        
        // A note panned away from this coil (stereoVolume 0) still starts, silently: it comes up when the pan moves
        // towards the coil (Mapper_volumeChangeHandler). It takes a voice while silent
        if(param2 > 0 && channelDescriptors[channel].parameters[MIDI_CC_VOLUME] > 0){  //is the note volume > 0?
            //yes, send noteOn event to the mapper. Everything after this sees the scaled velocity, so a volume or pan
            //change during the note (VMSW_volumeChangeHandler) keeps the gain
            uint32_t velocity = scaleVelocity(param2);
            for(uint32_t i = 0; i < SIGGEN_OUTPUTCOUNT; i++){
                MidiFilter_eventHandler(filters[i], MIDI_EVT_NOTEON, channel, param1, velocity, channelDescriptors[channel].programm);
            }
        }else{
            //no, volume == 0. Either the volume modifiers are 0 or the note velocity is 0. A velocity of 0 is sometimes used instead of noteOff
            for(uint32_t i = 0; i < SIGGEN_OUTPUTCOUNT; i++){
                MidiFilter_eventHandler(filters[i], MIDI_EVT_NOTEOFF, channel, param1, (uint32_t)NULL, (uint32_t)NULL);
            }
            //send noteOff event to mapper
        }

    }else if(cmd == MIDI_CMD_CONTROLLER_CHANGE){
        //write value into buffer. Those control values that have no value will be written too, but never read
        //sustain pedal going up: when, for portamento (porta_mode 1: a note released by the pedal glides into the next
        //one for the glide time after that)
        if(param1 == MIDI_CC_SUSTAIN_PEDAL && channelDescriptors[channel].parameters[param1] >= 0x40 && param2 < 0x40){
            channelDescriptors[channel].sustainUpTime = xTaskGetTickCount();
        }
        channelDescriptors[channel].parameters[param1] = param2;
        
        //now check if we need to do anything with the data we received
        if(param1 == MIDI_CC_ALL_SOUND_OFF || param1 == MIDI_CC_ALL_NOTES_OFF){ //Midi panic, and sometimes used by programms when you press the "stop" button
            //user pressed either the stop or midi panic button. Make sure to kill the output and reset anything else live midi related
            MidiProcessor_resetMidi();
            
        }else if(param1 == MIDI_CC_RESET_ALL_CONTROLLERS){
            //Reset All Controllers (RP-015): only this channel's performance controllers. It used to be the full panic
            //(all notes, all controllers of all channels): songs send it in their setup bar, which erased volume, pan and
            //the portamento time set before the song started
            MidiProcessor_resetControllers(channel);
            
        }else if(param1 == MIDI_CC_VOLUME){
            //send volume_change event to the mapper
            Mapper_volumeChangeHandler(channel);
            
        }else if(param1 == MIDI_CC_PAN){
            //recalculate stereo volume
            MidiProcessor_updateStereoVolume(channel);
            
            //send volume_change event to the mapper
            Mapper_volumeChangeHandler(channel);

        }else if(param1 == MIDI_CC_DATA_FINE || param1 == MIDI_CC_DATA_COARSE){
            //Data was received (might be a RPN change), go to the matching handler
            MidiProcessor_DataHandler(channel, param2);

        }else if(param1 == MIDI_CC_NRPN_LSB || param1 == MIDI_CC_NRPN_MSB){
            //NRPN change was requested, we don't support any. However a spurious NRPN message with not conforming RPN message before it would cause trouble, as a valid RPN might still be selected. make this invalid just to be sure
            channelDescriptors[channel].parameters[MIDI_CC_RPN_MSB] = 0x3f;
            channelDescriptors[channel].parameters[MIDI_CC_RPN_LSB] = 0x3f;
        }


    }else if(cmd == MIDI_CMD_PITCH_BEND){
        //convert the two parameters to one signed 14bit value
        int16_t bendParameter = (((param2 << 7) | param1) - 8192);
        
        //calculate the factor that frequencies need to be multiplied with and convert to fixed point. Resolution is 8/24. ( (float) 0x10000 is equal to << 16, for a maximum frequency of ~25.000)
        float bendOffset = (float) bendParameter / 8192.0;
        channelDescriptors[channel].bendFactor = (uint32_t) (powf(2, (bendOffset * (float) channelDescriptors[channel].bendRange) / 12.0) * (float) 8192);

        //call bendHandler to tweak already playing notes
        Mapper_bendHandler(channel);

    }else if(cmd == MIDI_CMD_PROGRAM_CHANGE){
        //programm was changed, call mapper and update the map data pointer
        channelDescriptors[channel].programm = param1;
        Mapper_programmChangeHandler(channel, param1);
    }
}

static void MidiProcessor_updateStereoVolume(uint32_t channel){
    // Full volume within +-width of the coil's position, then falling by slope (of 127) per pan step
    int32_t distance = (int32_t) channelDescriptors[channel].parameters[MIDI_CC_PAN] - configuration.stereo_position;
    if(distance < 0) distance = -distance;
    int32_t slope = configuration.stereo_slope > 0 ? configuration.stereo_slope : 1;
    int32_t volume = MIDI_VOLUME_MAX;
    if(distance > configuration.stereo_width){
        volume = MIDI_VOLUME_MAX - (distance - configuration.stereo_width) * slope;
        if(volume < 0) volume = 0;
    }
    channelDescriptors[channel].stereoVolume = volume;
}

void MidiProc_setStereoConfig(uint32_t stereoPosition, uint32_t stereoWidth, uint32_t stereoSlope){
    configuration.stereo_position = stereoPosition;
    configuration.stereo_width = stereoWidth;
    configuration.stereo_slope = stereoSlope;
    // Before MidiProcessor_init (parameters loaded from the EEPROM): applied when the channels are set up.
    // Notes that already play keep their volume, the next ones (and the next pan change) use the new values
    if(channelDescriptors == NULL) return;
    for(uint32_t i = 0; i < MIDI_CHANNELCOUNT; i++){
        MidiProcessor_updateStereoVolume(i);
    }
}

//Some midi data 
static void MidiProcessor_DataHandler(uint32_t channel, uint32_t parameter){
    if(MIDIPROC_CH_CURR_RPN(channel) == MIDI_RPN_BENDRANGE){     //get the 100ths semitones for the bendrange
        channelDescriptors[channel].bendRangeRaw = MIDIPROC_CH_CURR_DATA(channel);
        //channelDescriptors[channel].bendRange = (float) channelDescriptors[channel].bendRangeRaw / 100.0;
        
        //TODO shouldn't we reset or at least re-calculate the bend-factor here?
    }
}