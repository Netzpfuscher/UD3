/*
 * ud3synth: the UD3 firmware's MIDI -> VMS -> signal generator chain, compiled for the PC, rendering the generated
 * pulse train as audio. The firmware sources are compiled unchanged (see build scripts); this file only drives them
 * the way the RTOS and the hardware would:
 *
 *  - every 1 ms tick: MIDI messages are handed to MidiProcessor_processCmd (as tsk_midi does), VMS_run() runs (as
 *    VMSW_task does), COMP_compress() runs every 10 ticks (as COMP_task does), and one iteration of SigGen_task runs.
 *  - The pulses SigGen_task queues are read in time order, like the interrupter timer ISR would, and drawn into an audio
 *    buffer: each pulse is a rectangle of its ontime, scaled by its current, at the time the timer would fire it
 *    (same model as the simulator's tsk_audio.c).
 */
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "cli_common.h"
#include "interrupter.h"
#include "SignalGenerator.h"
#include "VMS.h"
#include "VMSWrapper.h"
#include "NoteMapper.h"
#include "MidiProcessor.h"
#include "DutyCompressor.h"

/* Defined in DutyCompressor.c (COMP_task calls it every 10 ms), not declared in its header */
void COMP_compress();
#include "nvm.h"
#include "RingBuffer/include/RingBuffer.h"
#include "DLL/include/DLL.h"
#include "ud3synth.h"
#include "alarmevent.h"
#include "ZCDtoPWM.h"
#include "tasks/tsk_midi.h"
#include "tasks/tsk_eth_common.h"
#include "tasks/tsk_sid.h"
#include "SidProcessor.h"
#include "clock.h"

#define COUNTS_PER_MS 32000u      /* SIGGEN_MS_TO_PERIOD_COUNT(1): the pulse timer runs at 32 MHz */
#define COUNTS_PER_SECOND 32000000.0
#define ACCU_SIZE 65536u          /* future samples (a pulse can be up to ~11 ms long) */

/* Provided by the wrapper units around firmware files */
void ud3synth_siggen_tick(void);
SigGen_taskData_t *ud3synth_siggen_data(void);
void ud3synth_vms_write(uint8_t *payload, uint8_t len);
uint32_t ud3synth_vms_active_blocks(uint16_t *out, uint32_t max);
void ud3synth_rtos_set_tick(TickType_t tick);
void ud3synth_rtos_init(void);

static uint32_t sampleRate = 48000;
static double countsPerSample;
/* Absolute time (32 MHz counts) of the last pulse the "ISR" fired */
static uint64_t pulseClock;
/* A pulse that was read from the buffer but is due after the current tick */
static SigGen_pulseData_t heldPulse;
static int hasHeldPulse;
static uint64_t tick;
/* tsk_sid.c's state (that file needs the hardware headers, so its loop body is in runTick) */
static uint32_t sidNextFrame = 4294967295u;
static uint32_t sidLastFrame = 4294967295u;
static SIDFrame_t sidFrame;
static uint64_t renderedSamples;
static float accu[ACCU_SIZE];
static float gain = 1.0f / 4096.0f;
/* DC blocker: the pulse train is unipolar, a speaker isn't */
static float dcLastIn, dcLastOut;
static float dcR = 0.995f;

/* Slight low pass that takes the edge off the square pulses, like the MIDIStick's "ma = (x + ma) >> 1" at 48 kHz.
 * That one-pole filter has its -3 dB point at cos(w) = 0.75, i.e. 5.52 kHz at 48 kHz. The coefficient is computed for
 * the actual sample rate so the cutoff stays the same: y += a * (x - y). */
#define LOWPASS_CUTOFF_HZ 5521.0
static float lpState;
static float lpA = 0.5f;

static uint8_t scratch[4096];
static float output[8192];

uint32_t ud3synth_abi_version(void) {
    return UD3SYNTH_ABI_VERSION;
}

uint8_t *ud3synth_scratch(void) {
    return scratch;
}

/* Buffer ud3synth_render can write to when called from JavaScript (8192 frames) */
float *ud3synth_output(void) {
    return output;
}

static uint32_t debugPulses;
/* Ontime of the pulses drawn since the last ud3synth_take_ontime_us, in µs (the coil's duty cycle) */
static uint64_t ontimeUs;

