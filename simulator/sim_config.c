/*
 * Command line options of the simulator and its settings file, see sim_config.h.
 *
 * The settings file is applied like a "set" of each parameter on the command line (updateDefaultFunction), then written
 * into the simulated EEPROM, so the normal eeprom_load at startup applies everything as on a real UD3. With --config the
 * simulated EEPROM only lives in memory; an "eeprom save" writes the parameters back into the file (unless read-only).
 */
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"

#include "sim_config.h"
#include "cli_common.h"
#include "console.h"

#define DEFAULT_FIBERNET_BAUD 460800
// Longest value in the file (strings are at most a few dozen characters on the UD3)
#define MAX_VALUE 128
// The file is written once no EEPROM row was written for this long (a save writes many rows)
#define SAVE_DELAY_MS 200

sim_options_t sim_options = {.port = -1};

static volatile uint8_t eeprom_dirty = 0;
static volatile TickType_t eeprom_written_at = 0;
// Set while sim_config_load writes the settings from the file into the EEPROM (no need to save them back)
static uint8_t loading = 0;

static void usage(const char * bin) {
    fprintf(stderr,
        "Usage: %s [--port N] [--config FILE [--config-readonly]] [--fibernet[=BAUD]] [--no-pty]\n"
        "  --port N            UDP port for MIN (0: any free port), default %d\n"
        "  --config FILE       settings from FILE (JSON as exported by Teslaterm) instead of eeprom.txt;\n"
        "                      \"eeprom save\" writes them back into FILE\n"
        "  --config-readonly   never write FILE (saved settings are kept until the sim stops)\n"
        "  --fibernet[=BAUD]   limit the link like a UD3 behind a Fibernet (default %d baud)\n"
        "  --no-pty            no pseudo terminal at /tmp/ud3sim-uart\n"
        "Environment: UD3SIM_EXIT_ON_STDIN_CLOSE=1 ends the simulator when its stdin is closed\n",
        bin, 1337, DEFAULT_FIBERNET_BAUD);
}

void sim_parse_args(int argc, char ** argv) {
    // Whoever reads the console through a pipe (Teslaterm) gets each line right away
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char * exit_on_close = getenv("UD3SIM_EXIT_ON_STDIN_CLOSE");
    sim_options.exit_on_stdin_close = exit_on_close != NULL && strcmp(exit_on_close, "1") == 0;
    static struct option options[] = {
        {"port", required_argument, 0, 'p'},
        {"config", required_argument, 0, 'c'},
        {"config-readonly", no_argument, 0, 'r'},
        {"fibernet", optional_argument, 0, 'f'},
        {"no-pty", no_argument, 0, 'n'},
        {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0},
    };
    int option;
    while((option = getopt_long(argc, argv, "p:c:rf::nh", options, NULL)) != -1) {
        switch(option) {
            case 'p':
                sim_options.port = atoi(optarg);
                if(sim_options.port < 0 || sim_options.port > 65535) {
                    fprintf(stderr, "Invalid port %s\n", optarg);
                    exit(2);
                }
                break;
            case 'c':
                sim_options.config_path = optarg;
                break;
            case 'r':
                sim_options.config_readonly = 1;
                break;
            case 'f':
                sim_options.fibernet_baud = optarg ? (uint32_t) strtoul(optarg, NULL, 10) : DEFAULT_FIBERNET_BAUD;
                if(sim_options.fibernet_baud == 0) {
                    fprintf(stderr, "Invalid Fibernet baud rate %s\n", optarg);
                    exit(2);
                }
                break;
            case 'n':
                sim_options.no_pty = 1;
                break;
            case 'h':
                usage(argv[0]);
                exit(0);
            default:
                usage(argv[0]);
                exit(2);
        }
    }
    if(sim_options.config_readonly && !sim_options.config_path) {
        fprintf(stderr, "--config-readonly needs --config FILE\n");
        exit(2);
    }
}

/* ---- Reading the settings file: a flat JSON object, values as strings, numbers or true/false ---- */

