# UD3 preview engine

The firmware's own synth code (MIDI/SID -> VMS -> signal generator) compiled for the PC as WebAssembly. It turns the
pulses a coil would fire into audio. Teslaterm uses it for the preview of coils and tracks and in the VMS editor; no
coil is involved.

This folder is the source of the engine. Every UD3 release should carry the engine built from it (`ud3synth.wasm`
and `ud3synth.json`), so Teslaterm can preview a coil with exactly the firmware the coil runs.

## How it works

The firmware sources are compiled **unchanged**; the files in `src/` only drive them the way the RTOS and the hardware
would:

| Firmware part | How the wrapper uses it |
|---|---|
| `tsk_eth_common.c` `process_midi()` | MIDI bytes go in exactly like a `MIN_ID_MIDI` frame from Teslaterm |
| `tsk_midi.c` queue + loop body | Messages are taken from `qMIDI_rx` and passed to `MidiProcessor_processCmd()` |
| `MidiProcessor.c`, `NoteMapper.c`, `VMSWrapper.c`, `VMS.c` | `VMS_run()` every 1 ms tick like `VMSW_task` |
| `DutyCompressor.c` | `COMP_compress()` every 10 ticks like `COMP_task` |
| `SignalGenerator.c` | Compiled inside `siggen_unit.c`, where `vTaskDelay` returns from the task: each call runs one iteration of `SigGen_task` (one tick) |
| `tsk_min_vms.c` `min_vms()` | VMS maps are uploaded with the same frames a coil gets |
| `nvm.c` (simulator variant), `cli_common.c`, `interrupter.c`, `ZCDtoPWM.c` | Flash in RAM, default config (`init_config()`), parameter callbacks, current limit DAC values |

