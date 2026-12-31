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
 * @file cli_basic.c
 * @brief Core parameter system implementation
 * 
 * Implements parameter parsing, EEPROM storage/retrieval, terminal I/O,
 * and parameter display formatting for the UD3 CLI system.
 */
#include "tasks/tsk_cli.h"
#include "cli_basic.h"
#include "helper/printf.h"
#include <stdlib.h>
#include <device.h>
#include "TTerm.h"
#ifndef BOOT
#include "tasks/tsk_usb.h"
#include "tasks/tsk_eth_common.h"
#include "alarmevent.h"

#endif

/** @brief Internal function declarations for EEPROM operations */
uint8_t EEPROM_Read_Row(uint8_t row, uint8_t * buffer);
uint8_t EEPROM_1_Write_Row(uint8_t row, uint8_t * buffer);

/** @brief Byte counter for EEPROM write statistics */
uint16_t byte_cnt;
/** @brief Flag indicating EEPROM dataset validation status */
static uint8_t dataset_not_valid = pdFALSE;
/** @brief Config parameters the last EEPROM_read_conf didn't find in the dataset (added by a firmware update) */
static uint8_t missing_params[EEPROM_MAX_MISSING];
static uint8_t missing_count = 0;

/** @brief EEPROM read byte macro */
#define EEPROM_READ_BYTE(x) EEPROM_1_ReadByte(x)
/** @brief EEPROM write row macro */
#define EEPROM_WRITE_ROW(x,y) EEPROM_1_Write(y,x)

/**
 * @brief Calculate number of decimal digits in a number
 * @param n Number to analyze
 * @return Number of digits (1-10)
 * 
 * Used for formatting parameter output with proper zero-padding.
 */
uint8_t n_number(uint32_t n){
  if(n < 100000) {
    if(n < 1000) {
      if(n < 100) {
        if(n < 10)
          return 1;
        return 2;
      }
      return 3;
    }
    if(n < 10000)
      return 4;
    else
      return 5;
  }
  if(n < 100000000) {
    if(n < 10000000) {
      if(n < 1000000)
        return 6;
      return 7;
    }
    return 8;
  }
  if(n < 1000000000)
    return 9;
  else
    return 10;   
}

/**
 * @brief Update parameter value from string
 * @param params Parameter array
 * @param newValue String containing new value
 * @param index Parameter index
 * @param handle Terminal handle for error messages
 * @return 1 if successful, 0 if failed (out of range)
 * 
 * Parses newValue based on parameter type, validates range, and updates
 * the parameter variable. Supports fixed-point decimal conversion using
 * the div field.
 */
uint8_t updateDefaultFunction(parameter_entry * params, char * newValue, uint8_t index, TERMINAL_HANDLE * handle) {
    int32_t value;
    float fvalue;
    char* ch_ptr;
    switch (params[index].type){
    case TYPE_UNSIGNED:
        if(params[index].div){
            fvalue=strtof(newValue,&ch_ptr);
            value = fvalue*params[index].div;
        }else{
            value = strtoul(newValue,&ch_ptr,10);
        }
        if (value >= params[index].min && value <= params[index].max){
            if(params[index].size==1){
                *(uint8_t*)params[index].value = value;
                return 1;
            }
            if(params[index].size==2){
                *(uint16_t*)params[index].value = value;
                return 1;
            }
            if(params[index].size==4){
                *(uint32_t*)params[index].value = value;
                return 1;
            }
        }else{
            goto error;
        }
        break;
    case TYPE_SIGNED:
        if(params[index].div){
            fvalue=strtof(newValue,&ch_ptr);
            value = fvalue*params[index].div;
        }else{
            value = strtol(newValue,&ch_ptr,10);
        }
        if (value >= params[index].min && value <= params[index].max){
            if(params[index].size==1){
                *(int8_t*)params[index].value = value;
                return 1;
            }
            if(params[index].size==2){
                *(int16_t*)params[index].value = value;
                return 1;
            }
            if(params[index].size==4){
                *(int32_t*)params[index].value = value;
                return 1;
            }
        }else{
            goto error;
        }
        break;
    case TYPE_FLOAT:
            if(params[index].size==4){
                fvalue=strtof(newValue,&ch_ptr);
                if (fvalue >= (float)params[index].min && fvalue <= (float)params[index].max){
                    *(float*)params[index].value = fvalue;
                    return 1;
                }else{
                    goto error;
                }
            }
        break;
    case TYPE_CHAR:
        *(char*)params[index].value = *newValue;
        break;
    case TYPE_STRING: {
        uint8_t size = params[index].size;
        if(size == 0) goto error;
        uint32_t len = strlen(newValue);
        if(len >= size) len = size - 1;
        memcpy(params[index].value, newValue, len);
        ((char*)params[index].value)[len] = '\0';
        return 1;
    }

    }
    return 0;
    error:
        if(params[index].div){
            ttprintf("E:Range %i.%u-%i.%u\r\n",
                     params[index].min/params[index].div,
                     params[index].min%params[index].div,                
                     params[index].max/params[index].div,
                     params[index].max%params[index].div);
        }else{
            ttprintf("E:Range %i-%i\r\n", params[index].min, params[index].max);
        }

    return 0;
}



