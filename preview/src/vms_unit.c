/*
 * Compiles the UD3's VMS.c unchanged and adds read-only access to its list of running blocks, so the editor can
 * highlight which block a previewed note is in. Its optional hook VMS_ON_VOICE_SILENCED (empty on the coil) reports the
 * voices its safety net cuts (ud3synth_take_stuck).
 */
#include <stdint.h>

static void ud3synth_voice_silenced(uint32_t output, uint32_t voice, const void *block);
#define VMS_ON_VOICE_SILENCED(outputId, voiceId, block) ud3synth_voice_silenced((outputId), (voiceId), (block))

#include "VMS.c"

#include "nvm.h"

/** IDs of the blocks that are currently running (as in the uploaded map); returns how many were written */
uint32_t ud3synth_vms_active_blocks(uint16_t *out, uint32_t max) {
    uint32_t count = 0;
    if (VMS_listHead == NULL) {
        return 0;
    }
    DLLObject *curr = VMS_listHead->next;
    while (curr != VMS_listHead && count < max) {
        VMS_listDataObject *item = curr->data;
        const VMS_Block_t *block = item->block;
        if (block >= NVM_blocks && block < NVM_blocks + BLOCKMEM_SIZE / sizeof(VMS_Block_t)) {
            out[count++] = (uint16_t) (block - NVM_blocks);
        } else {
            /* One of the built-in default blocks (VMSDefaults.c) */
            out[count++] = 0xffff;
        }
        curr = curr->next;
    }
    return count;
}

/*
 * Voices the firmware's safety net silenced (VMS_silenceVoice: the note's blocks all ended after its note-off, the map
 * did not turn the note off itself if its volume was still above 0). Per event: ID of the block that ran last (as in
 * ud3synth_vms_active_blocks, 0xffff = built-in default block, -1 = none), volume and ontime factor right before the
 * cut (1e6 = 100 %), the note (output 0, else -1).
 */
#define STUCK_MAX 16
static int32_t stuck[STUCK_MAX][4];
static uint32_t stuckCount;

static void ud3synth_voice_silenced(uint32_t output, uint32_t voice, const void *blockPtr) {
    const VMS_Block_t *block = blockPtr;
    if (stuckCount >= STUCK_MAX) {
        return;
    }
    int32_t id = -1;
    if (block >= NVM_blocks && block < NVM_blocks + BLOCKMEM_SIZE / sizeof(VMS_Block_t)) {
        id = (int32_t) (block - NVM_blocks);
    } else if (block != NULL) {
        id = 0xffff;
    }
    stuck[stuckCount][0] = id;
    stuck[stuckCount][1] = VMSW_getCurrentFactor(volume, output, voice);
    stuck[stuckCount][2] = VMSW_getCurrentFactor(onTime, output, voice);
    stuck[stuckCount][3] = output == 0 ? (int32_t) VMSW_getVoiceData()[voice].sourceNote : -1;
    ++stuckCount;
}

/** Copies up to max events (4 int32 each, see above) to out and empties the list; returns how many were copied */
uint32_t ud3synth_take_stuck(int32_t *out, uint32_t max) {
    uint32_t n = stuckCount < max ? stuckCount : max;
    for (uint32_t i = 0; i < n; ++i) {
        for (uint32_t j = 0; j < 4; ++j) {
            out[4 * i + j] = stuck[i][j];
        }
    }
    stuckCount = 0;
    return n;
}