static const char * skip_space(const char * p) {
    while(*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

/* A JSON string at p (at its opening quote) into out; returns the position after it, NULL if it is invalid */
static const char * read_string(const char * p, char * out, size_t size) {
    if(*p != '"') return NULL;
    p++;
    size_t length = 0;
    while(*p && *p != '"') {
        char c = *p++;
        if(c == '\\') {
            c = *p++;
            switch(c) {
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'u': {
                    // Only ASCII is useful on the UD3
                    unsigned code = 0;
                    if(sscanf(p, "%4x", &code) != 1) return NULL;
                    p += 4;
                    c = code < 0x80 ? (char) code : '?';
                    break;
                }
                case 0: return NULL;
                default: break; // \" \\ \/
            }
        }
        if(length + 1 < size) out[length++] = c;
    }
    if(*p != '"') return NULL;
    out[length] = 0;
    return p + 1;
}

/* A number, true, false or null at p as text */
static const char * read_token(const char * p, char * out, size_t size) {
    size_t length = 0;
    while(*p && *p != ',' && *p != '}' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
        if(length + 1 < size) out[length++] = *p;
        p++;
    }
    out[length] = 0;
    if(length == 0) return NULL;
    if(strcmp(out, "true") == 0) strcpy(out, "1");
    if(strcmp(out, "false") == 0) strcpy(out, "0");
    return p;
}

static void format_value(uint8_t index, char * out, size_t size);

static int find_parameter(const char * name) {
    uint8_t count = get_conf_size();
    for(uint8_t i = 0; i < count; i++) {
        if(confparam[i].parameter_type == PARAM_CONFIG && strcmp(confparam[i].name, name) == 0) return i;
    }
    return -1;
}

static char * read_file(const char * path) {
    FILE * file = fopen(path, "rb");
    if(file == NULL) return NULL;
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    char * text = malloc(size + 1);
    if(text == NULL || fread(text, 1, size, file) != (size_t) size) {
        free(text);
        fclose(file);
        return NULL;
    }
    text[size] = 0;
    fclose(file);
    return text;
}

/* Applies the settings in the file; returns 0 if the file is not valid JSON of the expected form */
static int apply_file(const char * text, TERMINAL_HANDLE * handle) {
    char name[64];
    char value[MAX_VALUE];
    unsigned applied = 0, unknown = 0, rejected = 0;
    const char * p = skip_space(text);
    if(*p != '{') return 0;
    p = skip_space(p + 1);
    if(*p == '}') return 1;
    while(1) {
        p = read_string(p, name, sizeof(name));
        if(p == NULL) return 0;
        p = skip_space(p);
        if(*p != ':') return 0;
        p = skip_space(p + 1);
        p = *p == '"' ? read_string(p, value, sizeof(value)) : read_token(p, value, sizeof(value));
        if(p == NULL) return 0;
        int index = find_parameter(name);
        char current[MAX_VALUE];
        if(index >= 0) format_value(index, current, sizeof(current));
        if(index < 0) {
            unknown++;
        } else if(strcmp(current, value) == 0) {
            // Already so (some defaults are outside their own range, e.g. 255 for "not set", and can't be set again)
            applied++;
        } else if(updateDefaultFunction(confparam, value, index, handle)) {
            applied++;
        } else {
            rejected++;
            console_print("Settings file: %s = \"%s\" is not valid here, the default stays\n", name, value);
        }
        p = skip_space(p);
        if(*p == ',') {
            p = skip_space(p + 1);
            continue;
        }
        if(*p == '}') break;
        return 0;
    }
    console_print("Settings file: %u settings applied, %u unknown, %u not valid\n", applied, unknown, rejected);
    return 1;
}

void sim_config_load(TERMINAL_HANDLE * handle) {
    if(sim_options.config_path == NULL) return;
    char * text = read_file(sim_options.config_path);
    if(text == NULL) {
        if(sim_options.config_readonly) {
            fprintf(stderr, "Can't read the settings file %s\n", sim_options.config_path);
            exit(3);
        }
        // Written with the first "eeprom save"
        console_print("Settings file %s does not exist yet: default settings\n", sim_options.config_path);
        return;
    }
    int valid = apply_file(text, handle);
    free(text);
    if(!valid) {
        fprintf(stderr, "The settings file %s is not a JSON object of settings\n", sim_options.config_path);
        exit(3);
    }
    // Into the simulated EEPROM: eeprom_load applies them like on a real UD3
    loading = 1;
    EEPROM_write_conf(confparam, get_conf_size(), 0, handle);
    loading = 0;
}

/* ---- Writing the settings file ---- */

static void write_escaped(FILE * file, const char * text) {
    fputc('"', file);
    for(; *text; text++) {
        unsigned char c = (unsigned char) *text;
        if(c == '"' || c == '\\') {
            fputc('\\', file);
            fputc(c, file);
        } else if(c < 0x20) {
            fprintf(file, "\\u%04x", c);
        } else {
            fputc(c, file);
        }
    }
    fputc('"', file);
}

/* The value of a parameter as Teslaterm shows it (the second field of config_get's "name;value;type;...") */
static void format_value(uint8_t index, char * out, size_t size) {
    parameter_entry * param = &confparam[index];
    if(param->type == TYPE_STRING) {
        snprintf(out, size, "%s", (char *) param->value);
        return;
    }
    if(param->type == TYPE_CHAR) {
        snprintf(out, size, "%c", *(char *) param->value);
        return;
    }
    char line[256];
    print_param_buffer(line, confparam, index);
    char * start = strchr(line, ';');
    char * end = start ? strchr(start + 1, ';') : NULL;
    if(start == NULL || end == NULL) {
        out[0] = 0;
        return;
    }
    *end = 0;
    snprintf(out, size, "%s", start + 1);
}

static void write_file(void) {
    char temp[1024];
    snprintf(temp, sizeof(temp), "%s.tmp", sim_options.config_path);
    FILE * file = fopen(temp, "w");
    if(file == NULL) {
        console_print("Can't write the settings file %s\n", temp);
        return;
    }
    fputs("{\n", file);
    uint8_t count = get_conf_size();
    uint8_t first = 1;
    char value[MAX_VALUE];
    for(uint8_t i = 0; i < count; i++) {
        if(confparam[i].parameter_type != PARAM_CONFIG) continue;
        format_value(i, value, sizeof(value));
        fputs(first ? "  " : ",\n  ", file);
        write_escaped(file, confparam[i].name);
        fputs(": ", file);
        write_escaped(file, value);
        first = 0;
    }
    fputs("\n}\n", file);
    fclose(file);
    if(rename(temp, sim_options.config_path) != 0) {
        console_print("Can't replace the settings file %s\n", sim_options.config_path);
        return;
    }
    console_print("Settings saved to %s\n", sim_options.config_path);
}

void sim_config_eeprom_written(void) {
    if(loading || sim_options.config_readonly) return;
    eeprom_written_at = xTaskGetTickCount();
    eeprom_dirty = 1;
}

static void tsk_sim_config(void * parameters) {
    (void) parameters;
    while(1) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if(eeprom_dirty && (xTaskGetTickCount() - eeprom_written_at) >= pdMS_TO_TICKS(SAVE_DELAY_MS)) {
            eeprom_dirty = 0;
            write_file();
        }
    }
}

void sim_config_start_task(void) {
    if(sim_options.config_path == NULL || sim_options.config_readonly) return;
    xTaskCreate(tsk_sim_config, "SimConfig", 1024, NULL, 1, NULL);
}
