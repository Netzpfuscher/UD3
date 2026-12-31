/*
 * UD3
 *
 * Copyright (c) 2018 Jens Kerrinnes
 * Copyright (c) 2015 Steve Ward
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of
 * this software and associated documentation files (the "Software"), to deal in
 * the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
 * the Software, and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
 * FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
*/

/**
 * @file tsk_min_vms.c
 * @brief VMS preset upload and readback over MIN.
 */

#include "cyapicallbacks.h"
#include <cytypes.h>
#include <string.h>

#include "tsk_min_vms.h"
#include "tsk_min.h"
#include "min_id.h"
#include "alarmevent.h"
#include "helper/nvm.h"
#include "NoteMapper.h"
#include "VMS.h"
#include "VMSWrapper.h"
#include "SignalGenerator.h"

typedef struct {
    uint32_t id;
    VMS_Block_t block;
} VMS_WIRE_DATA_t;

typedef struct {
    uint32_t id;
    MAPTABLE_HEADER_t header;
} MAP_HEADER_WIRE_DATA_t;

typedef struct {
    //uint8_t id;
    MAPTABLE_ENTRY_t entry;
} MAP_ENTRY_WIRE_DATA_t;

/** In-progress VMS map upload (owned by the MIN task). */
typedef struct {
    MAP_HEADER_WIRE_DATA_t *map_header;
    MAPTABLE_ENTRY_t *map_entries;
    uint8_t n_map_entry;
    uint16_t last_write_index;
} min_vms_upload_t;

static min_vms_upload_t vms_upload;


#define VMS_WRT_BLOCK      1
#define VMS_WRT_MAP_HEADER 2
#define VMS_WRT_MAP_DATA   3
#define VMS_WRT_FLUSH      4
#define VMS_CMD_READBACK   0x10
#define VMS_WIRE_SIZE (sizeof(VMS_WIRE_DATA_t))

#define VMS_RB_BLOCKS 0
#define VMS_RB_MAPS   1
#define VMS_RB_FLUSH  2

static uint8_t vms_readback_active;
static uint8_t vms_readback_phase;
static uint32_t vms_readback_block;
static uint32_t vms_readback_block_count;
static uint8_t *vms_readback_map;
static uint8_t vms_readback_entry;
static uint8_t vms_readback_header_sent;
static uint32_t vms_readback_last_service_ms;

#define VMS_RB_FRAMES_PER_SERVICE 4U
#define VMS_RB_SERVICE_MIN_INTERVAL_MS 50U

static void vms_readback_start(void) {
	if (vms_upload.map_header != NULL) {
		alarm_push(ALM_PRIO_WARN, "COM: VMS upload in progress", 0);
		return;
	}
	vms_readback_block_count = nvm_get_blk_cnt((const VMS_Block_t *)NVM_blocks);
	vms_readback_block = 1;
	vms_readback_map = (uint8_t *)NVM_mapMem;
	vms_readback_entry = 0;
	vms_readback_header_sent = 0;
	vms_readback_phase = vms_readback_block_count ? VMS_RB_BLOCKS : VMS_RB_MAPS;
	vms_readback_last_service_ms = 0;
	vms_readback_active = 1;
}

static uint8_t vms_readback_step(void) {
	uint8_t packet[1 + sizeof(VMS_WIRE_DATA_t)];
	uintptr_t map_end = (uintptr_t)NVM_mapMem + MAPMEM_SIZE;

	if (vms_readback_phase == VMS_RB_BLOCKS) {
		if (vms_readback_block > vms_readback_block_count) {
			vms_readback_phase = VMS_RB_MAPS;
			return 1;
		}
		VMS_WIRE_DATA_t wire;
		memset(&wire, 0, sizeof(wire));
		wire.id = vms_readback_block;
		memcpy(&wire.block, &NVM_blocks[vms_readback_block], sizeof(VMS_Block_t));
		packet[0] = VMS_WRT_BLOCK;
		memcpy(&packet[1], &wire, sizeof(wire));
		if (!min_queue(MIN_ID_VMS, packet, 1 + sizeof(wire), 0)) return 0;
		vms_readback_block++;
		return 1;
	}

	if (vms_readback_phase == VMS_RB_MAPS) {
		MAPTABLE_HEADER_t *map = (MAPTABLE_HEADER_t *)vms_readback_map;
		if ((uintptr_t)map + sizeof(MAPTABLE_HEADER_t) > map_end ||
		    MAPPER_IS_END_HEADER(map)) { //a program without note ranges is sent (as a header without entries)
			vms_readback_phase = VMS_RB_FLUSH;
			return 1;
		}
		if (!vms_readback_header_sent) {
			MAP_HEADER_WIRE_DATA_t wire;
			memset(&wire, 0, sizeof(wire));
			memcpy(&wire.header, map, sizeof(MAPTABLE_HEADER_t));
			packet[0] = VMS_WRT_MAP_HEADER;
			memcpy(&packet[1], &wire, sizeof(wire));
			if (!min_queue(MIN_ID_VMS, packet, 1 + sizeof(wire), 0)) return 0;
			vms_readback_header_sent = 1;
			return 1;
		}
		if (vms_readback_entry < map->listEntries) {
			if ((uintptr_t)map + sizeof(MAPTABLE_HEADER_t) +
			    (vms_readback_entry + 1) * sizeof(MAPTABLE_ENTRY_t) > map_end) {
				vms_readback_phase = VMS_RB_FLUSH;
				return 1;
			}
			packet[0] = VMS_WRT_MAP_DATA;
			memcpy(&packet[1], MAPPER_ENTRY_FROM_HEADER(map, vms_readback_entry), sizeof(MAPTABLE_ENTRY_t));
			if (!min_queue(MIN_ID_VMS, packet, 1 + sizeof(MAPTABLE_ENTRY_t), 0)) return 0;
			vms_readback_entry++;
			return 1;
		}
		vms_readback_map += sizeof(MAPTABLE_HEADER_t) +
			((uint32_t)map->listEntries * sizeof(MAPTABLE_ENTRY_t));
		vms_readback_entry = 0;
		vms_readback_header_sent = 0;
		return 1;
	}

	if (vms_readback_phase == VMS_RB_FLUSH) {
		packet[0] = VMS_WRT_FLUSH;
		if (min_queue(MIN_ID_VMS, packet, 1, 0)) {
			vms_readback_active = 0;
			return 1;
		}
	}
	return 0;
}

