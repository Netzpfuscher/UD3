/*
 * UD3 - NVM
 *
 * Copyright (c) 2021 Jens Kerrinnes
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
 * @file nvm.c
 * @brief NVM implementation for VMS flash storage
 *
 * See nvm.h for function documentation.
 */

#include "nvm.h"
#include "NoteMapper.h"
#include "VMS.h"
#include "stdlib.h"
#include "tasks/tsk_cli.h"

#ifdef SIMULATOR
#include <stdio.h>
#endif

/** @name Flash Memory Layout
 * PSoC flash memory addresses and constants for VMS storage.
 * @{
 */
#define NVM_START_ADDR 0x38000  //!< Flash start address (array 3)
#define NVM_ARRAY 3             //!< Flash array number
#define NVM_START_PAGE 128      //!< Starting page within array
#define NVM_PAGE_SIZE 256       //!< Page size in bytes
/** @} */

#define NVM_DEBUG 0  //!< Enable debug output for flash operations


#ifndef SIMULATOR
    const volatile uint8_t * NVM_mapMem = (uint8_t*)NVM_START_ADDR; 
    const volatile uint8_t * NVM_blockMem = (uint8_t*)(NVM_START_ADDR + MAPMEM_SIZE);
    const volatile VMS_Block_t * NVM_blocks = (VMS_Block_t *)(NVM_START_ADDR + MAPMEM_SIZE);
#else
    
    uint8_t flash_pages[128][256];
    char const* flash_file = "flash.data";

    void load_flash() {
        memset(flash_pages, 0xff, sizeof(flash_pages));
        FILE *fp = fopen(flash_file, "r");
        if(fp == NULL) return;
        for(uint32_t i = 0; i<sizeof(flash_pages); i++){
            int c = fgetc(fp);
            if(c==EOF) break;
            ((char*)flash_pages)[i] = c;
        }
        fclose(fp);
    }
    
    uint8_t * NVM_mapMem = (uint8_t*)flash_pages;
    uint8_t * NVM_blockMem = (uint8_t*)(((uint8_t*)flash_pages) + MAPMEM_SIZE);
    VMS_Block_t* NVM_blocks = (VMS_Block_t*)(((uint8_t*)flash_pages) + MAPMEM_SIZE);

    uint8_t CyWriteRowData(uint8_t arr_n, uint16_t page, uint8_t* page_content){
        if(page < NVM_START_PAGE || page >= (NVM_START_PAGE + 128)) return 1;
        page -= NVM_START_PAGE;
        if(page_content == NULL) return 1;
        memcpy(&flash_pages[page][0], page_content, NVM_PAGE_SIZE);
        return 0;
    }
    void CyFlushCache(){
        FILE *fp = fopen(flash_file, "w");
        if(fp == NULL) return;

        for(uint32_t i = 0;i<sizeof(flash_pages);i++){
            fputc(((char*) flash_pages)[i],fp);
        }
        fclose(fp);
    }
    void CySetTemp(){
        
    }
#endif


static uint8_t *page_content=NULL;  //!< Buffered flash page for write operations
static uint16_t last_page=0xFFFF;   //!< Last buffered page number
static uint16_t page;               //!< Current page being written

#define NVM_PAGE_COUNT ((MAPMEM_SIZE + BLOCKMEM_SIZE) / NVM_PAGE_SIZE)
#define NVM_LAST_PAGE  (NVM_START_PAGE + NVM_PAGE_COUNT - 1)


uint8_t nvm_flush(){
    //Nothing has been buffered since the last flush: this is a valid no-op.
    if(page_content == NULL) return pdTRUE;

    //Never hand an out-of-range row to the flash controller.
    if(page < NVM_START_PAGE || page > NVM_LAST_PAGE){
        vPortFree(page_content);
        page_content = NULL;
        last_page=0xFFFF;
        return pdFAIL;
    }

    CySetTemp();
    uint32_t rc = CyWriteRowData((uint8)NVM_ARRAY, page, page_content);
    CyFlushCache();
    vPortFree(page_content);
    page_content = NULL;
    last_page=0xFFFF;
    
    return rc ? pdFAIL : pdTRUE;
}

void nvm_discard(){
    if(page_content != NULL){
        vPortFree(page_content);
        page_content = NULL;
    }
    last_page = 0xFFFF;
}

