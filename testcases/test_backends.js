//----------------------------------------------------------------------
// Do the interpreter, AOT and wasm agree? Differential testing on
// generated programs.
//
//   node testcases/test_backends.js [--seed N] [--examples N] [--seeds A-B]
//
// testcases/backends.scm, run by the native interpreter, generates the
// programs and shrinks a failing one; this side runs each program three
// ways and compares what they print, and any error, exactly:
//
//   interpreter  src/vx-scheme prog.scm
//   AOT          vx-scheme --emit-cpp, compiled and linked as `vx-scheme -c`
//                does it, then run
//   wasm         web/vxs.js in this process, a fresh VM for each program
//
// The AOT leg compiles vx_vm.cpp once, with -c's flags, and the emitted
// file against a precompiled header: about half a second a program,
// against several seconds for `vx-scheme -c` itself. The command line is
// the only part of -c this does not exercise.
//
// The three share the VM's source, so what this finds is where they part:
// AOT rebuilding constants from C++ text, wasm being a 32-bit platform with
// its own libc and libm, and the hosts around the VM (how output reaches a
// sink, how an error is reported).
//----------------------------------------------------------------------

const fs = require('fs');
const os = require('os');
const path = require('path');
const readline = require('readline');
const { spawn, spawnSync } = require('child_process');

const root = path.join(__dirname, '..');
const src = path.join(root, 'src');
const vx = path.join(src, 'vx-scheme');

function parseArgs(argv) {
  const o = { seeds: [1], examples: 100 };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i], v = argv[i + 1];
    if (a === '--seed') { o.seeds = [Number(v)]; i++; }
    else if (a === '--seeds') {
      const [lo, hi] = v.split('-').map(Number);
      o.seeds = []; for (let s = lo; s <= hi; s++) o.seeds.push(s);
      i++;
    }
    else if (a === '--examples') { o.examples = Number(v); i++; }
    else { console.error(`unknown argument ${a}`); process.exit(2); }
  }
  return o;
}

const CXXFLAGS = ['-std=c++20', '-O3', '-fno-strict-aliasing', '-fexceptions', '-fno-rtti'];
const TIMEOUT_MS = 10000;

function must(r, what) {
  if (r.error || r.status !== 0) {
    console.error(`❌ ${what} failed`);
    if (r.stderr) console.error(String(r.stderr));
    if (r.error) console.error(r.error);
    process.exit(1);
  }
}

// The runtime the AOT leg links against: vx_vm.cpp as -c compiles it, and
// a precompiled header holding what the emitted file includes.
function buildAotRuntime(work) {
  const obj = path.join(work, 'vx_vm.o');
  must(spawnSync('c++', [...CXXFLAGS, '-c', path.join(src, 'vx_vm.cpp'), '-o', obj],
                 { encoding: 'utf8' }), 'compiling vx_vm.cpp');
  const header = path.join(work, 'aot.h');
  fs.writeFileSync(header, ['vx_value.h', 'vx_heap.h', 'vx_vm.h']
    .map((h) => `#include "${h}"\n`).join('') +
    '#include <iostream>\n#include <iomanip>\n#include <vector>\n#include <iterator>\n');
  const pch = header + '.pch';
  must(spawnSync('c++', [...CXXFLAGS, '-I', src, '-x', 'c++-header', header, '-o', pch],
                 { encoding: 'utf8' }), 'precompiling the AOT header');
  return { obj, pch };
}

// What a run comes to: its output, and its error if it had one. A trailing
// newline is dropped, since a wasm sink receives lines without them.
function outcome(out, error) {
  return { out: out.replace(/\n$/, ''), error: error ? error.trim() : null };
}

function runProcess(cmd, args) {
  const r = spawnSync(cmd, args, { encoding: 'utf8', timeout: TIMEOUT_MS });
  if (r.error && r.error.code === 'ETIMEDOUT') return { timeout: true };
  if (r.signal) return outcome(r.stdout || '', `killed by ${r.signal}`);
  return outcome(r.stdout, r.status !== 0 ? (r.stderr || `exit ${r.status}`) : null);
}

function runInterpreter(prog) {
  return runProcess(vx, [prog]);
}

function runAot(prog, rt, work) {
  const cpp = path.join(work, 'prog.cpp'), o = path.join(work, 'prog.o'), bin = path.join(work, 'prog');
  for (const f of [cpp, o, bin]) fs.rmSync(f, { force: true });
  let r = spawnSync(vx, ['--emit-cpp', prog, '-o', cpp], { encoding: 'utf8' });
  if (r.status !== 0) return outcome('', `--emit-cpp failed: ${r.stderr}${r.stdout}`);
  r = spawnSync('c++', [...CXXFLAGS, '-w', '-I', src, '-include-pch', rt.pch, '-c', cpp, '-o', o],
                { encoding: 'utf8' });
  if (r.status !== 0) return outcome('', `the emitted C++ did not compile: ${r.stderr.slice(0, 2000)}`);
  r = spawnSync('c++', [o, rt.obj, '-o', bin], { encoding: 'utf8' });
  if (r.status !== 0) return outcome('', `did not link: ${r.stderr.slice(0, 2000)}`);
  return runProcess(bin, []);
}