void min_vms_readback_service(void) {
	if (!vms_readback_active) return;
	uint32_t now = min_time_ms();
	if (vms_readback_last_service_ms != 0 &&
	    (uint32_t)(now - vms_readback_last_service_ms) < VMS_RB_SERVICE_MIN_INTERVAL_MS) {
		return;
	}
	vms_readback_last_service_ms = now;
	for (uint8_t i = 0; i < VMS_RB_FRAMES_PER_SERVICE && vms_readback_active; i++) {
		if (!vms_readback_step()) break;
	}
}

/**
 * @brief Process VMS (Voice Memory System) data writes to EEPROM
 * @param min_payload Pointer to VMS command payload
 * @param len_payload Length of payload in bytes
 * 
 * Handles multi-packet VMS transfers:
 * - VMS_WRT_BLOCK: Write individual VMS audio blocks
 * - VMS_WRT_MAP_HEADER: Receive map table header, allocate buffers
 * - VMS_WRT_MAP_DATA: Accumulate map entries, write when complete
 * - VMS_WRT_FLUSH: Finalize EEPROM writes and cleanup buffers
 */
static void min_vms_free_buffers(void){
    if(vms_upload.map_entries != NULL){
        vPortFree(vms_upload.map_entries);
        vms_upload.map_entries = NULL;
    }
    if(vms_upload.map_header != NULL){
        vPortFree(vms_upload.map_header);
        vms_upload.map_header = NULL;
    }
    vms_upload.n_map_entry = 0;
}

static void min_vms_discard(void){
    min_vms_free_buffers();
    vms_upload.last_write_index = 0;
    nvm_discard();
}

static void min_vms_finish(void){
    vms_upload.last_write_index = 0;
    if(!nvm_flush()){
        alarm_push(ALM_PRIO_WARN, "COM: VMS flash flush failed", 0);
    }
    min_vms_free_buffers();
}

