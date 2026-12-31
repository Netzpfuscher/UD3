#!/usr/bin/env node
/*
 * Builds the PC preview engine: the firmware's synth code (this repository, compiled unchanged) plus the wrapper in
 * src/, as WebAssembly. Works on Windows, Linux and macOS; needs only Node 18 or newer.
 *
 *   node preview/build.js                 -> preview/build/ud3synth.wasm and preview/build/ud3synth.json (manifest)
 *     --release      the version is a release if HEAD is a clean checkout of a v* tag (gen_version's rule)
 *     --if-needed    only if the .wasm is missing or older than a source; never fails, just explains why it couldn't
 *     --no-manifest  only the .wasm; nothing is written to the source folders then (no version headers)
 *     --out <file>   the .wasm somewhere else (the manifest goes next to it)
 *     --work <dir>   folder for object files (default: preview/build/obj)
 *     --zig-dir <dir>  where the downloaded Zig is kept (default: preview/.zig)
 *
 * Compiler: Zig ("zig cc", a self-contained C compiler with a WebAssembly C library). Uses $ZIG or a zig on the PATH;
 * otherwise downloads Zig 0.13.0 once (checked against the SHA-256 written down below).
 * The file list is the one in sources.sh (shared with build-native.sh).
 *
 * The same source gives the same .wasm, byte for byte: it contains no version and no build time. Those are in the
 * manifest, from tools/version/gen_version (as in the firmware) and the feature list in common/ud3core/version.h.
 */
const childProcess = require('child_process');
const crypto = require('crypto');
const fs = require('fs');
const os = require('os');
const path = require('path');

const HERE = __dirname;
const UD3 = path.join(HERE, '..');
const ZIG_VERSION = '0.13.0';
// From https://ziglang.org/download/index.json (version 0.13.0)
const ZIG_DOWNLOADS = {
    'aarch64-linux': ['tar.xz', '041ac42323837eb5624068acd8b00cd5777dac4cf91179e8dad7a7e90dd0c556'],
    'aarch64-macos': ['tar.xz', '46fae219656545dfaf4dce12fb4e8685cec5b51d721beee9389ab4194d43394c'],
    'aarch64-windows': ['zip', '95ff88427af7ba2b4f312f45d2377ce7a033e5e3c620c8caaa396a9aba20efda'],
    'x86_64-linux': ['tar.xz', 'd45312e61ebcc48032b77bc4cf7fd6915c11fa16e4aad116b66c9468211230ea'],
    'x86_64-macos': ['tar.xz', '8b06ed1091b2269b700b3b07f8e3be3b833000841bae5aa6a09b1a8b4773effd'],
    'x86_64-windows': ['zip', 'd859994725ef9402381e557c60bb57497215682e355204d754ee3df75ee3c158'],
};
// The interface to the page: see README.md ("Interface") and UD3SYNTH_ABI_VERSION in src/ud3synth.h before changing it
const EXPORTS = [
    'ud3synth_abi_version', 'ud3synth_init', 'ud3synth_set_ontime', 'ud3synth_set_volume', 'ud3synth_set_gain',
    'ud3synth_midi', 'ud3synth_midi_bytes', 'ud3synth_vms', 'ud3synth_vms_clear', 'ud3synth_render',
    'ud3synth_active_blocks', 'ud3synth_any_voice_on', 'ud3synth_time_ms', 'ud3synth_alarm_count', 'ud3synth_alarm',
    'ud3synth_scratch', 'ud3synth_output', 'ud3synth_command', 'ud3synth_synth', 'ud3synth_sid_payload',
    'ud3synth_sid_frame', 'ud3synth_voice_values', 'ud3synth_take_ontime_us', 'ud3synth_take_stuck',
];

const args = process.argv.slice(2);
const option = (name, fallback) => args.includes(name) ? path.resolve(args[args.indexOf(name) + 1]) : fallback;
const ifNeeded = args.includes('--if-needed');
const withManifest = !args.includes('--no-manifest');
const release = args.includes('--release');
const OUT = option('--out', path.join(HERE, 'build', 'ud3synth.wasm'));
const MANIFEST = OUT.replace(/\.wasm$/i, '') + '.json';
const WORK = option('--work', path.join(HERE, 'build', 'obj'));
const ZIG_DIR = option('--zig-dir', path.join(HERE, '.zig'));