Per 1 ms tick the tasks run in the firmware's priority order: SigGen (idle+4), VMS (idle+3), compressor and MIDI
(idle+2). The queued pulses are then read in time order like the timer ISR does. Each pulse is drawn as a rectangle of
its ontime, scaled by its current (as in the simulator's `tsk_audio.c`), followed by a 20 Hz DC blocker and a one-pole
low pass at 5.52 kHz. Faults, telemetry, the bus and QCW are stubbed (`src/hw_stubs.c`).

A firmware change can break this build, e.g. a new source file that one of the files in `sources.sh` needs: add it
there. The workflow `.github/workflows/preview-engine.yml` builds and checks the engine at every push.

## Building

```sh
node preview/build.js          # preview/build/ud3synth.wasm and ud3synth.json
node preview/test/smoke.js     # loads it and plays a note
```

Only Node (18 or newer) and the submodules (`git submodule update --init`) are needed; the compiler (Zig 0.13.0) is
downloaded once into `preview/.zig/` and checked against its SHA-256. The options are at the top of `build.js`. The
same source gives the same `.wasm`, byte for byte, on every system.

`build-native.sh` builds the same sources with gcc into a test program (`test/test_render.c`) that renders notes to a
WAV file and prints pulse counts. Run it in an empty folder: the simulator's `nvm.c` saves `flash.data` there.

## Releases

When a release is published on GitHub, the workflow builds the engine from the release's tag and attaches both files.
The tag has to be `vMAJOR.MINOR.PATCH`, on a commit that contains this folder and the workflow.

By hand (Actions switched off, or releases that can't be changed after publishing): check out the tag, run
`node preview/build.js --release` and add the two files from `preview/build/` to the release before publishing it.

`ud3synth.json`:

```json
{
  "abi": 1,
  "version": "3.1.0",
  "build": "release",
  "commit": "abc1234",
  "ahead": "0",
  "dirty": "0",
  "description": "3.1.0 (release, abc1234)",
  "features": {"protocol": "3.0", "vms_burst": "1"},
  "file": "ud3synth.wasm",
  "size": 122204,
  "sha256": "..."
}
```

`version` to `description` are what the firmware reports about itself (`fw_version`, `fw_build`, ... from
`tools/version/gen_version`), `features` the fixed entries of the list in `common/ud3core/version.h`. Teslaterm uses
the engine only if `abi` is one it knows, `build` is `release`, version and commit are the coil's, and size and SHA-256
fit the file.

## Interface (ABI 1)

`ud3synth_abi_version()` returns `UD3SYNTH_ABI_VERSION` (`src/ud3synth.h`). Raise that number when an export is removed
or changes its meaning, when the memory layout below changes, or when the page depends on a new export; then add the
new number to Teslaterm (`js/common/PreviewEngines.ts` and `assets/ud3synth/ud3synth-worklet.js`). Teslaterm does not
load an engine with a number it doesn't know and uses its built-in one instead. A change of the sound alone is no
change of the interface.

The module is a WASI reactor: it exports `memory` and `_initialize` (call it first) and imports only
`wasi_snapshot_preview1`. Clock, random numbers and `fd_write` (console) are needed; everything else may return 8
(EBADF). Pointers are offsets into `memory`.

| Export | Meaning |
|---|---|
| `ud3synth_abi_version() -> u32` | Number of this interface |
| `ud3synth_init(sampleRate) -> i32` | Starts the firmware: MIDI synth, full volume, default settings |
| `ud3synth_scratch() -> ptr` | 4096 bytes for passing data in and out |
| `ud3synth_output() -> ptr` | 8192 floats `ud3synth_render` can write to |
| `ud3synth_render(out, frames) -> u32` | Renders mono float samples; the engine advances in 1 ms steps |
| `ud3synth_set_ontime(us)` | Parameter `pw` |
| `ud3synth_set_volume(volume)` | Parameter `vol`, 0..32767 |
| `ud3synth_set_gain(f32)` | Factor of the audio output |
| `ud3synth_midi(status, data1, data2)` | One MIDI channel message, handled in the next tick |
| `ud3synth_midi_bytes(ptr, length)` | Raw MIDI bytes as in a `MIN_ID_MIDI` frame |
| `ud3synth_vms(ptr, length)` | One `MIN_ID_VMS` frame payload (a VMS map is a series of them) |
| `ud3synth_vms_clear()` | Clears all maps and blocks |
| `ud3synth_command(ptr) -> i32` | One terminal command, 0-terminated, up to 127 characters: `set`, `tr`, `kill`, `oneshot`; 0 = not one of them |
| `ud3synth_synth(command)` | `MIN_ID_SYNTH`: 1 flush, 2 SID, 3 MIDI, 4 off |
| `ud3synth_sid_payload(ptr, length)` | A `MIN_ID_SID` payload (SID commands) |
| `ud3synth_sid_frame(ptr, delayMs)` | 25 SID register bytes that play `delayMs` from now |
| `ud3synth_active_blocks(ptr, max) -> u32` | IDs (u16) of the running VMS blocks; 0xffff = a built-in default block |
| `ud3synth_any_voice_on() -> u32` | Is a key held? |
| `ud3synth_voice_values(ptr) -> u32` | 12 x i32 of the newest sounding voice: ontime, volume, frequency, noise, circ1..4, HyperVoice count, volume, phase, burst length (1e6 = 1.0); 0 = no voice sounds |
| `ud3synth_take_stuck(ptr, max) -> u32` | Voices the firmware's safety net cut since the last call, 4 x i32 each: block ID (-1 = none, 0xffff = default block), volume and ontime factor (1e6 = 100 %), note (-1 = unknown) |
| `ud3synth_take_ontime_us() -> u32` | Ontime of all pulses since the last call, in us |
| `ud3synth_time_ms() -> u64` | Ticks since the start |
| `ud3synth_alarm_count() -> u32` | Alarms the firmware logged |
| `ud3synth_alarm(index, ptr, max) -> i32` | Copies the text of one alarm (0-terminated), returns its value |