/* Ontime of the pulses since the last call in µs: with the time in between, the duty cycle the coil would fire at */
uint32_t ud3synth_take_ontime_us(void) {
    uint32_t taken = (uint32_t) ontimeUs;
    ontimeUs = 0;
    return taken;
}

/* Number of audible pulses rendered so far (for tests) */
uint32_t ud3synth_debug_pulses(void) {
    return debugPulses;
}

/* Tests: print every pulse */
int ud3synth_debug_trace;
int printf(const char *, ...);

static void addPulse(const SigGen_pulseData_t *pulse) {
    pulseClock += (uint64_t) pulse->period;
    if (ud3synth_debug_trace > 0) {
        --ud3synth_debug_trace;
        printf("    pulse at %.3f ms: period %.1f us, ontime %d us, current %d\n", pulseClock / 32000.0,
               pulse->period / 32.0, (int) pulse->onTime, (int) pulse->current);
    }
    if (pulse->onTime <= 0 || pulse->current <= 0) {
        return;
    }
    ++debugPulses;
    ontimeUs += (uint64_t) pulse->onTime;
    /* onTime is in µs (SIGGEN_US_TO_OT_COUNT), current is the DAC value of the current limit */
    double start = pulseClock / countsPerSample;
    double length = pulse->onTime * 1e-6 * sampleRate;
    double end = start + length;
    float level = (float) pulse->current;
    uint64_t first = (uint64_t) start;
    for (uint64_t s = first; (double) s < end; ++s) {
        double from = (double) s > start ? (double) s : start;
        double to = (double) (s + 1) < end ? (double) (s + 1) : end;
        if (s >= renderedSamples && s < renderedSamples + ACCU_SIZE) {
            accu[s % ACCU_SIZE] += level * (float) (to - from);
        }
    }
}

/* Called by SigGen_task at the end of every iteration (#ifdef SIMULATOR in SignalGenerator.c) */
void simulator_process_audio(SigGen_taskData_t *data, SigGen_pulseData_t *readPulse) {
    /* An idle timer starts counting when it gets the next pulse (SigGen_task: interrupterTimebase_WriteCounter(0)) */
    if (!hasHeldPulse && pulseClock < tick * COUNTS_PER_MS) {
        pulseClock = tick * COUNTS_PER_MS;
    }
    /* The task itself takes the first pulse when it "starts the timer" (only while no pulse is loaded) */
    if (!hasHeldPulse && (readPulse->period != 0 || readPulse->onTime != 0)) {
        heldPulse = *readPulse;
        hasHeldPulse = 1;
    }
    readPulse->period = readPulse->onTime = readPulse->current = 0;
    uint64_t tickEnd = (tick + 1) * COUNTS_PER_MS;
    for (;;) {
        SigGen_pulseData_t next;
        if (hasHeldPulse) {
            next = heldPulse;
        } else if (RingBuffer_read(data->pulseBuffer, (void *) &next, 1) == 1) {
            data->bufferLengthInCounts -= next.period;
        } else {
            break;
        }
        if (pulseClock + (uint64_t) next.period >= tickEnd) {
            /* Not due yet: the timer fires it in a later tick */
            heldPulse = next;
            hasHeldPulse = 1;
            break;
        }
        hasHeldPulse = 0;
        addPulse(&next);
    }
}

/* The pulse timer of the UD3 (interrupterTimebase) is "running" while a pulse is loaded and waiting to fire */
uint8_t interrupterTimebase_ReadControlRegister(void) {
    return hasHeldPulse ? interrupterTimebase_CTRL_ENABLE : 0;
}

void interrupterTimebase_WriteControlRegister(uint8_t value) {
    if (!(value & interrupterTimebase_CTRL_ENABLE)) {
        /* Timer stopped (SigGen_killAudio): the loaded pulse never fires */
        hasHeldPulse = 0;
    }
}

/*
 * One RTOS tick (1 ms). On the UD3 the tasks wake together and run by priority: SigGen_task (idle+4), VMSW_task
 * (idle+3), then COMP_task (idle+2, every 10 ms) and tsk_midi (PRIO_MIDI = 2). MIDI that arrives during a tick is handled
 * by tsk_midi in that tick, so the voices it starts are picked up by VMS and the signal generator in the next one.
 */
