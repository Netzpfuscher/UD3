/**
 * @file VMSDefaults.c
 * @brief Default VMS envelope blocks implementation
 *
 * See VMSDefaults.h for block documentation.
 */

#include "VMS.h"

const VMS_Block_t VMS_DEFAULT_ATTAC = {
    .nextBlocks[0] = VMS_BLOCKID_DEFSUSTAIN,
    .nextBlocks[1] = VMS_BLOCKID_INVALID,
    .offBlock = VMS_BLOCKID_DEFRELEASE,
    .behavior = NORMAL,
    
    .periodMs = 1,
    .target = volume,
    .targetFactor = 1000000,
    .type = VMS_JUMP,
};

const VMS_Block_t VMS_DEFAULT_SUSTAIN = {
    .nextBlocks[0] = VMS_BLOCKID_INVALID,
    .offBlock = VMS_BLOCKID_DEFRELEASE,
    .behavior = NORMAL,

    //runs at once (a jump), then every 5 ms: it only holds the volume and watches the note-off
    .periodMs = 5,
    .flags = VMS_FLAG_ISBLOCKPERSISTENT,
    .target = volume,
    .targetFactor = 1000000,
    .type = VMS_JUMP
};

const VMS_Block_t VMS_DEFAULT_RELEASE = {
    .nextBlocks[0] = VMS_BLOCKID_INVALID,
    .behavior = INVERTED,
    
    .periodMs = 1,
    .target = volume,
    .targetFactor = 0,
    .type = VMS_JUMP
};
//Automatic portamento (VMSW_startNote, map entries with MAP_ENA_PORTAMENTO whose blocks don't glide themselves): the glide
//factor falls linearly from 1 (the previous note's pitch) to 0 (this note's pitch). param1 is variable: the slope per
//run is portamentoSpeed (the change per VMS_PORTAMENTO_PERIOD_MS = 5 ms for the glide time from CC 5: 0..porta_max ms
//across the CC range), read every run, so a CC 5 change applies at once.
//INVERTED: it keeps gliding through the release. Started as an auxiliary block (VMS_addAuxiliaryBlockToList)
const VMS_Block_t VMS_DEFAULT_PORTAMENTO = {
    .nextBlocks = {VMS_BLOCKID_INVALID, VMS_BLOCKID_INVALID, VMS_BLOCKID_INVALID, VMS_BLOCKID_INVALID},
    .offBlock = VMS_BLOCKID_INVALID,
    .behavior = INVERTED,
    
    .periodMs = VMS_PORTAMENTO_PERIOD_MS,
    .flags = VMS_FLAG_ISVARIABLE_PARAM1,
    .target = portamento,
    .targetFactor = 0,
    .param1 = portamentoSpeed, //RangeParameters: source = portamentoSpeed (bits 0..5), scale code 0, range 0/0
    .type = VMS_LIN
};