/** Reads SOURCES, INCLUDES and DEFINES from sources.sh (bash arrays of quoted paths with $HERE, $UD3, $C) */
function readSourceList() {
    const text = fs.readFileSync(path.join(HERE, 'sources.sh'), 'utf8').replace(/\r/g, '');
    const vars = {C: path.join(UD3, 'common'), HERE, UD3};
    const expand = (s) => s.replace(/\$\{?(\w+)\}?/g, (_, name) => vars[name] ?? '');
    const array = (name) => {
        // One line: NAME=(a b c); several lines: NAME=( ... ) with the closing ")" on a line of its own (comments in
        // between may contain parentheses)
        const match = text.match(new RegExp(`^${name}=\\(([^\\n]+)\\)\\s*$`, 'm')) ||
            text.match(new RegExp(`^${name}=\\(\\s*\\n([\\s\\S]*?)^\\)\\s*$`, 'm'));
        if (!match) {
            throw new Error(`${name} not found in sources.sh`);
        }
        const body = match[1].split('\n').map((line) => line.replace(/\s#.*$/, '')).join(' ');
        return [...body.matchAll(/(-I)?"([^"]*)"|(\S+)/g)].map((m) => m[3] ?? (m[1] || '') + expand(m[2]));
    };
    return {defines: array('DEFINES'), includes: array('INCLUDES'), sources: array('SOURCES')};
}

function newestSourceTime(list) {
    const files = [
        ...list.sources,
        path.join(HERE, 'sources.sh'),
        __filename,
        ...fs.readdirSync(path.join(HERE, 'src')).map((f) => path.join(HERE, 'src', f)),
    ];
    return Math.max(...files.map((f) => fs.statSync(f).mtimeMs));
}

function zigPlatform() {
    const arch = {arm64: 'aarch64', x64: 'x86_64'}[process.arch];
    const system = {darwin: 'macos', linux: 'linux', win32: 'windows'}[process.platform];
    if (!ZIG_DOWNLOADS[`${arch}-${system}`]) {
        throw new Error(`no Zig download for ${process.platform}/${process.arch}; install Zig and set $ZIG`);
    }
    return `${arch}-${system}`;
}

function runsOk(command, commandArgs) {
    const result = childProcess.spawnSync(command, commandArgs, {encoding: 'utf8'});
    return result.status === 0 ? result.stdout.trim() : undefined;
}

const sha256 = (data) => crypto.createHash('sha256').update(data).digest('hex');

/** A zig executable: $ZIG, zig on the PATH, or the downloaded one */
async function findZig() {
    if (process.env.ZIG) {
        return process.env.ZIG;
    }
    if (runsOk('zig', ['version'])) {
        return 'zig';
    }
    const platform = zigPlatform();
    // The archives unpack to zig-<os>-<arch>-<version>, e.g. zig-windows-x86_64-0.13.0
    const [arch, system] = platform.split('-');
    const name = `zig-${system}-${arch}-${ZIG_VERSION}`;
    const exe = path.join(ZIG_DIR, name, process.platform === 'win32' ? 'zig.exe' : 'zig');
    if (fs.existsSync(exe)) {
        return exe;
    }
    const [suffix, expected] = ZIG_DOWNLOADS[platform];
    const url = `https://ziglang.org/download/${ZIG_VERSION}/${name}.${suffix}`;
    console.log(`Downloading ${url} (C compiler for the preview engine, once) ...`);
    const response = await fetch(url);
    if (!response.ok) {
        throw new Error(`downloading ${url}: HTTP ${response.status}`);
    }
    const data = Buffer.from(await response.arrayBuffer());
    const actual = sha256(data);
    if (actual !== expected) {
        throw new Error(`checksum mismatch for ${url}: got ${actual}, expected ${expected}`);
    }
    fs.mkdirSync(ZIG_DIR, {recursive: true});
    const archive = path.join(ZIG_DIR, `${name}.${suffix}`);
    fs.writeFileSync(archive, data);
    // tar is part of Windows 10+ (bsdtar, also reads .zip; called by its full path because Git Bash's GNU tar comes
    // first on the PATH there and can't read zips), Linux and macOS
    const tar = process.platform === 'win32' ?
        path.join(process.env.SystemRoot || 'C:\\Windows', 'System32', 'tar.exe') : 'tar';
    const extracted = childProcess.spawnSync(tar, ['-xf', path.basename(archive)], {cwd: ZIG_DIR, stdio: 'inherit'});
    fs.rmSync(archive);
    if (extracted.status !== 0 || !fs.existsSync(exe)) {
        throw new Error('unpacking Zig failed');
    }
    return exe;
}

function compile(zig, compileArgs) {
    return new Promise((resolve, reject) => {
        const child = childProcess.spawn(zig, ['cc', ...compileArgs], {stdio: ['ignore', 'inherit', 'pipe']});
        let errors = '';
        child.stderr.on('data', (d) => errors += d);
        child.on('error', reject);
        child.on('close', (code) => code === 0 ? resolve() : reject(new Error(errors || `zig cc exited with ${code}`)));
    });
}

async function build(list) {
    const zig = await findZig();
    console.log(`Building the preview engine with ${zig} ...`);
    fs.mkdirSync(WORK, {recursive: true});
    fs.mkdirSync(path.dirname(OUT), {recursive: true});
    const flags = ['-target', 'wasm32-wasi', '-std=gnu11', '-O2', '-w', ...list.defines, ...list.includes];
    const objects = list.sources.map((src) =>
        path.join(WORK, path.relative(UD3, src).replace(/[\\/:. ]/g, '_') + '.o'));
    // A few compilers at a time
    let next = 0;
    const worker = async () => {
        while (next < list.sources.length) {
            const i = next++;
            await compile(zig, [...flags, '-c', list.sources[i], '-o', objects[i]]);
        }
    };
    await Promise.all(Array.from({length: Math.max(1, Math.min(8, os.cpus().length))}, worker));
    const linked = path.join(WORK, 'ud3synth.wasm');
    await compile(zig, [
        '-target', 'wasm32-wasi', ...objects, '-mexec-model=reactor', '-Wl,--no-entry', '-Wl,--strip-debug',
        ...EXPORTS.map((e) => `-Wl,--export=${e}`), '-lm', '-o', linked,
    ]);
    if (withManifest) {
        const manifest = await makeManifest(fs.readFileSync(linked));
        fs.writeFileSync(MANIFEST, JSON.stringify(manifest, undefined, 2) + '\n');
        console.log(`Built ${MANIFEST} (ABI ${manifest.abi}, ${manifest.description})`);
    }
    fs.copyFileSync(linked, OUT);
    console.log(`Built ${OUT} (${fs.statSync(OUT).size} bytes)`);
}

/** Runs the firmware's version script and returns what it wrote: {UD3_FW_VERSION: '3.1.0', ...} */
function firmwareVersion() {
    const folder = path.join(UD3, 'tools', 'version');
    const result = process.platform === 'win32' ?
        childProcess.spawnSync('powershell', ['-NoProfile', '-ExecutionPolicy', 'Bypass', '-File',
            path.join(folder, 'gen_version.ps1'), ...(release ? ['-Release'] : [])], {stdio: 'inherit'}) :
        childProcess.spawnSync('sh', [path.join(folder, 'gen_version.sh'), ...(release ? ['--release'] : [])],
            {stdio: 'inherit'});
    const header = path.join(UD3, 'common', 'ud3core', 'version_gen.h');
    if (result.status !== 0 || !fs.existsSync(header)) {
        throw new Error('tools/version/gen_version wrote no version_gen.h');
    }
    return Object.fromEntries([...fs.readFileSync(header, 'utf8').matchAll(/^#define (UD3_FW_\w+) "(.*)"\r?$/gm)]
        .map((m) => [m[1], m[2]]));
}

/**
 * The features the firmware reports (version[] in common/ud3core/version.h) with a fixed value, e.g. vms_burst=1. The
 * version, build time and hardware entries are made of macros and not among them
 */
function firmwareFeatures() {
    const text = fs.readFileSync(path.join(UD3, 'common', 'ud3core', 'version.h'), 'utf8');
    const list = /static const char \*version\[\] = \{([\s\S]*?)\n\};/.exec(text)?.[1] ?? '';
    const features = Object.fromEntries([...list.matchAll(/^\s*"(\w+)=([^"]*)"\s*(?:,|\/|$)/gm)].map((m) => [m[1], m[2]]));
    if (!features.protocol) {
        throw new Error('the feature list was not found in common/ud3core/version.h');
    }
    return features;
}

async function makeManifest(wasm) {
    // Everything the module imports is only called later: only the number is asked for here
    const nothing = new Proxy({}, {get: () => () => 8});
    const {instance} = await WebAssembly.instantiate(wasm, {wasi_snapshot_preview1: nothing});
    const version = firmwareVersion();
    return {
        abi: instance.exports.ud3synth_abi_version(),
        version: version.UD3_FW_VERSION,
        build: version.UD3_FW_BUILD,
        commit: version.UD3_FW_COMMIT,
        ahead: version.UD3_FW_AHEAD,
        dirty: version.UD3_FW_DIRTY,
        description: version.UD3_FW_DESCRIPTION,
        features: firmwareFeatures(),
        file: path.basename(OUT),
        size: wasm.length,
        sha256: sha256(wasm),
    };
}

(async () => {
    const list = readSourceList();
    if (ifNeeded && fs.existsSync(OUT) && fs.statSync(OUT).mtimeMs >= newestSourceTime(list)) {
        return;
    }
    await build(list);
})().catch((e) => {
    console.error(`Building the PC preview engine failed: ${e.message}`);
    if (fs.existsSync(OUT)) {
        console.error('The previous build is kept.');
    }
    process.exitCode = ifNeeded ? 0 : 1;
});