static void runTick(void) {
    ud3synth_rtos_set_tick((TickType_t) tick);
    /* SigGen_task */
    ud3synth_siggen_tick();
    /* VMSW_task */
    if (param.synth == SYNTH_MIDI) {
        VMS_run();
    }
    /* COMP_task */
    if (tick % 10 == 0) {
        COMP_compress();
    }
    /* tsk_midi_TaskProc loop body */
    if (param.synth == SYNTH_MIDI) {
        uint8_t msg[MIDI_MSG_SIZE];
        while (xQueueReceive(qMIDI_rx, msg, 1)) {
            uint8_t cable = 0;
            uint8_t channel = msg[0] & 0xf;
            uint8_t cmd = msg[0] & 0xf0;
            uint8_t param1 = msg[1];
            uint8_t param2 = msg[2];
            if (cmd == 0) break;
            MidiProcessor_processCmd(cable, channel, cmd, param1, param2);
        }
    }
    /* tsk_sid_TaskProc loop body (the UD3 time l_time is the tick count here, in ms) */
    l_time = (uint32_t) tick;
    if (param.synth == SYNTH_SID) {
        if (l_time > sidNextFrame) {
            if (xQueueReceive(qSID, &sidFrame, 0)) {
                sidLastFrame = l_time;
                sidNextFrame = sidFrame.next_frame;
                SidProcessor_handleFrame(&sidFrame);
            }
        }
        if ((l_time - sidLastFrame) > 100) {
            sidNextFrame = l_time;
            sidLastFrame = l_time;
            SidProcessor_handleFrame(NULL);
        }
        SidProcessor_runADSR();
    }
    /* The timer ISR keeps firing pulses that are already queued, even when the task didn't run (output disabled) */
    simulator_process_audio(ud3synth_siggen_data(), &(SigGen_pulseData_t) {0});
    ++tick;
}

int ud3synth_init(uint32_t rate) {
    sampleRate = rate;
    countsPerSample = COUNTS_PER_SECOND / rate;
    dcR = expf(-2.0f * 3.14159265f * 20.0f / (float) rate);
    {
        /* One-pole y = a*x + b*y[n-1] is 3 dB down where b^2 - (4 - 2cos w) b + 1 = 0 (b = 1 - a) */
        double c = cos(2.0 * 3.14159265358979 * LOWPASS_CUTOFF_HZ / rate);
        double b = (2.0 - c) - sqrt((2.0 - c) * (2.0 - c) - 1.0);
        lpA = (float) (1.0 - b);
    }

    ud3synth_rtos_init();
    /* Same order as the simulator's main() (without the hardware, terminal and telemetry parts) */
    alarm_init();
    system_fault_Control = 0;
    init_config();
    EEPROM_1_Start();
    load_flash();
    initialize_interrupter();   /* SigGen_init(), Comp_init() */
    initialize_ZCD_to_PWM();
    configure_ZCD_to_PWM();     /* current limit DAC values for the pulses */
    /* tsk_midi_TaskProc start */
    qMIDI_rx = xQueueCreate(N_QUEUE_MIDI, MIDI_MSG_SIZE);
    /* tsk_sid_Start */
    qSID = xQueueCreate(N_QUEUE_SID, sizeof(SIDFrame_t));
    MidiProcessor_init();
    Mapper_init();
    VMSW_init();

    /* Coil settings for the preview: MIDI synth, full volume. The ontime is set by the caller. */
    param.synth = SYNTH_MIDI;
    callback_SynthFunction(0, 0, 0);
    param.vol = MAX_VOL;
    callback_VolFunction(0, 0, 0);
    return 1;
}

void ud3synth_set_ontime(uint32_t microseconds) {
    param.pw = microseconds;
    callback_PWFunction(0, 0, 0);
}

void ud3synth_set_volume(uint32_t volume) {
    param.vol = volume > MAX_VOL ? MAX_VOL : volume;
    callback_VolFunction(0, 0, 0);
}

void ud3synth_set_gain(float newGain) {
    gain = newGain;
}