uint8_t nvm_write_buffer(uint16_t index, uint8_t* buffer, int32_t len){

    uint16_t n_pages = 0;

    if(len <= 0) return pdTRUE;
    if(buffer == NULL) return pdFAIL;
    if((uint32_t)index + (uint32_t)len > (MAPMEM_SIZE + BLOCKMEM_SIZE)) return pdFAIL;

    if(page_content==NULL){
        page_content = pvPortMalloc(NVM_PAGE_SIZE);
    }
    if(page_content == NULL) return pdFAIL;
    
    uint32_t write_offset = index % NVM_PAGE_SIZE;

    while(len>0){
        uint8_t * page_addr = (uint8_t*)NVM_mapMem + ((index / NVM_PAGE_SIZE)*NVM_PAGE_SIZE); 
        page = NVM_START_PAGE + (index / NVM_PAGE_SIZE);
        if(page > NVM_LAST_PAGE) return pdFAIL;
        if(last_page==0xFFFF){
            last_page = page;
            memcpy(page_content, page_addr , NVM_PAGE_SIZE);
        }
        
        uint32_t write_len = len;
        if(write_len+write_offset > NVM_PAGE_SIZE){
            write_len = NVM_PAGE_SIZE-write_offset;   
        }
        
        
        
        if(last_page!=page){
            CySetTemp();
            uint32_t rc = CyWriteRowData((uint8)NVM_ARRAY, last_page, page_content);
            CyFlushCache();
            if(rc) return pdFAIL;
            memcpy(page_content, page_addr , NVM_PAGE_SIZE);
        }
        memcpy(page_content + write_offset, buffer , write_len);
        last_page=page;
        
        buffer+=write_len;
        
        #if NVM_DEBUG
            /*for(int i=0; i<NVM_PAGE_SIZE; i++){
                TERM_printDebug(min_handle[1], "%02X:%c ", page_content[i], page_content[i]);   
            }*/
            //TERM_printDebug(min_handle[1], "\r\n");
            TERM_printDebug(min_handle[1], "page: %u addr: %04X n_pages %u write_len: %u index: %u offset: %u \r\n", page, page_addr, n_pages, write_len, index, write_offset);
        #endif
        
        if(write_offset){
            len-=(NVM_PAGE_SIZE-write_offset);
            index+=NVM_PAGE_SIZE;
            write_offset = 0;
        }else{
            len-=NVM_PAGE_SIZE;
            index+=NVM_PAGE_SIZE;
        }
        n_pages++;

    }
    
    return pdPASS;
}

void VMS_init_blk(VMS_Block_t* blk){
    memset(blk, 0xff, sizeof(VMS_Block_t));
}

void VMS_print_blk(TERMINAL_HANDLE* handle,uint32_t id ,const VMS_Block_t* blk, uint8_t indent){
    ttprintf("%*sBlock ID: %u @ 0x%08X\r\n", indent, "", id, blk);
    indent++;
    for(int i=0;i<VMS_MAX_BRANCHES;i++){
        if(blk->nextBlocks[i] == VMS_BLOCKID_INVALID){
            ttprintf("%*sNext %i: No Block\r\n", indent, "", i);   
        }else{
            ttprintf("%*sNext %i: ID %u\r\n", indent, "", i, blk->nextBlocks[i]);
        }
    }
    
    if(blk->offBlock == VMS_BLOCKID_INVALID){
        ttprintf("%*soffBlock: No Block\r\n", indent, "");   
    }else{
        ttprintf("%*soffBlock: ID %u\r\n", indent, "", blk->offBlock);
    }
    

    ttprintf("%*sBehavior: ", indent, "");
    switch(blk->behavior){
        case NORMAL:
            ttprintf("NORMAL");
        break;
        case INVERTED:
            ttprintf("INVERTED");
        break;    
    }
    
    ttprintf("\r\n%*sType: ", indent, "");
    switch(blk->type){
        case VMS_INVALID:
            ttprintf("LIN");
        break;
        case VMS_LIN:
            ttprintf("LIN");
        break;
        case VMS_EXP_INV:
            ttprintf("EXP INV");
        break;  
        case VMS_EXP:
            ttprintf("EXP");
        break; 
        case VMS_SIN:
            ttprintf("SIN");
        break;
        case VMS_JUMP:
            ttprintf("JUMP");
        break;
        case VMS_DELAY:
            ttprintf("DELAY");
        break;
    }
    
    ttprintf("\r\n%*sTarget: ", indent, "");
    switch(blk->target){
        case onTime:
            ttprintf("onTime");
        break;
        case maxOnTime:
            ttprintf("maxOnTime");
        break;  
        case minOnTime:
            ttprintf("minOnTime");
        break;  
        case otCurrent:
            ttprintf("otCurrent");
        break;
        case otTarget:
            ttprintf("otTarget");
        break;
        case otFactor:
            ttprintf("otFactor");
        break;
        case frequency:
            ttprintf("frequency");
        break;
        case freqCurrent:
            ttprintf("freqCurrent");
        break;
        case freqTarget:
            ttprintf("freqTarget");
        break;
        case freqFactor:
            ttprintf("freqFactor");
        break;
        case noise:
            ttprintf("noise");
        break;
        case pTime:
            ttprintf("pTime");
        break;
        case circ1:
            ttprintf("circ1");
        break;
        case circ2:
            ttprintf("circ2");
        break;
        case circ3:
            ttprintf("circ3");
        break;
        case circ4:
            ttprintf("circ4");
        break;
        case CC_102 ... CC_119:
            ttprintf("CC_102 ... CC_119");
        break;
        case KNOWNVAL_MAX:
            ttprintf("KNOWNVAL_MAX");
        break;
        case HyperVoice_Count:
            ttprintf("Hypervoice_Count");
        break;
        case HyperVoice_Phase:
            ttprintf("Hypervoice_Phase");
        break;
        case HyperVoice_Volume:
            ttprintf("Hypervoice_Volume");
        break;
        case volume:
            ttprintf("Volume");
        break;
        case volumeTarget:
            ttprintf("Volume_Target");
        break;
        case volumeCurrent:
            ttprintf("Volume_Current");
        break;
        case volumeFactor:
            ttprintf("Volume_Factor");
        break;
        case portamento:
            ttprintf("Portamento");
        break;
        case portamentoSpeed:
            ttprintf("Portamento_Speed");
        break;
        case CC_5:
            ttprintf("CC_5");
        break;
        case burstLength:
            ttprintf("Burst_Length");
        break;
        default:
            ttprintf("default");
        break;
    }
    
    
    ttprintf("\r\n%*sTarget factor: %i\r\n", indent, "", blk->targetFactor);
    ttprintf("%*sParam 1: %08X\r\n", indent, "", blk->param1);
    ttprintf("%*sParam 2: %08X\r\n", indent, "", blk->param2);
    ttprintf("%*sParam 3: %08X\r\n", indent, "", blk->param3);
    ttprintf("%*sPeriod: %u\r\n", indent, "", blk->periodMs);
    ttprintf("%*sFlags: 0x%08X\r\n\r\n", indent, "", blk->flags);

}

