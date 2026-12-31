#!/usr/bin/env node
/*
 * Quick check of a built engine before it is published: does it load, does its manifest describe it, does a note sound
 * and stop?
 *
 *   node preview/test/smoke.js [ud3synth.wasm]     default: preview/build/ud3synth.wasm, with ud3synth.json next to it
 */
const assert = require('assert');
const crypto = require('crypto');
const fs = require('fs');
const path = require('path');

const file = path.resolve(process.argv[2] || path.join(__dirname, '..', 'build', 'ud3synth.wasm'));
const RATE = 48000;

(async () => {
    const wasm = fs.readFileSync(file);
    const manifest = JSON.parse(fs.readFileSync(file.replace(/\.wasm$/i, '') + '.json', 'utf8'));
    assert.strictEqual(crypto.createHash('sha256').update(wasm).digest('hex'), manifest.sha256, 'SHA-256');
    assert.strictEqual(wasm.length, manifest.size, 'size');
    for (const key of ['version', 'build', 'commit']) {
        assert.ok(manifest[key], `the manifest has no ${key}`);
    }

    // The system calls of the C library: a clock, random numbers, console output; no files (EBADF = 8)
    let memory;
    const view = () => new DataView(memory.buffer);
    const none = (a, b) => (view().setUint32(a, 0, true), view().setUint32(b, 0, true), 0);
    const wasi = {
        args_get: () => 0, args_sizes_get: none, environ_get: () => 0, environ_sizes_get: none,
        clock_time_get: (id, precision, out) => (view().setBigUint64(out, 0n, true), 0),
        fd_write: (fd, iovs, count, out) => {
            let written = 0;
            for (let i = 0; i < count; ++i) {
                written += view().getUint32(iovs + 8 * i + 4, true);
            }
            view().setUint32(out, written, true);
            return 0;
        },
        proc_exit: (code) => { throw new Error('exit ' + code); },
        random_get: (at, length) => (new Uint8Array(memory.buffer, at, length).fill(7), 0),
    };
    const {instance} = await WebAssembly.instantiate(wasm, {
        wasi_snapshot_preview1: new Proxy(wasi, {get: (target, name) => target[name] || (() => 8)}),
    });
    const engine = instance.exports;
    memory = engine.memory;
    engine._initialize?.();
    assert.strictEqual(engine.ud3synth_abi_version(), manifest.abi, 'ABI version');
    engine.ud3synth_init(RATE);
    engine.ud3synth_set_ontime(100);

    /** Renders some time; the RMS of the output */
    const render = (ms) => {
        const frames = RATE / 1000;
        let sum = 0;
        for (let i = 0; i < ms; ++i) {
            engine.ud3synth_render(engine.ud3synth_output(), frames);
            for (const sample of new Float32Array(memory.buffer, engine.ud3synth_output(), frames)) {
                sum += sample * sample;
            }
        }
        return Math.sqrt(sum / (ms * frames));
    };
    const midi = (...bytes) => {
        new Uint8Array(memory.buffer, engine.ud3synth_scratch(), bytes.length).set(bytes);
        engine.ud3synth_midi_bytes(engine.ud3synth_scratch(), bytes.length);
    };
    const before = render(200);
    midi(0x90, 69, 100);
    const sounding = render(500);
    midi(0x80, 69, 0);
    render(2000);
    const after = render(200);
    console.log(`RMS before the note ${before.toExponential(2)}, sounding ${sounding.toExponential(2)}, ` +
        `after it ${after.toExponential(2)}; ${memory.buffer.byteLength / 1024} KiB of memory`);
    assert.ok(Number.isFinite(sounding) && sounding > 1e-4, 'the note is silent');
    assert.ok(before < sounding / 1000, 'it sounds without a note');
    assert.ok(after < sounding / 1000, 'the note does not end');
    console.log(`OK: ${manifest.description}, ABI ${manifest.abi}`);
})().catch((e) => {
    console.error(`The preview engine ${file} is broken: ${e.message}`);
    process.exitCode = 1;
});
