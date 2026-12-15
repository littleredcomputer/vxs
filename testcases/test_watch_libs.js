//----------------------------------------------------------------------
// Large strings into the VM: watch-mode library overrides, and big programs.
//
// THE BUG THIS PINS. The page passed text into wasm with cwrap's 'string'
// argument type, which copies it onto the wasm STACK -- 64 KB. lib/vxs/wgsl.scm
// grew past 64 KB on 2026-09-21, and from then on every watch-mode
// registration of it overran the stack by ~2 KB. An -O3 build checks
// nothing, so the overrun was silent and surfaced LATER, as "memory access
// out of bounds" in whichever program the damage reached: small demos
// survived, a 100k-point wrangle did not, and the same file pasted without
// watch mode ran fine. Diagnosed with a STACK_OVERFLOW_CHECK=2 build, whose
// abort named _emscripten_stack_alloc -- the copy, not any recursion.
//
// Two halves, because a Node test cannot see how the PAGE calls wasm:
//   1. behaviour: every lib registered through the heap, as web/app.js now
//      does, then a program that loads the GPU libraries, compiles a
//      wrangle kernel and allocates a few MB -- and a program over 64 KB.
//   2. the page source: no 'string' argument types in web/*.js wasm calls.
//      Crude on purpose -- it is a tripwire, and the comment it points at
//      (heapStringFn in web/app.js) says why.
//----------------------------------------------------------------------

const fs = require('fs');
const path = require('path');
const root = path.join(__dirname, '..');
const createVxsModule = require(path.join(root, 'web', 'vxs.js'));

(async () => {
  globalThis.vxsPrint = () => {};
  const M = await createVxsModule({ print: () => {}, printErr: () => {} });
  M.ccall('vxs_init', null, [], []);

  // The page's helper, restated: strings through malloc, never the stack.
  const heapStringFn = (name, returnType, nStrings) => {
    const f = M.cwrap(name, returnType, Array(nStrings).fill('number'));
    return (...strings) => {
      const ptrs = strings.map((s) => {
        const n = s.length * 3 + 1;
        const p = M._malloc(n);
        M.stringToUTF8(s, p, n);
        return p;
      });
      try { return f(...ptrs); } finally { ptrs.forEach((p) => M._free(p)); }
    };
  };
  const ev = heapStringFn('vxs_eval', 'string', 1);
  const register = heapStringFn('vxs_register_lib', null, 2);

  let bad = 0, total = 0;
  const check = (name, cond, detail) => {
    total++;
    if (!cond) bad++;
    console.log(`  ${cond ? "✅ [PASS]" : "❌ [FAIL]"} ${name}${cond ? "" : "  " + detail}`);
  };
  const attempt = (thunk) => { try { return thunk(); } catch (e) { return `CRASH ${e.message}`; } };

  // 1a. Every library, registered the way watch mode does.
  const names = M.cwrap('vxs_lib_names', 'string', [])().split(',');
  const sizes = names.map((n) => fs.statSync(path.join(root, 'lib', n)).size);
  const largest = Math.max(...sizes);
  for (const n of names) register(n, fs.readFileSync(path.join(root, 'lib', n), 'utf8'));
  check(`registered ${names.length} libraries (largest ${largest} bytes)`, true, '');

  // 1b. Then a program shaped like the one that crashed: the GPU libraries,
  // a compiled wrangle kernel, and a few MB of point and scratch buffers.
  ev('(eval-budget-ms! 20000)');
  let r = attempt(() => ev(`
    (import (vxs gpu) (vxs points) (vxs wrangle))
    (define N 100000)
    (define grid (make-points N))
    (scratch-attributes! '((a :f32) (b :f32) (c :f32) (d :f32) (e :f32)))
    (define S (make-scratch N))
    (define k (wrangle-scheme '(point position 0.01 (vec3 a b c) (a (+ a 1.0)))))
    (string? k)`));
  check("with every override registered, a large wrangle program runs", r.trim() === '#t', `got ${r}`);

  // 1c. A program text past the stack size. Comments are the cheapest bulk:
  // the reader skips them, so this measures the transfer, not evaluation.
  const filler = (';' + ' '.repeat(78) + '\n').repeat(Math.ceil(100000 / 80));
  r = attempt(() => ev(filler + '(+ 1 2)'));
  check(`a ${filler.length}-byte program evaluates`, r.trim() === '3', `got ${r}`);

  // 2. The page must not pass strings on the stack.
  const offenders = [];
  for (const f of fs.readdirSync(path.join(root, 'web'))) {
    if (!f.endsWith('.js') || f === 'vxs.js') continue;
    fs.readFileSync(path.join(root, 'web', f), 'utf8').split('\n').forEach((line, i) => {
      if (/\[[^\]]*'string'[^\]]*\]/.test(line)) offenders.push(`web/${f}:${i + 1}: ${line.trim()}`);
    });
  }
  check("web/*.js passes no 'string' argument types to wasm (use heapStringFn)",
        offenders.length === 0, '\n    ' + offenders.join('\n    '));

  console.log(`\n  ${total - bad}/${total} passed`);
  if (bad) process.exit(1);
})();