/* Raw MIDI bytes exactly as in a MIN_ID_MIDI frame (process_midi in tsk_eth_common.c) */
void ud3synth_midi_bytes(uint8_t *bytes, uint32_t len) {
    process_midi(bytes, (uint16_t) len);
}

void ud3synth_midi(uint8_t status, uint8_t data1, uint8_t data2) {
    uint8_t msg[3] = {status, data1, data2};
    uint8_t type = status & 0xf0;
    process_midi(msg, (type == 0xC0 || type == 0xD0) ? 2 : 3);
}

/* One MIN_ID_VMS frame payload, exactly as Teslaterm sends it to a coil */
void ud3synth_vms(uint8_t *payload, uint32_t len) {
    ud3synth_vms_write(payload, (uint8_t) len);
}

/** Clears all maps and blocks, like a UD3 with empty VMS memory */
void ud3synth_vms_clear(void) {
    MidiProcessor_resetMidi();
    memset(NVM_mapMem, 0xff, MAPMEM_SIZE + BLOCKMEM_SIZE);
}

uint32_t ud3synth_render(float *out, uint32_t frames) {
    uint64_t endSample = renderedSamples + frames;
    /* Simulate until every pulse that can start before the end of this chunk is drawn */
    while ((double) tick * COUNTS_PER_MS / countsPerSample < (double) endSample + 1) {
        runTick();
    }
    for (uint32_t i = 0; i < frames; ++i) {
        uint64_t s = renderedSamples + i;
        float in = accu[s % ACCU_SIZE] * gain;
        accu[s % ACCU_SIZE] = 0;
        float o = in - dcLastIn + dcR * dcLastOut;
        dcLastIn = in;
        dcLastOut = o;
        lpState += lpA * (o - lpState);
        out[i] = lpState;
    }
    renderedSamples = endSample;
    return frames;
}

uint32_t ud3synth_active_blocks(uint16_t *out, uint32_t max) {
    return ud3synth_vms_active_blocks(out, max);
}

uint32_t ud3synth_any_voice_on(void) {
    return VMSW_isAnyVoiceOn();
}

/*
 * The values the VMS blocks set on the most recently started voice (a key held, else one still sounding), for the
 * editor's value overlay: ontime, volume, frequency, noise, circ1..4, HyperVoice count, volume, phase, burst length
 * (firmware factors, 1e6 = 1.0; burst length 1e6 = 1 pulse, 0 = no burst). Returns 0 if no voice sounds.
 *
 * When a voice started is noticed here, at every call (the worklet asks about every 20 ms): a voice that is on now and
 * was off at the last call gets the next number, the highest number is the newest.
 */
static uint32_t voice_started[SIGGEN_OUTPUTCOUNT][SIGGEN_VOICECOUNT];
static uint8_t voice_was_on[SIGGEN_OUTPUTCOUNT][SIGGEN_VOICECOUNT];
static uint32_t voice_start_counter;

uint32_t ud3synth_voice_values(int32_t *out) {
    static const KNOWN_VALUE values[] = {
        onTime, volume, frequency, noise, circ1, circ2, circ3, circ4, HyperVoice_Count, HyperVoice_Volume,
        HyperVoice_Phase, burstLength,
    };
    for (uint32_t output = 0; output < SIGGEN_OUTPUTCOUNT; ++output) {
        for (uint32_t voice = 0; voice < SIGGEN_VOICECOUNT; ++voice) {
            uint8_t on = VMSW_isVoiceOn(output, voice) ? 1 : 0;
            if (on && !voice_was_on[output][voice]) {
                voice_started[output][voice] = ++voice_start_counter;
            }
            voice_was_on[output][voice] = on;
        }
    }
    // Held voices first, then ones still sounding after their key was released; the newest of them
    for (uint32_t pass = 0; pass < 2; ++pass) {
        int32_t best_output = -1, best_voice = -1;
        uint32_t best_started = 0;
        for (uint32_t output = 0; output < SIGGEN_OUTPUTCOUNT; ++output) {
            for (uint32_t voice = 0; voice < SIGGEN_VOICECOUNT; ++voice) {
                int sounding = pass == 0 ? VMSW_isVoiceOn(output, voice) : VMSW_isVoiceActive(output, voice);
                if (sounding && (best_voice < 0 || voice_started[output][voice] >= best_started)) {
                    best_output = (int32_t) output;
                    best_voice = (int32_t) voice;
                    best_started = voice_started[output][voice];
                }
            }
        }
        if (best_voice >= 0) {
            for (uint32_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
                out[i] = VMSW_getCurrentFactor(values[i], (uint32_t) best_output, (uint32_t) best_voice);
            }
            return 1;
        }
    }
    return 0;
}