async function loadWasm() {
  const createVxsModule = require(path.join(root, 'web', 'vxs.js'));
  const lines = [];
  globalThis.vxsSinks = {
    terminal: (t) => lines.push(t),
    console: (t) => lines.push(t),
  };
  const M = await createVxsModule();
  const evalJson = M.cwrap('vxs_eval_json', 'string', ['string']);
  return (text) => {
    lines.length = 0;
    M._vxs_init();   // a fresh VM: nothing carries over from the last program
    const r = JSON.parse(evalJson(text));
    if (r.error_type === 'timeout') return { timeout: true };
    return outcome(lines.join('\n'), r.ok ? null : r.error);
  };
}

const same = (a, b) => a.out === b.out && a.error === b.error;

function show(name, r) {
  if (r.timeout) return `  ${name}: timed out`;
  let s = `  ${name}: ${JSON.stringify(r.out)}`;
  if (r.error) s += `\n  ${' '.repeat(name.length)}  error ${JSON.stringify(r.error)}`;
  return s;
}

// The verdict on one program, as backends.scm reads it.
function judge(prog, rt, work, runWasm, cache) {
  const text = fs.readFileSync(prog, 'utf8');
  if (cache.has(text)) return cache.get(text);
  const legs = {
    interpreter: runInterpreter(prog),
    aot: runAot(prog, rt, work),
    wasm: runWasm(text),
  };
  let verdict;
  if (Object.values(legs).some((r) => r.timeout)) verdict = { reply: 'rejected', legs };
  else {
    const differ = ['aot', 'wasm'].filter((k) => !same(legs[k], legs.interpreter));
    verdict = { reply: differ.length ? JSON.stringify(differ.join(' and ')) : '#t', legs };
  }
  cache.set(text, verdict);
  return verdict;
}

function runSeed(seed, examples, rt, work, runWasm) {
  return new Promise((resolve) => {
    const prog = path.join(work, 'prog.scm');
    const cache = new Map();
    const child = spawn(vx, [path.join('testcases', 'backends.scm')], { cwd: root });
    let result = null, runs = 0, errors = 0;
    child.stderr.on('data', (d) => process.stderr.write(d));
    const rl = readline.createInterface({ input: child.stdout });
    rl.on('line', (line) => {
      if (line === 'ready') {
        child.stdin.write(`(${JSON.stringify(prog)} ${seed} ${examples})\n`);
      } else if (line === 'run') {
        runs++;
        const v = judge(prog, rt, work, runWasm, cache);
        if (v.legs.interpreter.error) errors++;
        child.stdin.write(v.reply + '\n');
      } else if (line === 'final') {
        const v = judge(prog, rt, work, runWasm, cache);
        console.log('  The smallest program on which they differ:\n');
        console.log(fs.readFileSync(prog, 'utf8').replace(/^/gm, '    '));
        for (const [k, r] of Object.entries(v.legs)) console.log(show(k, r));
        console.log('');
        child.stdin.write('#t\n');
      } else if (line.startsWith('done ')) {
        result = line.slice(5);
      } else {
        console.log(`  [backends.scm] ${line}`);
      }
    });
    child.on('close', (code) => resolve({ code, result, runs, errors }));
  });
}

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  const work = fs.mkdtempSync(path.join(os.tmpdir(), 'vxs-backends-'));
  const t0 = Date.now();
  const rt = buildAotRuntime(work);
  const runWasm = await loadWasm();
  console.log(`  AOT runtime built in ${((Date.now() - t0) / 1000).toFixed(1)} s`);
  let failed = 0;
  for (const seed of opts.seeds) {
    const t = Date.now();
    const { code, result, runs, errors } = await runSeed(seed, opts.examples, rt, work, runWasm);
    const secs = ((Date.now() - t) / 1000).toFixed(1);
    if (code === 0 && result === 'holds') {
      console.log(`  ✅ [PASS] seed ${seed}: ${opts.examples} programs agree on all three back ends (${errors} of them end in an error; ${secs} s)`);
    } else {
      failed++;
      console.log(`  ❌ [FAIL] seed ${seed} (${runs} runs, ${secs} s): ${result ?? `backends.scm exited ${code}`}`);
    }
  }
  fs.rmSync(work, { recursive: true, force: true });
  process.exit(failed ? 1 : 0);
}

main();
