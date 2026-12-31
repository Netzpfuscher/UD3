/*
 * Native test of the synth wrapper: plays notes through the UD3 firmware code and writes a WAV file.
 * Usage: test_render <out.wav> [vms-packet-file]
 * The optional packet file holds VMS packets as Teslaterm sends them: 2 bytes length (LE) + payload, repeated.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "ud3synth.h"

#define RATE 48000

uint32_t ud3synth_debug_pulses(void);

static float buffer[RATE * 8];
static uint32_t written;

static void render(double seconds) {
    uint32_t frames = (uint32_t) (seconds * RATE);
    uint32_t before = ud3synth_debug_pulses();
    ud3synth_render(buffer + written, frames);
    written += frames;
    printf("  %.2f s: %u pulses (%.1f per second)\n", seconds, ud3synth_debug_pulses() - before,
           (ud3synth_debug_pulses() - before) / seconds);
}

static void blocks(const char *when) {
    uint16_t ids[16];
    uint32_t n = ud3synth_active_blocks(ids, 16);
    printf("  running blocks %s:", when);
    for (uint32_t i = 0; i < n; ++i) {
        printf(" %d", ids[i] == 0xffff ? -1 : ids[i]);
    }
    printf("%s\n", n == 0 ? " none" : "");
}

static void writeWav(const char *path) {
    FILE *f = fopen(path, "wb");
    uint32_t dataBytes = written * 2;
    uint32_t riff = 36 + dataBytes, fmtLen = 16, rate = RATE, byteRate = RATE * 2;
    uint16_t pcm = 1, channels = 1, align = 2, bits = 16;
    fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f); fwrite(&fmtLen, 4, 1, f);
    fwrite(&pcm, 2, 1, f); fwrite(&channels, 2, 1, f); fwrite(&rate, 4, 1, f); fwrite(&byteRate, 4, 1, f);
    fwrite(&align, 2, 1, f); fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&dataBytes, 4, 1, f);
    float peak = 0;
    for (uint32_t i = 0; i < written; ++i) {
        peak = fmaxf(peak, fabsf(buffer[i]));
    }
    for (uint32_t i = 0; i < written; ++i) {
        int16_t v = (int16_t) (buffer[i] / (peak > 0 ? peak : 1) * 30000);
        fwrite(&v, 2, 1, f);
    }
    fclose(f);
    printf("wrote %s (%u samples, peak %.3f)\n", path, written, peak);
}

int main(int argc, char **argv) {
    ud3synth_init(RATE);
    ud3synth_set_ontime(100);
    if (argc > 2) {
        FILE *f = fopen(argv[2], "rb");
        uint8_t len[2];
        int packets = 0;
        ud3synth_vms_clear();
        while (fread(len, 1, 2, f) == 2) {
            uint32_t n = len[0] | (len[1] << 8);
            uint8_t *payload = ud3synth_scratch();
            fread(payload, 1, n, f);
            ud3synth_vms(payload, n);
            ++packets;
        }
        fclose(f);
        printf("loaded %d VMS packets\n", packets);
    }
    for (uint32_t i = 0; i < ud3synth_alarm_count(); ++i) {
        char text[80];
        int32_t value = ud3synth_alarm(i, text, sizeof(text));
        printf("  alarm: %s (%d)\n", text, value);
    }
    printf("silence:\n");
    render(0.2);
    printf("A4 (440 Hz) held:\n");
    ud3synth_midi(0x90, 69, 100);
    extern int ud3synth_debug_trace;
    ud3synth_debug_trace = 0;
    render(0.05);
    blocks("after 50 ms");
    render(0.45);
    ud3synth_debug_trace = getenv("TRACE") ? atoi(getenv("TRACE")) : 0;
    render(0.5);
    printf("A4 released:\n");
    ud3synth_midi(0x80, 69, 0);
    render(0.02);
    blocks("20 ms after release");
    render(0.48);
    blocks("at the end");
    printf("chord C4 E4 G4 (262/330/392 Hz):\n");
    ud3synth_midi(0x90, 60, 100);
    ud3synth_midi(0x90, 64, 100);
    ud3synth_midi(0x90, 67, 100);
    render(1.0);
    ud3synth_midi(0xB0, 123, 0);
    render(0.3);

    /* Terminal commands as Teslaterm sends them, run by the firmware's own CLI functions */
    printf("kill set, then A4:\n");
    ud3synth_command("kill set");
    ud3synth_midi(0x90, 69, 100);
    render(0.3);
    printf("kill reset, A4 again:\n");
    ud3synth_midi(0x80, 69, 0);
    ud3synth_command("kill reset");
    ud3synth_midi(0x90, 69, 100);
    render(0.3);
    ud3synth_midi(0x80, 69, 0);
    render(0.2);
    printf("TR: set pwd 10000 (100 Hz), set pw 50, tr start:\n");
    ud3synth_command("set pwd 10000");
    ud3synth_command("set pw 50");
    ud3synth_command("tr start");
    render(0.5);
    printf("TR: set pwd 4000 (250 Hz):\n");
    ud3synth_command("set pwd 4000");
    render(0.5);
    printf("tr stop:\n");
    ud3synth_command("tr stop");
    render(0.3);
    printf("synth MIDI (MIN_ID_SYNTH 3), A4:\n");
    ud3synth_synth(3);
    ud3synth_midi(0x90, 69, 100);
    render(0.5);
    ud3synth_midi(0x80, 69, 0);
    render(0.2);
    printf("unknown command handled: %d\n", ud3synth_command("bus on"));
    writeWav(argv[1]);
    return 0;
}
