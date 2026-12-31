/*
 * Command line options of the simulator, and its settings file (--config).
 *
 *   ud3sim [--port N] [--config FILE [--config-readonly]] [--fibernet[=BAUD]] [--no-pty]
 *
 *   --port N            UDP port for MIN (0: any free port). Default: MIN_PORT (compile time, 1337).
 *                       The port in use is printed as a line "UD3SIM_PORT=<n>" (for Teslaterm).
 *   --config FILE       Settings from FILE instead of eeprom.txt: a JSON object {"name": "value", ...}, the format of
 *                       Teslaterm's settings export (Export JSON). "eeprom save" writes the settings back into FILE.
 *   --config-readonly   FILE is only read: "eeprom save" keeps the settings in the simulated EEPROM until the sim stops.
 *   --fibernet[=BAUD]   Behave like a UD3 behind a Fibernet: the link is limited to the speed of the fiber UART
 *                       (default 460800 baud, 8N1) and packets from the PC are dropped when Fibernet's send queue
 *                       (35 packets) is full. A model of the limits, not Fibernet's code.
 *   --no-pty            No pseudo terminal at /tmp/ud3sim-uart (it belongs to the first simulator started).
 *
 *   Environment variable UD3SIM_EXIT_ON_STDIN_CLOSE=1 (set by Teslaterm): the simulator ends when its stdin is closed,
 *   i.e. when the program that started it is gone. Without it a closed stdin changes nothing. A variable and not an
 *   option, because a simulator that doesn't know an option refuses to start.
 */
#ifndef SIM_CONFIG_H
#define SIM_CONFIG_H

#include <stdint.h>
#include "cli_basic.h"

typedef struct {
    // UDP port, -1: MIN_PORT
    int port;
    // Settings file, NULL: eeprom.txt in the working directory
    const char * config_path;
    uint8_t config_readonly;
    // Speed of the simulated Fibernet link, 0: no Fibernet (unlimited, like USB)
    uint32_t fibernet_baud;
    uint8_t no_pty;
    uint8_t exit_on_stdin_close;
} sim_options_t;

extern sim_options_t sim_options;

void sim_parse_args(int argc, char ** argv);

/* Before eeprom_load: puts the settings from the --config file into the simulated EEPROM */
void sim_config_load(TERMINAL_HANDLE * handle);

/* The simulated EEPROM was written (with --config: the settings are saved to the file shortly after) */
void sim_config_eeprom_written(void);

/* With a writable --config file: starts the task that writes saved settings into it */
void sim_config_start_task(void);

#endif