uint64_t ud3synth_time_ms(void) {
    return tick;
}

#include "alarmevent.h"

/* Number of alarms the firmware logged (alarmevent.c), e.g. "COM: Malformed block write" */
uint32_t ud3synth_alarm_count(void) {
    return alarm_get_num();
}

/* Copies the text of one alarm into out (0-terminated); returns its value */
int32_t ud3synth_alarm(uint32_t index, char *out, uint32_t max) {
    ALARMS alarm;
    out[0] = 0;
    if (max == 0 || !alarm_get(index, &alarm) || alarm.message == NULL) {
        return 0;
    }
    strncpy(out, alarm.message, max - 1);
    out[max - 1] = 0;
    return (int32_t) alarm.value;
}

/* ===== Commands Teslaterm sends to a coil ===== */

#include "TTerm.h"

/* Implemented in tasks/tsk_min.c (compiled in upload_unit.c): the MIN_ID_SYNTH handler */
void process_synth(uint8_t *min_payload, uint8_t len_payload);

/* The commands only print through handle->print; nobody reads the answer */
static uint32_t consolePrint(void *port, char *format, ...) {
    (void) port;
    (void) format;
    return 0;
}

static TERMINAL_HANDLE console;

/**
 * Runs one terminal command line the way the UD3's CLI would, with the firmware's own command functions. Only the
 * commands that change the sound are supported: set, tr, kill, oneshot. Returns 1 if the command was run.
 */
int32_t ud3synth_command(const char *line) {
    char buffer[128];
    char *args[8];
    uint8_t count = 0;
    strncpy(buffer, line, sizeof(buffer) - 1);
    buffer[sizeof(buffer) - 1] = 0;
    for (char *token = strtok(buffer, " \t\r\n"); token != NULL && count < 8; token = strtok(NULL, " \t\r\n")) {
        args[count++] = token;
    }
    if (count == 0) {
        return 0;
    }
    console.print = consolePrint;
    if (strcmp(args[0], "set") == 0) {
        CMD_set(&console, count - 1, args + 1);
    } else if (strcmp(args[0], "tr") == 0) {
        CMD_tr(&console, count - 1, args + 1);
    } else if (strcmp(args[0], "kill") == 0) {
        CMD_udkill(&console, count - 1, args + 1);
    } else if (strcmp(args[0], "oneshot") == 0) {
        CMD_oneshot(&console, count - 1, args + 1);
    } else {
        return 0;
    }
    return 1;
}

/* A MIN_ID_SYNTH frame: SYNTH_CMD_FLUSH / _SID / _MIDI / _OFF (Teslaterm's SynthType values) */
void ud3synth_synth(uint8_t command) {
    process_synth(&command, 1);
}

/* A MIN_ID_SID payload as Teslaterm sends it (used for the SID commands: channel volumes, noise volume, hypervoice) */
void ud3synth_sid_payload(uint8_t *payload, uint32_t len) {
    process_min_sid(payload, (uint16_t) len);
}

/*
 * One SID frame (the 25 SID register bytes) that plays `delayMs` from now. On a coil the frame carries the time in the
 * UD3's clock; here it gets the engine's own time, then it goes through the same code as on a coil.
 */
void ud3synth_sid_frame(uint8_t *registers, uint32_t delayMs) {
    uint8_t payload[1 + 29];
    uint32_t at = (uint32_t) tick + delayMs;
    payload[0] = 1;
    memcpy(payload + 1, registers, 25);
    payload[26] = (uint8_t) (at >> 24);
    payload[27] = (uint8_t) (at >> 16);
    payload[28] = (uint8_t) (at >> 8);
    payload[29] = (uint8_t) at;
    process_min_sid(payload, sizeof(payload));
}
