# Firmware files compiled unchanged into the synth, plus the wrapper units (shared by build.js and build-native.sh).
# build.js parses this file: keep one quoted path per line, and the closing ")" of an array on a line of its own.
# Expects $HERE (this directory) and $UD3 (UD3 repository) to be set.
C="$UD3/common"
SOURCES=(
    "$HERE/src/synth.c"
    "$HERE/src/rtos_shim.c"
    "$HERE/src/siggen_unit.c"      # SignalGenerator.c with a callable task loop
    "$HERE/src/vms_unit.c"         # VMS.c plus read access to the running blocks
    "$HERE/src/upload_unit.c"      # tasks/tsk_min.c for its VMS upload handler
    "$HERE/src/hw_stubs.c"
    "$C/ud3core/cli_common.c"
    "$C/ud3core/interrupter.c"
    "$C/ud3core/helper/nvm.c"
    "$C/ud3core/ZCDtoPWM.c"         # current limit DAC values (params.min_tr_cl_dac_val, ...)
    "$C/ud3core/tasks/tsk_fault.c"  # fault state the signal generator checks
    "$C/ud3core/tasks/tsk_duty.c"   # grid limiter scale used by SigGen_limit
    "$C/ud3core/alarmevent.c"
    "$C/ud3core/qcw.c"
    "$C/ud3core/cli_basic.c"
    "$C/tterm/TTerm.c"
    "$C/tterm/TTerm_AC.c"
    "$C/tterm/TTerm_cmd.c"
    "$C/ud3core/helper/printf.c"
    "$C/ud3core/helper/buffer.c"
    "$C/ud3core/helper/teslaterm.c"
    "$C/ud3core/clock.c"
    "$C/min/min.c"
    "$C/ud3core/tasks/tsk_eth_common.c"  # process_midi: MIDI bytes as they arrive in MIN_ID_MIDI frames
    "$C/ud3core/tasks/tsk_midi.c"        # queue_midi_message / qMIDI_rx
    "$C/ud3core/tasks/tsk_min_vms.c"     # min_vms: the VMS upload handler (moved out of tsk_min.c)
    "$HERE/src/sim_hw_unit.c"      # simulator/sim_hw.c with the timer register from synth.c
    "$C/vms/VMSWrapper.c"
    "$C/vms/NoteMapper.c"
    "$C/vms/MidiProcessor.c"
    "$C/vms/MidiFilter.c"
    "$C/vms/DutyCompressor.c"
    "$C/vms/VMSDefaults.c"
    "$C/vms/SidFilter.c"
    "$C/vms/SidProcessor.c"
    "$C/Modules/DLL/DLL.c"
    "$C/Modules/RingBuffer/RingBuffer.c"
    "$C/Modules/utilH/util.c"
)
INCLUDES=(
    -I"$HERE/src"
    -I"$UD3/simulator"
    -I"$C/rtos/include"
    -I"$UD3/simulator/portable"
    -I"$C/ud3core"
    -I"$C/ud3core/helper"
    -I"$C/tterm"
    -I"$C/min"
    -I"$C/vms"
    -I"$C/Modules"
)
DEFINES=(-DprojCOVERAGE_TEST=0)