void min_vms(uint8_t *min_payload, uint8_t len_payload){
    if(len_payload == 0) return;
    
    uint8_t packet_type = *min_payload;
    min_payload++;
    len_payload--;
    
    //Running blocks point straight into the VMS flash these frames rewrite (a row is written at a page change or at
    //the flush, so also during map frames): stop every note before each write frame
    if(packet_type >= VMS_WRT_BLOCK && packet_type <= VMS_WRT_FLUSH){
        VMSW_panicHandler();
        SigGen_killAudio();
    }
    
    switch (packet_type){
        case VMS_CMD_READBACK:
            vms_readback_start();
            break;
        case VMS_WRT_BLOCK: {
            if(len_payload < VMS_WIRE_SIZE || (len_payload % VMS_WIRE_SIZE) != 0){
                alarm_push(ALM_PRIO_WARN, "COM: Malformed block write", len_payload);
                return;
            }
            
            //convert wire byte to vms stuff
            VMS_WIRE_DATA_t * data = (VMS_WIRE_DATA_t *) min_payload;
            if(data->id >= (BLOCKMEM_SIZE / sizeof(VMS_Block_t))){
                alarm_push(ALM_PRIO_WARN, "COM: VMS block ID out of range", data->id);
                return;
            }
            if(!nvm_write_buffer(MAPMEM_SIZE + (sizeof(VMS_Block_t) * (data->id)), (uint8_t*) &(data->block), sizeof(VMS_Block_t))){
                alarm_push(ALM_PRIO_WARN, "COM: VMS block write failed", data->id);
            }
            
            break;
        }
        case VMS_WRT_MAP_HEADER:
            if(len_payload < sizeof(MAP_HEADER_WIRE_DATA_t)){
                alarm_push(ALM_PRIO_WARN, "COM: Malformed map header", len_payload);
                return;
            }
            
            //A new header starts a new map: drop any incomplete previous upload.
            min_vms_free_buffers();
            vms_upload.map_header = pvPortMalloc(sizeof(MAP_HEADER_WIRE_DATA_t));
            if(vms_upload.map_header == NULL){
                alarm_push(ALM_PRIO_CRITICAL, "COM: VMS map header allocation failed", 0);
                return;
            }
            memcpy(vms_upload.map_header, min_payload, sizeof(MAP_HEADER_WIRE_DATA_t));
            
            if (vms_upload.map_header->header.listEntries != 0) {
                vms_upload.map_entries = pvPortMalloc(sizeof(MAPTABLE_ENTRY_t) * vms_upload.map_header->header.listEntries);
                if(vms_upload.map_entries == NULL){
                    vPortFree(vms_upload.map_header);
                    vms_upload.map_header = NULL;
                    alarm_push(ALM_PRIO_CRITICAL, "COM: VMS map allocation failed", 0);
                    return;
                }
            } else {
                if(((uint32_t)vms_upload.last_write_index + sizeof(MAPTABLE_HEADER_t)) <= MAPMEM_SIZE){
                    if(!nvm_write_buffer(vms_upload.last_write_index, (uint8_t*)&(vms_upload.map_header->header), sizeof(MAPTABLE_HEADER_t))){
                        alarm_push(ALM_PRIO_WARN, "COM: VMS map header write failed", vms_upload.last_write_index);
                    }else{
                        vms_upload.last_write_index += sizeof(MAPTABLE_HEADER_t);
                    }
                }else{
                    alarm_push(ALM_PRIO_WARN, "COM: VMS map table full", vms_upload.last_write_index);
                }
                vPortFree(vms_upload.map_header);
                vms_upload.map_header = NULL;
            }
            vms_upload.n_map_entry = 0;
            break;
        case VMS_WRT_MAP_DATA:
            if(vms_upload.map_header != NULL && vms_upload.map_entries != NULL){
                if(len_payload < sizeof(MAP_ENTRY_WIRE_DATA_t)){
                    alarm_push(ALM_PRIO_WARN, "COM: Malformed map entry", len_payload);
                    return;
                }
                if(vms_upload.n_map_entry >= vms_upload.map_header->header.listEntries){
                    alarm_push(ALM_PRIO_WARN, "COM: Too many VMS map entries", vms_upload.n_map_entry);
                    return;
                }
                
                //copy the data 
                MAP_ENTRY_WIRE_DATA_t * map_entry = (MAP_ENTRY_WIRE_DATA_t*) min_payload;
                memcpy(&vms_upload.map_entries[vms_upload.n_map_entry], &(map_entry->entry), sizeof(MAPTABLE_ENTRY_t));
                vms_upload.n_map_entry++;
                
                if(vms_upload.n_map_entry == vms_upload.map_header->header.listEntries){
                    uint32_t map_size = sizeof(MAPTABLE_HEADER_t) + ((uint32_t)sizeof(MAPTABLE_ENTRY_t) * vms_upload.map_header->header.listEntries);
                    if(((uint32_t)vms_upload.last_write_index + map_size) <= MAPMEM_SIZE){
                        if(!nvm_write_buffer(vms_upload.last_write_index, (uint8_t*)&(vms_upload.map_header->header), sizeof(MAPTABLE_HEADER_t))){
                            alarm_push(ALM_PRIO_WARN, "COM: VMS map header write failed", vms_upload.last_write_index);
                        }else{
                            vms_upload.last_write_index += sizeof(MAPTABLE_HEADER_t);
                            if(!nvm_write_buffer(vms_upload.last_write_index, (uint8_t*)vms_upload.map_entries, map_size - sizeof(MAPTABLE_HEADER_t))){
                                alarm_push(ALM_PRIO_WARN, "COM: VMS map data write failed", vms_upload.last_write_index);
                            }else{
                                vms_upload.last_write_index += map_size - sizeof(MAPTABLE_HEADER_t);
                            }
                        }
                    }else{
                        alarm_push(ALM_PRIO_WARN, "COM: VMS map table full", vms_upload.last_write_index);
                    }
                    
                    min_vms_free_buffers();
                }
            }else{
                alarm_push(ALM_PRIO_WARN, "COM: Malformed map write", len_payload);
            }
            break;
        case VMS_WRT_FLUSH:
            min_vms_finish();
            break;
        default:
            break;
    }
}


void min_vms_session_reset(void) {
	min_vms_discard();
	vms_readback_active = 0;
}