/**
 * @brief Internal helper to print parameters of specific type
 * @param params Parameter array
 * @param param_size Number of parameters
 * @param handle Terminal handle
 * @param param_type PARAM_CONFIG or PARAM_DEFAULT
 * 
 * Prints formatted table with VT100 color codes:
 * - Cyan for parameter names
 * - Green for values
 * - White for labels and help text
 */
/** @brief Compares two parameter names alphabetically, ignoring case (like strcasecmp) */
static int param_name_cmp(const char * a, const char * b){
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? *b + 32 : *b;
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

void print_param_helperfunc(parameter_entry * params, uint8_t param_size, TERMINAL_HANDLE * handle, uint8_t param_type){
	/** @brief Column positions for parameter display */
	#define COL_A 9   /**< Parameter name column */
	#define COL_B 33  /**< Value column */
	#define COL_C 64  /**< Help text column */
	uint8_t current_parameter;
    uint32_t u_temp_buffer=0;
    int32_t i_temp_buffer=0;
    TERM_sendVT100Code(handle, _VT100_CURSOR_SET_COLUMN, COL_A);
    ttprintf("Parameter");
    TERM_sendVT100Code(handle, _VT100_CURSOR_SET_COLUMN, COL_B);
    ttprintf("| Value");
    TERM_sendVT100Code(handle, _VT100_CURSOR_SET_COLUMN, COL_C);
    ttprintf("| Text\r\n");
    //Printed in alphabetical order (ignoring case), whatever the order of the table (which is the flash layout):
    //each round picks the smallest name after the one printed last
    const char * last_name = NULL;
    while (1) {
        int16_t next = -1;
        for (uint8_t i = 0; i < param_size; i++) {
            if (params[i].parameter_type != param_type || !params[i].visible) continue;
            if (last_name != NULL && param_name_cmp(params[i].name, last_name) <= 0) continue;
            if (next < 0 || param_name_cmp(params[i].name, params[next].name) < 0) next = i;
        }
        if (next < 0) break;
        current_parameter = (uint8_t)next;
        last_name = params[next].name;
        {
            TERM_sendVT100Code(handle, _VT100_CURSOR_SET_COLUMN, COL_A);
            ttprintf("\033[36m%s", params[current_parameter].name);

            switch (params[current_parameter].type){
            case TYPE_UNSIGNED:
                switch (params[current_parameter].size){
                case 1:
                    u_temp_buffer = *(uint8_t*)params[current_parameter].value;
                    break;
                case 2:
                    u_temp_buffer = *(uint16_t*)params[current_parameter].value;
                    break;
                case 4:
                    u_temp_buffer = *(uint32_t*)params[current_parameter].value;
                    break;
                }

                TERM_sendVT100Code(handle, _VT100_CURSOR_SET_COLUMN, COL_B);
                if(params[current_parameter].div){
                    ttprintf("\033[37m| \033[32m%u.%0*u", 
                        (u_temp_buffer/params[current_parameter].div),
                        n_number(params[current_parameter].div)-1,
                        (u_temp_buffer%params[current_parameter].div));
                }else{
                    ttprintf("\033[37m| \033[32m%u", u_temp_buffer);
                }
                break;
            case TYPE_SIGNED:
                switch (params[current_parameter].size){
                case 1:
                    i_temp_buffer = *(int8_t*)params[current_parameter].value;
                    break;
                case 2:
                    i_temp_buffer = *(int16_t*)params[current_parameter].value;
                    break;
                case 4:
                    i_temp_buffer = *(int32_t*)params[current_parameter].value;
                    break;
                }

                TERM_sendVT100Code(handle, _VT100_CURSOR_SET_COLUMN, COL_B);
                if(params[current_parameter].div){
                    uint32_t mod;
                    if(i_temp_buffer<0){
                        mod=(i_temp_buffer*-1)%params[current_parameter].div;
                    }else{
                        mod=i_temp_buffer%params[current_parameter].div;
                    }
                    
                    ttprintf("\033[37m| \033[32m%i.%0*u",
                    (i_temp_buffer/params[current_parameter].div),
                    n_number(params[current_parameter].div)-1,
                    mod);
                }else{
                    ttprintf("\033[37m| \033[32m%i", i_temp_buffer);
                }

                break;
            case TYPE_FLOAT:

                TERM_sendVT100Code(handle, _VT100_CURSOR_SET_COLUMN, COL_B);
                ttprintf("\033[37m| \033[32m%f", *(float*)params[current_parameter].value);

                break;
            case TYPE_CHAR:

                TERM_sendVT100Code(handle, _VT100_CURSOR_SET_COLUMN, COL_B);
                ttprintf("\033[37m| \033[32m%c", *(char*)params[current_parameter].value);

                break;
            case TYPE_STRING:

                TERM_sendVT100Code(handle, _VT100_CURSOR_SET_COLUMN, COL_B);
                ttprintf("\033[37m| \033[32m%s", (char*)params[current_parameter].value);
               
                break;

            }
            TERM_sendVT100Code(handle, _VT100_CURSOR_SET_COLUMN, COL_C);
            ttprintf("\033[37m| %s\r\n", params[current_parameter].help);
        }
    }
}

/**
 * @brief Print all parameters with help text
 * @param params Parameter array
 * @param param_size Number of parameters
 * @param handle Terminal handle
 * 
 * Displays runtime parameters first, then configuration parameters.
 */
void print_param_help(parameter_entry * params, uint8_t param_size, TERMINAL_HANDLE * handle){
	ttprintf("Parameters:\r\n");
	print_param_helperfunc(params, param_size, handle,PARAM_DEFAULT);
	ttprintf("\r\nConfiguration:\r\n");
	print_param_helperfunc(params, param_size, handle,PARAM_CONFIG);
}

/**
 * @brief Print single parameter value to terminal
 * @param params Parameter array
 * @param index Parameter index
 * @param handle Terminal handle
 */
void print_param(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle){
    uint32_t u_temp_buffer=0;
    int32_t i_temp_buffer=0;
    float f_temp_buffer=0.0;
    switch (params[index].type){
        case TYPE_UNSIGNED:
            switch (params[index].size){
                case 1:
                    u_temp_buffer = *(uint8_t*)params[index].value;
                    break;
                case 2:
                    u_temp_buffer = *(uint16_t*)params[index].value;
                    break;
                case 4:
                    u_temp_buffer = *(uint32_t*)params[index].value;
                    break;
            }
            if(params[index].div){
                ttprintf("\t%s=%u.%0*u\r\n",
                                params[index].name,(u_temp_buffer/params[index].div),
                                n_number(params[index].div)-1,
                                (u_temp_buffer%params[index].div));
            }else{
                ttprintf("\t%s=%u\r\n", params[index].name,u_temp_buffer);
            }
            break;
        case TYPE_SIGNED:
            switch (params[index].size){
            case 1:
                i_temp_buffer = *(int8_t*)params[index].value;
                break;
            case 2:
                i_temp_buffer = *(int16_t*)params[index].value;
                break;
            case 4:
                i_temp_buffer = *(int32_t*)params[index].value;
                break;
            }
            if(params[index].div){
                uint32_t mod;
                if(i_temp_buffer<0){
                    mod=(i_temp_buffer*-1)%params[index].div;
                }else{
                    mod=i_temp_buffer%params[index].div;
                }
                ttprintf("\t%s=%i.%0*u\r\n",
                                params[index].name,(i_temp_buffer/params[index].div),
                                n_number(params[index].div)-1,
                                mod);
            }else{
                ttprintf("\t%s=%i\r\n", params[index].name,i_temp_buffer);
            }
            break;
        case TYPE_FLOAT:
            f_temp_buffer = *(float*)params[index].value;
            ttprintf("\t%s=%f\r\n", params[index].name,f_temp_buffer);
            break;
        case TYPE_CHAR:
            ttprintf("\t%s=%c\r\n", params[index].name,*(char*)params[index].value);
            break;
        case TYPE_STRING:
            ttprintf("\t%s=%s\r\n", params[index].name,(char*)params[index].value);
            break;
        }
}

/**
 * @brief Set parameter visibility by name
 * @param params Parameter array
 * @param param_size Number of parameters
 * @param text Parameter name or prefix to match
 * @param visible New visibility value (0=hidden, non-zero=visible)
 * @return pdTRUE if parameter found and updated, pdFALSE if not found
 * 
 * Searches for longest matching parameter name (allows prefix matching)
 * and sets its visibility flag.
 */
uint8_t set_visibility(parameter_entry * params, uint8_t param_size, char* text, uint8_t visible){
	int8_t max_len=-1;
	int8_t max_index=-1;
	
	for (uint8_t current_parameter = 0; current_parameter < param_size; current_parameter++) {
		uint8_t text_len = strlen(params[current_parameter].name);
		if (strncmp(text, params[current_parameter].name, text_len) == 0) {
			if(text_len > max_len){
				max_len = text_len;
				max_index = current_parameter;
			}
		}
	}
	
	if(max_index != -1){
	   params[max_index].visible = visible;
	   return pdTRUE; 
	} else {
		return pdFALSE;
	}
}

/**
 * @brief Format parameter to string buffer
 * @param buffer Output buffer (must be large enough)
 * @param params Parameter array
 * @param index Parameter index
 * 
 * Formats parameter in semicolon-separated format for serial transmission:
 * name;value;type;size;min;max
 */
void print_param_buffer(char * buffer, parameter_entry * params, uint8_t index){
    uint32_t u_temp_buffer=0;
    int32_t i_temp_buffer=0;
    float f_temp_buffer=0.0;
    switch (params[index].type){
        case TYPE_UNSIGNED:
            switch (params[index].size){
                case 1:
                    u_temp_buffer = *(uint8_t*)params[index].value;
                    break;
                case 2:
                    u_temp_buffer = *(uint16_t*)params[index].value;
                    break;
                case 4:
                    u_temp_buffer = *(uint32_t*)params[index].value;
                    break;
            }
            if(params[index].div){
                sprintf(buffer, "%s;%u.%0*u;%u;%u;%i.%u;%i.%u",
                    params[index].name,
                    (u_temp_buffer/params[index].div),
                    n_number(params[index].div)-1,
                    (u_temp_buffer%params[index].div),
                    params[index].type,
                    params[index].size,
                    (params[index].min/params[index].div),
                    (params[index].min%params[index].div),
                    (params[index].max/params[index].div),
                    (params[index].max%params[index].div));
            }else{
                sprintf(buffer, "%s;%u;%u;%u;%u;%u",
                    params[index].name,
                    u_temp_buffer,
                    params[index].type,
                    params[index].size,
                    params[index].min,
                    params[index].max
                );
            }
            break;
        case TYPE_SIGNED:
            switch (params[index].size){
            case 1:
                i_temp_buffer = *(int8_t*)params[index].value;
                break;
            case 2:
                i_temp_buffer = *(int16_t*)params[index].value;
                break;
            case 4:
                i_temp_buffer = *(int32_t*)params[index].value;
                break;
            }
            if(params[index].div){
                sprintf(buffer, "%s;%i.%0*u;%u;%u;%i.%u;%i.%u",
                    params[index].name,
                    (i_temp_buffer/params[index].div),
                    n_number(params[index].div)-1,
                    i_temp_buffer%params[index].div,
                    params[index].type,
                    params[index].size,
                    (params[index].min/params[index].div),
                    params[index].min%params[index].div,
                    (params[index].max/params[index].div),
                    params[index].max%params[index].div);
            }else{
                sprintf(buffer, "%s;%i;%u;%u;%i;%i",
                    params[index].name,
                    i_temp_buffer,
                    params[index].type,
                    params[index].size,
                    params[index].min,
                    params[index].max);
            }
            break;
        case TYPE_FLOAT:
            f_temp_buffer = *(float*)params[index].value;
            sprintf(buffer, "%s;%f;%u;%u;%i;%i",
                params[index].name,
                f_temp_buffer,
                params[index].type,
                params[index].size,
                params[index].min,
                params[index].max);
            break;
        case TYPE_CHAR:
            sprintf(buffer, "%s;%c;%u;%u;%s;%s",
                params[index].name,
                *(char*)params[index].value,
                params[index].type,
                params[index].size,
                "NULL",
                "NULL");
            break;
        case TYPE_STRING:
            sprintf(buffer, "%s;%s;%u;%u;%s;%s",
                params[index].name,
                (char*)params[index].value,
                params[index].type,
                params[index].size,
                "NULL",
                "NULL");
            break;
        }
}


/**
 * @brief Read one EEPROM row
 * @param row Row number (0-127 for 2KB EEPROM)
 * @param buffer Buffer to receive 16 bytes
 * @return 1 on success
 */
uint8_t EEPROM_Read_Row(uint8_t row, uint8_t * buffer){
	uint16_t addr;
	addr = row * CY_EEPROM_SIZEOF_ROW;
	for(uint8_t i = 0; i<CY_EEPROM_SIZEOF_ROW;i++){
		*buffer=EEPROM_READ_BYTE(addr+i);
		buffer++;
	}
	return 1;
}

/**
 * @brief Buffered EEPROM write to minimize wear
 * @param byte Byte to write
 * @param address EEPROM address
 * @param flush Force write of current row buffer if non-zero
 * @return 1 if byte changed, 0 if unchanged
 * 
 * Buffers writes by row, only writing when row changes or flush requested.
 * This minimizes EEPROM wear by avoiding redundant writes.
 */
uint8_t EEPROM_buffer_write(uint8_t byte, uint16_t address, uint8_t flush){
    if(address >= CY_EEPROM_SIZE) return 0;
    byte_cnt++;
    static uint8_t eeprom_buffer[CY_EEPROM_SIZEOF_ROW];
    static uint16_t last_row = 0xFFFF;
    static uint8_t changed=0;
    uint8_t ret_change=0;
    uint16_t rowNumber;
    uint16_t byteNumber;
    rowNumber = address/(uint16_t)CY_EEPROM_SIZEOF_ROW;
    byteNumber = address - (rowNumber * ((uint16_t)CY_EEPROM_SIZEOF_ROW));
    if(last_row==0xFFFF){
        last_row=rowNumber;
        EEPROM_Read_Row(rowNumber,eeprom_buffer);
    }else if(last_row!=rowNumber){
        if(changed){
            EEPROM_WRITE_ROW(last_row,eeprom_buffer);
        }
        EEPROM_Read_Row(rowNumber,eeprom_buffer);
        changed=0;
    }
    if(eeprom_buffer[byteNumber]!=byte){
       eeprom_buffer[byteNumber]=byte;
       changed=1;
       ret_change=1;
    }

    last_row = rowNumber;

    if(flush && changed){
        last_row = 0xFFFF;
        EEPROM_WRITE_ROW(rowNumber,eeprom_buffer);
        changed = 0;
    }else if(flush){
        last_row = 0xFFFF;
    }
    return ret_change;
}

/**
 * @brief Calculate djb2 hash of string
 * @param cp Null-terminated string
 * @return 32-bit hash value
 * 
 * Uses djb2 algorithm: hash = hash * 33 ^ byte
 * Used for parameter name hashing in EEPROM storage.
 */
uint32_t djb_hash(const char* cp)
{
	uint32_t hash = 5381;
	while (*cp)
		hash = 33 * hash ^ (unsigned char) *cp++;
	return hash;
}

/**
 * @brief Check for parameter name hash collisions
 * @param params Parameter array
 * @param param_size Number of parameters
 * @param handle Terminal handle for output
 * 
 * Validates that all PARAM_CONFIG parameters have unique djb2 hashes.
 * Hash collisions would cause EEPROM storage conflicts.
 */
void EEPROM_check_hash(parameter_entry * params, uint8_t param_size, TERMINAL_HANDLE * handle){
    uint32_t temp_hash1;
    uint32_t temp_hash2;
    uint32_t collision=0;
    for (uint8_t  current_parameter = 0; current_parameter < param_size; current_parameter++) {
        if(params[current_parameter].parameter_type == PARAM_CONFIG){
            temp_hash1=djb_hash(params[current_parameter].name);
            for (uint8_t  n = 0; n < current_parameter; n++) {
                if(params[n].parameter_type == PARAM_CONFIG){
                    temp_hash2=djb_hash(params[n].name);
                    if(temp_hash1==temp_hash2){
                        ttprintf("Found collision %s <-> %s\r\n", params[current_parameter].name, params[n].name);
                        collision=1;
                    }
                }
            }
            for (uint8_t  n = current_parameter+1; n < param_size; n++) {
                if(params[n].parameter_type == PARAM_CONFIG){
                    temp_hash2=djb_hash(params[n].name);
                    if(temp_hash1==temp_hash2){
                        ttprintf("Found collision %s <-> %s\r\n", params[current_parameter].name, params[n].name);
                        collision=1;
                    }
                }
            }
        }
    }
    if(collision==0){
        ttprintf("Check for hash collision done.\r\n");   
    }
}

/**
 * @brief Write configuration parameters to EEPROM
 * @param params Parameter array
 * @param param_size Number of parameters
 * @param eeprom_offset Starting EEPROM address (usually 0)
 * @param handle Terminal handle for output
 * 
 * EEPROM format:
 * - Header: 0x00 0xC0 0xFF 0xEE 0x00
 * - For each PARAM_CONFIG parameter:
 *   - 4 bytes: djb2 hash of parameter name
 *   - 1 byte: parameter size
 *   - N bytes: parameter value
 * - Trailer: 0xDE 0xAD 0xBE 0xEF 0x00
 * 
 * Only writes changed bytes to minimize EEPROM wear.
 */
void EEPROM_write_conf(parameter_entry * params, uint8_t param_size, uint16_t eeprom_offset ,TERMINAL_HANDLE * handle){
    byte_cnt=0;
	uint16_t count = eeprom_offset;
	uint8_t change_flag = 0;
	uint16_t change_count = 0;
	uint32_t temp_hash=0;
	uint16_t param_count=0;

    //Never start a dataset that cannot fit into EEPROM (5-byte header + params + 5-byte trailer).
    uint32_t required = (uint32_t)eeprom_offset + 10;
    for (uint8_t i = 0; i < param_size; i++) {
        if(params[i].parameter_type == PARAM_CONFIG) required += 5 + params[i].size;
    }
    if(required > CY_EEPROM_SIZE){
        alarm_push(ALM_PRIO_CRITICAL, "EEPROM: Configuration does not fit", required);
        ttprintf("ERROR: configuration needs %u bytes, EEPROM has %u\r\n", required, (unsigned)CY_EEPROM_SIZE);
        return;
    }

        EEPROM_buffer_write(0x00, count,0);
		count++;
		EEPROM_buffer_write(0xC0, count,0);
		count++;
		EEPROM_buffer_write(0xFF, count,0);
		count++;
		EEPROM_buffer_write(0xEE, count,0);
		count++;
		EEPROM_buffer_write(0x00, count,0);
		count++;
		for (uint8_t  current_parameter = 0; current_parameter < param_size; current_parameter++) {
            if(params[current_parameter].parameter_type == PARAM_CONFIG){
                param_count++;
                change_flag = 0;
                temp_hash=djb_hash(params[current_parameter].name);
                EEPROM_buffer_write(temp_hash, count ,0);
                count++;
                EEPROM_buffer_write(temp_hash>>8,count,0);
                count++;
                EEPROM_buffer_write(temp_hash>>16,count,0);
                count++;
                EEPROM_buffer_write(temp_hash>>24,count,0);
                count++;
                EEPROM_buffer_write(params[current_parameter].size,count,0);
                count++;
                for(uint8_t i=0;i<params[current_parameter].size;i++){
                    change_flag |= EEPROM_buffer_write(*(i+(uint8_t *)params[current_parameter].value), count,0);
                    count++;
                }
                if (change_flag) {
                    change_count++;
                }
            }
		}
		EEPROM_buffer_write(0xDE, count,0);
		count++;
		EEPROM_buffer_write(0xAD, count,0);
		count++;
		EEPROM_buffer_write(0xBE, count,0);
		count++;
		EEPROM_buffer_write(0xEF, count,0);
        count++;
		EEPROM_buffer_write(0x00, count,1);
        alarm_push(ALM_PRIO_INFO, "EEPROM: Dataset written changes", change_count);
		ttprintf("%i / %i new config params written. %i bytes from 2048 used.\r\n", change_count, param_count, byte_cnt);
        dataset_not_valid = pdFALSE;
}

/**
 * @brief Config parameters the last EEPROM_read_conf didn't find in the dataset
 * @param indices Filled with their indices in the parameter array (may be NULL)
 * @return Number of missing parameters (at most EEPROM_MAX_MISSING)
 */
uint8_t EEPROM_missing_params(const uint8_t ** indices){
    if(indices != NULL) *indices = missing_params;
    return missing_count;
}

/**
 * @brief Check if EEPROM dataset is valid
 * @return pdTRUE if dataset has errors, pdFALSE if valid
 */
uint8_t EEPROM_not_valid(){   
	return dataset_not_valid;
}

#ifndef BOOT
/** @brief Config parameters a firmware update removed: an older dataset may still hold them, they are skipped without a warning */
static const char * const EEPROM_retired_params[] = {
    "minDutyOffset",    //replaced by min_music_pw
};

/**
 * @brief Check whether a dataset entry belongs to a removed config parameter
 * @param id The entry's 4 hash bytes, as stored
 * @return pdTRUE if it is one of EEPROM_retired_params
 */
static uint8_t EEPROM_is_retired(const uint8_t * id){
    for(uint8_t n = 0; n < sizeof(EEPROM_retired_params) / sizeof(EEPROM_retired_params[0]); n++){
        uint32_t hash = djb_hash(EEPROM_retired_params[n]);
        if((uint8_t)hash == id[0] && (uint8_t)(hash>>8) == id[1] && (uint8_t)(hash>>16) == id[2] && (uint8_t)(hash>>24) == id[3]) return pdTRUE;
    }
    return pdFALSE;
}
#endif

/**
 * @brief Read configuration parameters from EEPROM
 * @param params Parameter array
 * @param param_size Number of parameters
 * @param eeprom_offset Starting EEPROM address (usually 0)
 * @param handle Terminal handle for output
 * 
 * Validates magic header (0x00 0xC0 0xFF 0xEE), reads parameters by
 * matching djb2 hash, checks parameter sizes, and reports errors for:
 * - Missing magic header (old or corrupt dataset)
 * - Unknown parameter IDs in EEPROM (not the removed ones in EEPROM_retired_params)
 * - Parameter size mismatches (code/EEPROM mismatch)
 * 
 * Parameters missing from the dataset (added by a firmware update) keep their defaults and are no error;
 * EEPROM_missing_params lists them.
 * 
 * Sets dataset_not_valid flag if any errors detected (an unknown ID only warns).
 */
void EEPROM_read_conf(parameter_entry * params, uint8_t param_size, uint16_t eeprom_offset ,TERMINAL_HANDLE * handle){
    uint16_t addr=eeprom_offset;
    uint32_t temp_hash=0;
    uint8_t data[DATASET_BYTES];
    uint16_t param_count=0;
    uint16_t change_count=0;
    uint8_t change_flag=0;
    missing_count = 0;
        if(((uint32_t)addr + DATASET_BYTES) > CY_EEPROM_SIZE) return;
        for(int i=0;i<DATASET_BYTES;i++){
            data[i] = EEPROM_READ_BYTE(addr);
            addr++;
        }
        if(!(data[0]== 0x00 && data[1] == 0xC0 && data[2] == 0xFF && data[3] == 0xEE)) {
            #ifndef BOOT
            alarm_push(ALM_PRIO_WARN, "EEPROM: No or old dataset found", ALM_NO_VALUE);
            ttprintf("WARNING: No or old EEPROM dataset found\r\n");
            dataset_not_valid = pdTRUE;
            #endif
            return;
        }

    while(addr<CY_EEPROM_SIZE){
        if(((uint32_t)addr + DATASET_BYTES) > CY_EEPROM_SIZE) break;
        change_flag=0;
        for(int i=0;i<DATASET_BYTES;i++){
            data[i] = EEPROM_READ_BYTE(addr);
            addr++;
        }
        if(data[0]== 0xDE && data[1] == 0xAD && data[2] == 0xBE && data[3] == 0xEF) break;
        uint8_t current_parameter=0;
        for ( current_parameter = 0; current_parameter < param_size; current_parameter++) {
            if(params[current_parameter].parameter_type==PARAM_CONFIG){
                temp_hash=djb_hash(params[current_parameter].name);
                if((uint8_t)temp_hash == data[0] && (uint8_t)(temp_hash>>8) == data[1]&& (uint8_t)(temp_hash>>16) == data[2]&& (uint8_t)(temp_hash>>24) == data[3]){
                    if((params[current_parameter].size == data[4]) && (((uint32_t)addr + data[4]) <= CY_EEPROM_SIZE)){
                        for(uint8_t i=0;i<data[4];i++){   //Dataset layout: 4byte hash + 1 byte size + data
                            *(i+(uint8_t * )params[current_parameter].value) = EEPROM_READ_BYTE(addr);
                            addr++;
                        }
                        change_count++;
                        change_flag=1;
                    } else {  //Size mismatch
                        uint32_t val = (params[current_parameter].size * 10000) + data[4];
                        dataset_not_valid = pdTRUE;
                        #ifndef BOOT
                        char * buffer = pvPortMalloc(64);                  
                        ttprintf("ERROR: Parameter [%s] size mismatch expected: %u dataset: %u\r\n", params[current_parameter].name, params[current_parameter].size, data[4]); 
                        if(buffer != NULL){
                            snprintf(buffer, 64, "EEPROM: Parameter [%s] size mismatch", params[current_parameter].name);
                            alarm_push(ALM_PRIO_CRITICAL, buffer, val);  //Buffer is freed during alarm push to Teslaterm
                        } else {
                            alarm_push(ALM_PRIO_CRITICAL, "EEPROM: Parameter size mismatch and malloc failed", val);
                        }
                        #endif
                    }
                    break;
                }
            }
        }
        if(!change_flag){
            if(data[4] == 0 || (((uint32_t)addr + data[4]) > CY_EEPROM_SIZE)) break;
            addr += data[4];
        }
        
        if(current_parameter == param_size){
            #ifndef BOOT
            if(EEPROM_is_retired(data)) continue;   //a removed parameter: skipped above, no warning
            alarm_push(ALM_PRIO_WARN, "EEPROM: Found unknown ID", data[0]);
            ttprintf("WARNING: Unknown param ID %i found in EEPROM\r\n", data[0]);
            #endif
        }
    }
    uint8_t found_param=0;
    for (uint8_t current_parameter = 0; current_parameter < param_size; current_parameter++) {
        if(params[current_parameter].parameter_type==PARAM_CONFIG){
            param_count++;
            found_param=0;
            addr = DATASET_BYTES + eeprom_offset; //Skip header
            temp_hash=djb_hash(params[current_parameter].name);
            while(addr<CY_EEPROM_SIZE){
                if(((uint32_t)addr + DATASET_BYTES) > CY_EEPROM_SIZE) break;
                for(int i=0;i<DATASET_BYTES;i++){
                    data[i] = EEPROM_READ_BYTE(addr);
                    addr++;
                }
                if(data[0] == 0xDE && data[1] == 0xAD && data[2] == 0xBE && data[3] == 0xEF) break;
                if(data[4] == 0 || (((uint32_t)addr + data[4]) > CY_EEPROM_SIZE)) break;
                if((uint8_t)temp_hash == data[0] && (uint8_t)(temp_hash>>8) == data[1]&& (uint8_t)(temp_hash>>16) == data[2]&& (uint8_t)(temp_hash>>24) == data[3]){
                        found_param = 1;
                }
                addr += data[4];
            }
            if(!found_param){
                //not in the dataset (a parameter added by a firmware update): it keeps its default and is no fault.
                //EEPROM_missing_params lists it, the caller writes the dataset again with it
                if(missing_count < EEPROM_MAX_MISSING){
                    missing_params[missing_count++] = current_parameter;
                }else{
                    dataset_not_valid = pdTRUE; //too many to list: a dataset of something else, not an older one
                }
                #ifndef BOOT
                ttprintf("Param [%s] not in EEPROM, default kept\r\n",params[current_parameter].name);
                #endif
            }
        }
    }
    #ifndef BOOT
    alarm_push(ALM_PRIO_INFO, "EEPROM: Dataset loaded", ALM_NO_VALUE);
    ttprintf("%i / %i config params loaded\r\n", change_count, param_count);
    if(dataset_not_valid){
        ttprintf("There were critical errors during load. Check configuration and run [eeprom save] to clear this error\r\n");    
    }
    #endif
}




/**
 * @brief Get character from terminal without echo
 * @param handle Terminal handle
 * @param xTicksToWait Timeout in ticks (0 = no wait, portMAX_DELAY = wait forever)
 * @return Character received, or 0 if timeout
 * 
 * Releases terminal semaphore during wait to allow other tasks access.
 */
uint8_t getch(TERMINAL_HANDLE * handle, TickType_t xTicksToWait){
	uint8_t c=0;
	if(xTicksToWait>0){
		xSemaphoreGive(portM->term_block);
	}
	xStreamBufferReceive(portM->rx,&c,1,xTicksToWait);
	if(xTicksToWait>0){
		xSemaphoreTake(portM->term_block, portMAX_DELAY);
	}
	return c;
}

/**
 * @brief Get character from terminal with echo
 * @param handle Terminal handle
 * @param xTicksToWait Timeout in ticks
 * @return Character received, or 0 if timeout
 * 
 * Like getch() but echoes received character back to terminal.
 */
uint8_t getche(TERMINAL_HANDLE * handle, TickType_t xTicksToWait){
	uint8_t c=0;
	if(xTicksToWait>0){
		xSemaphoreGive(portM->term_block);
	}
	xStreamBufferReceive(portM->rx,&c,1,xTicksToWait);
	if(xTicksToWait>0){
		xSemaphoreTake(portM->term_block, portMAX_DELAY);
	}
	if(c){
		xStreamBufferSend(portM->tx,&c,1,0);
	}
	return c;
}

/**
 * @brief Check if character available in receive buffer
 * @param handle Terminal handle
 * @return pdTRUE if character waiting, pdFALSE if buffer empty
 */
uint8_t kbhit(TERMINAL_HANDLE * handle){
	if(xStreamBufferIsEmpty(portM->rx)){
		return pdFALSE;
	}else{
		return pdTRUE;
	}
}

/** @brief Ctrl+C character code */
#define CTRL_C  0x03

/**
 * @brief Wait for break character (Ctrl+C or 'q')
 * @param handle Terminal handle
 * @param ms_to_wait Wait time in milliseconds
 * @return pdTRUE to continue loop, pdFALSE if break detected
 * 
 * Used in command loops to allow user interruption. Checks for:
 * - Ctrl+C (0x03)
 * - 'q' key
 */
uint8_t Term_check_break(TERMINAL_HANDLE * handle, uint32_t ms_to_wait){
	uint8_t c = getch(handle,ms_to_wait /portTICK_RATE_MS);
	if(c == CTRL_C || c == 'q'){  //0x03 = CTRL+C
		return pdFALSE;
	}else{
		return pdTRUE;
	} 
}