MAPTABLE_HEADER_t* VMS_print_map(TERMINAL_HANDLE* handle, MAPTABLE_HEADER_t* map){
    uintptr_t map_end = (uintptr_t)NVM_mapMem + MAPMEM_SIZE;

    if((uintptr_t)map < (uintptr_t)NVM_mapMem || ((uintptr_t)map + sizeof(MAPTABLE_HEADER_t)) > map_end){
        return NULL;
    }
    if(map->listEntries == 0 || map->listEntries == 0xff){
        return NULL;
    }
    
    ttprintf("\r\nProgram: %u to %u - %.*s\r\n", map->programNumberStart, map->programNumberEnd, MAPPER_MAP_NAME_LENGTH, map->name);
    MAPTABLE_ENTRY_t* ptr = (MAPTABLE_ENTRY_t*)(map+1);
    for(uint32_t i=0;i<map->listEntries;i++){
        if(((uintptr_t)ptr + sizeof(MAPTABLE_ENTRY_t)) > map_end){
            return NULL;
        }
        ttprintf("   Note range: %u - %u\r\n", ptr->startNote, ptr->endNote);
        ttprintf("   Note frequency: %u\r\n", ptr->data.noteFreq);
        ttprintf("   Target ontime : %u\r\n", ptr->data.targetOT);
        ttprintf("   Flags         : 0x%04x\r\n", ptr->data.flags);
        ttprintf("   Start block   : 0x%04x\r\n\r\n", ptr->data.startblockID);
        ptr++;
    }
    
    map = (MAPTABLE_HEADER_t*)ptr;
    if(((uintptr_t)map + sizeof(MAPTABLE_HEADER_t)) <= map_end && map->listEntries != 0 && map->listEntries != 0xff){
        return map;
    }
    return NULL;
}

uint32_t nvm_get_blk_cnt(const VMS_Block_t* blk){
    uint32_t cnt=0;
    uint32_t max_blocks = (BLOCKMEM_SIZE / sizeof(VMS_Block_t));
    if(max_blocks == 0) return 0;

    blk++;  //First Block is a NULL block
    while(cnt < (max_blocks - 1)){
        if(!VMS_isBlockValid(blk)) break;
        blk++;
        cnt++;
    }
    return cnt;
}


uint8_t CMD_nvm(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args) {
    if(argCount==0 || strcmp(args[0], "-?") == 0){
        ttprintf("nvm [maps|blocks|block [id]]\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
    
    if(strcmp(args[0], "maps") == 0){
        MAPTABLE_HEADER_t* map = (MAPTABLE_HEADER_t*) NVM_mapMem;
    
        while(map){
            map = VMS_print_map(handle, map);
        }
        return TERM_CMD_EXIT_SUCCESS;
    }
    
    if(strcmp(args[0], "blocks") == 0){
        uint32_t n_blocks = nvm_get_blk_cnt((const VMS_Block_t*) NVM_blocks);
        ttprintf("NVM block count: %u\r\n", n_blocks);
        
        for(uint32_t i=1;i<=n_blocks;i++){
            VMS_print_blk(handle,i ,(const VMS_Block_t*)&NVM_blocks[i], 4);
        }
        return TERM_CMD_EXIT_SUCCESS;
    }
    
    if(strcmp(args[0], "block") == 0 && argCount == 2){
        int32_t n_blocks = nvm_get_blk_cnt((const VMS_Block_t*) NVM_blocks);
        
        int32_t num = atoi(args[1]);
        if(num < 1 || num > n_blocks){
            ttprintf("Invalid block\r\n");
            return TERM_CMD_EXIT_SUCCESS; 
        }
        
        
        
        
        VMS_print_blk(handle,num ,(const VMS_Block_t*)&NVM_blocks[num], 4);

        return TERM_CMD_EXIT_SUCCESS;
    }
    
    return TERM_CMD_EXIT_SUCCESS; 
}
