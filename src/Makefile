CXX             ?= clang++
VERSION         = 0.8
# A stamp baked into the binary at compile time. web/vxs.wasm is an
# artifact a browser will happily cache, so "is this the build I just
# made?" is a question that comes up — and guessing at it costs far more
# than printing it.
BUILDSTAMP      = $(shell date -u +%H:%M:%SZ)-$(shell git rev-parse --short HEAD 2>/dev/null || echo nogit)
DEFVER          = -DVERSION=$(VERSION) -DVXS_BUILD='"$(BUILDSTAMP)"'
CXXFLAGS        = -std=c++20 -O3 -Wall -Wextra -fno-strict-aliasing -fexceptions -fno-rtti $(DEFVER)

# Where emscripten lives, discovered rather than assumed. In order:
#
#   1. em++ already on PATH — you sourced emsdk_env.sh
#   2. $EMSDK, which the emsdk installer itself exports
#   3. EMSDK_DIR passed on the command line
#
# The old default named one developer's directory layout, which is simply
# wrong everywhere else — the first outside contributor hit it immediately
# and had to pass EMSDK_DIR by hand.
EMSDK_DIR       ?= $(if $(EMSDK),$(EMSDK)/upstream/emscripten,)
EMCC            = $(shell which em++ 2>/dev/null || echo $(EMSDK_DIR)/em++)
# STACK_OVERFLOW_CHECK=2: every stack-pointer move is bounds-checked, so an
# overrun of the 64 KB wasm stack aborts on the spot with "stack overflow"
# instead of silently corrupting memory, found later as "memory access out
# of bounds". That is how the watch-mode bug (lib/vxs/wgsl.scm passed 64 KB,
# copied onto the stack by cwrap 'string') presented for two and a half
# months. Level 1 is not enough: it only checks a cookie on return to JS,
# and that bug crashed before returning. Measured cost of 2: about 2%.
# testcases/test_watch_libs.js.
EMFLAGS         = -std=c++20 -O3 -fno-strict-aliasing -fexceptions -fno-rtti $(DEFVER) \
                  -s WASM=1 \
                  -s MODULARIZE=1 \
                  -s EXPORT_NAME='createVxsModule' \
                  -s ENVIRONMENT='web,node' \
                  -s EXPORTED_RUNTIME_METHODS='["ccall","cwrap","UTF8ToString","stringToUTF8"]' \
                  -s EXPORTED_FUNCTIONS='["_vxs_init","_vxs_eval","_vxs_eval_json","_vxs_step_fibers","_vxs_active_fibers_count","_vxs_clear_fibers","_vxs_stats_json","_vxs_settle_number","_vxs_settle_string","_vxs_settle_error","_vxs_settle_handle","_vxs_settle_bytes","_vxs_pending_externals","_vxs_host_handle_count","_vxs_lib_names","_vxs_register_lib","_malloc","_free","_vxs_settle_handle"]' \
                  -s ALLOW_MEMORY_GROWTH=1 \
                  -s STACK_OVERFLOW_CHECK=2 \
                  -s NO_EXIT_RUNTIME=1

NODE            = $(shell which node 2>/dev/null || echo $(EMSDK_DIR)/../../node/*/bin/node)

# Say so plainly rather than failing as "no such file or directory: /em++".
# web/vxs.wasm is no longer checked in, so this is now the difference
# between a browser demo and none, and it should not have to be guessed at.
define NEED_EMCC
	@command -v "$(EMCC)" >/dev/null 2>&1 || { \
	  echo "=== emscripten not found ==="; \
	  echo "  Looked for em++ on PATH, then \$$EMSDK, then EMSDK_DIR."; \
	  echo "  Fix by either:"; \
	  echo "    source /path/to/emsdk/emsdk_env.sh"; \
	  echo "    make -C src wasm EMSDK_DIR=/path/to/emsdk/upstream/emscripten"; \
	  exit 1; }
endef

all: vx-scheme wasm

# Recipes below are @-silenced so a test run reads as results rather than
# as a transcript of the commands producing them. Compiler and harness
# errors still surface — those go to stderr, which is untouched. Use
# `make V=1` to see the commands.
V ?= 0
ifeq ($(V),0)
Q = @
else
Q =
endif

# Every lib/*.scm is compiled into the binary as data (see embed_libs.sh).
# The wasm build has no filesystem, so `load` cannot reach lib/ there, and
# the browser is exactly where a livecoding library is wanted. Nothing in
# the table is evaluated until something loads it — only prelude.scm runs
# at startup — so a library costs nothing until it is used. Kept as real
# Scheme on disk so it can be edited and diffed, not as escaped C++.
SCHEME_LIBS := $(wildcard ../lib/*.scm) $(wildcard ../lib/*.wgsl) $(wildcard ../lib/*/*.scm) $(shell find ../lib -name '*.sld')

vx_embedded_libs.h: $(SCHEME_LIBS) embed_libs.sh
	@echo "=== EMBEDDING lib/*.scm, lib/*/*.scm and lib/**/*.sld ==="
	$(Q)./embed_libs.sh ../lib > $@

vx-scheme: vx_vm.cpp main.cpp vx_value.h vx_heap.h vx_vm.h vx_reader.h vx_compiler.h vx_embedded_libs.h
	@echo "=== BUILDING NATIVE vx-scheme ==="
	$(Q)$(CXX) $(CXXFLAGS) vx_vm.cpp main.cpp -o vx-scheme

wasm: vx_vm.cpp vx_wasm.cpp vx_value.h vx_heap.h vx_vm.h vx_reader.h vx_compiler.h vx_embedded_libs.h
	$(NEED_EMCC)
	@echo "=== BUILDING WASM (web/vxs.js, web/vxs.wasm) ==="
	$(Q)mkdir -p ../web
	$(Q)$(EMCC) $(EMFLAGS) vx_vm.cpp vx_wasm.cpp -o ../web/vxs.js

# What stamp would a build made right now carry? Compare against the line
# the page prints at boot to settle whether a tab is running the binary on
# disk, which a browser cache can otherwise make unanswerable.
buildstamp:
	@echo "$(BUILDSTAMP)"

test: vx-scheme wasm test-suite test-gc test-threads test-unit test-wasm test-ports test-async test-gpu test-aot test-repl test-r4rs
	@echo ""
	@echo "════════════════════════════════════════════════════════════════"
	@echo "  ✨ ALL TEST PHASES PASSED ✨"
	@echo "════════════════════════════════════════════════════════════════"

test-suite: vx-scheme
	@echo "=== RUNNING GROUND-UP SCHEME TEST SUITE ==="
	$(Q)./vx-scheme ../testcases/run_suite.scm

# The original 2002-era regression harness: r4rstest.scm (SLIB's R4RS
# conformance suite) plus the classic benchmarks, each diffed
# byte-for-byte against testcases/good/. Exercises things the ground-up
# suite doesn't reach for free — dynamic.scm's self-hosted type
# inferencer parsing its own 2300-line source was what first surfaced
# the GC rooting bug fixed earlier this session, for instance. Was run
# by hand all session; wired in here so a regression here can't go
# unnoticed the way it did before.
test-r4rs: vx-scheme
	@echo "=== RUNNING CLASSIC vx-test.scm HARNESS (R4RS + benchmarks vs. golden files) ==="
	$(Q)cd ../testcases && ../src/vx-scheme vx-test.scm

# The collector under torture: a collection before EVERY allocation, so a
# value live across one and invisible to mark_roots dies at its first
# opportunity instead of its thousandth. Six rooting bugs were found this
# way; none was reachable at the default threshold.
#
# NOT in `test`, and the reason is cost: it is O(heap) per allocation,
# about seven minutes for the suite against under two seconds normally.
# Run it before merging anything that touches the VM, the scheduler or a
# root set. See MANUAL section 6 for the rest of the toolkit
# (--gc-every, --gc-poison, and guard malloc).
test-gc-stress: vx-scheme
	@echo "=== RUNNING THE SUITE UNDER --gc-stress (collect per allocation) ==="
	$(Q)cd .. && ./src/vx-scheme --gc-stress testcases/run_suite_gc_stress.scm

# The property layers at length: 2000 cases a property, under five seeds.
# Not part of `make test`, which runs 100 cases under seed 0.
test-props: vx-scheme
	@echo "=== RUNNING THE PROPERTY LAYERS AT LENGTH ==="
	$(Q)cd .. && ./src/vx-scheme testcases/run_props.scm

test-gc:
	@echo "=== RUNNING MARK-AND-SWEEP GC UNIT & STRESS TESTS ==="
	$(Q)$(CXX) $(CXXFLAGS) vx_vm.cpp ../testcases/test_vx_gc.cpp -o test_gc && ./test_gc && rm test_gc

# Several VMs on several threads at once. Before each thread kept its own
# fiber list, this crashed in four runs of five. `tsan` runs it under
# ThreadSanitizer, which names a race instead of hoping for a crash.
test-threads:
	@echo "=== RUNNING SEVERAL VMS ON SEVERAL THREADS ==="
	$(Q)$(CXX) $(CXXFLAGS) -pthread vx_vm.cpp ../testcases/test_vx_threads.cpp -o test_threads && ./test_threads && rm test_threads

test-unit:
	@echo "=== RUNNING STRUCTURED UNIT MATRIX ==="
	$(Q)$(NODE) ../testcases/run_all_tests.js

test-wasm:
	@echo "=== RUNNING WASM PRESETS & FIBER SCHEDULER TESTS ==="
	$(Q)$(NODE) ../testcases/test_wasm_presets.js
	$(Q)$(NODE) ../testcases/test_watch_libs.js

# Browser output ports: where `display` actually lands in the wasm build.
# Needs a real module with JS sinks attached, so it cannot live in the
# Scheme suite — the whole question is which host callback receives the
# text.
test-ports:
	@echo "=== RUNNING BROWSER HOST TESTS (output ports, form sequencing) ==="
	$(Q)$(NODE) ../testcases/test_browser_ports.js

# Externally-settled futures. Necessarily lives here rather than in the
# Scheme suite: the point is that a fiber blocks until the JS EVENT LOOP
# settles it, which needs a host with an event loop and a driver that
# returns control between steps. setTimeout stands in for the
# promise-returning WebGPU calls this exists for.
test-async:
	@echo "=== RUNNING ASYNC / EXTERNAL FUTURE TESTS ==="
	$(Q)$(NODE) ../testcases/test_async_futures.js

# The GPU host paths, against a fake WebGPU (testcases/fake_webgpu.js).
#
# No shader runs and no GPU is involved. What this covers is everything
# AROUND the shader — compile futures, shader and buffer handle lifetimes,
# uploads, readback — which is where every silent failure has actually
# been. Those paths used to be reachable only by opening a browser and
# looking at a canvas, which meant a failure could only be described, never
# pasted.
test-gpu:
	@echo "=== RUNNING GPU HOST-PATH TESTS (fake WebGPU) ==="
	$(Q)$(NODE) ../testcases/test_gpu_readback.js
	@echo "=== RUNNING ALL GPU PRESETS (fake WebGPU) ==="
	$(Q)$(NODE) ../testcases/test_gpu_presets.js

# AOT: compile a program to a standalone native binary and check what it
# prints against the same golden file the interpreter is held to. Used to
# run the benchmark programs too and just dump their output — but
# test-r4rs already runs every one of them diffed against good/, so that
# was noise verifying nothing. This keeps the part that was actually
# unique: that the AOT path agrees with the interpreter.
test-aot: vx-scheme
	@echo "=== VERIFYING STANDALONE AOT NATIVE COMPILER ==="
	@./vx-scheme -c ../testcases/ack.scm -o ack_bin > /dev/null
	@./ack_bin > ack_aot.out
	@if diff -q ack_aot.out ../testcases/good/ack.good > /dev/null 2>&1; then \
	  echo "  ✅ [PASS] AOT binary output matches good/ack.good"; \
	  rm -f ack_bin ack_aot.out; \
	else \
	  echo "  ❌ [FAIL] AOT binary output differs from good/ack.good"; \
	  diff ack_aot.out ../testcases/good/ack.good || true; \
	  rm -f ack_bin ack_aot.out; \
	  exit 1; \
	fi
	@./vx-scheme -c ../testcases/aot_constants.scm -o aotc_bin > /dev/null
	@./aotc_bin > aotc_aot.out; ./vx-scheme ../testcases/aot_constants.scm > aotc_interp.out
	@if diff -q aotc_aot.out aotc_interp.out > /dev/null 2>&1; then \
	  echo "  ✅ [PASS] AOT constants and a top-level touch match the interpreter"; \
	  rm -f aotc_bin aotc_aot.out aotc_interp.out; \
	else \
	  echo "  ❌ [FAIL] AOT differs from the interpreter on aot_constants.scm"; \
	  diff aotc_aot.out aotc_interp.out || true; \
	  rm -f aotc_bin aotc_aot.out aotc_interp.out; \
	  exit 1; \
	fi

# Differential testing: generated programs, each run by the interpreter, by
# an AOT binary and by the wasm build, which must print the same thing and
# fail the same way. A disagreement is shrunk to the smallest program that
# shows it. Not in `test`: about a minute a seed, almost all of it AOT
# compiles. testcases/test_backends.js says what it compares and how.
test-backends: vx-scheme wasm
	@echo "=== RUNNING GENERATED PROGRAMS ON THE INTERPRETER, AOT AND WASM ==="
	$(Q)$(NODE) ../testcases/test_backends.js --seeds 1-3 --examples 100

# The REPL over a PIPE. Worth a test because its failure mode is silent:
# without --repl a non-tty stdin is slurped to EOF and evaluated as a
# script, so a REPL driven by anything that is not a terminal — an
# editor's inferior process, a wrapper, a harness — looks like a hang
# rather than an error. Emacs' comint allocates a pty and is fine; a pipe
# is not, and that difference is invisible until someone hits it.
test-repl: vx-scheme
	@echo "=== VERIFYING --repl OVER A PIPE (editor inferior process) ==="
	@out=$$(printf '(+ 1 2)\n(car (list 7 8))\n' | ./vx-scheme --repl 2>&1); \
	if echo "$$out" | grep -q '=> 3' && echo "$$out" | grep -q '=> 7' \
	   && echo "$$out" | grep -q 'vxs>'; then \
	  echo "  ✅ [PASS] prompts and values over a pipe"; \
	else \
	  echo "  ❌ [FAIL] --repl did not drive the interactive loop"; \
	  echo "$$out"; exit 1; \
	fi
	@out=$$(printf '(display "a")\n(display {:x 1))\n(display "b")\n' | ./vx-scheme --repl 2>&1); \
	if echo "$$out" | grep -q 'unbalanced' && echo "$$out" | grep -q 'b'; then \
	  echo "  ✅ [PASS] an over-closed form errors and does not swallow what follows"; \
	else \
	  echo "  ❌ [FAIL] over-closed input did not recover"; echo "$$out"; exit 1; \
	fi
	@out=$$(printf '(define (f x)\n (* x 2))\n(display (f 21))\n' | ./vx-scheme --repl 2>&1); \
	if echo "$$out" | grep -q '42'; then \
	  echo "  ✅ [PASS] and a genuine multi-line form still spans lines"; \
	else \
	  echo "  ❌ [FAIL] multi-line input broke"; echo "$$out"; exit 1; \
	fi
	@out=$$(printf '(display "batch")\n' | ./vx-scheme 2>&1); \
	if [ "$$out" = "batch" ]; then \
	  echo "  ✅ [PASS] and without the flag a pipe is still a script"; \
	else \
	  echo "  ❌ [FAIL] piped stdin without --repl changed behaviour"; \
	  echo "$$out"; exit 1; \
	fi

# AddressSanitizer. Deliberately NOT part of `test` — it needs its own -O0
# build and runs several times slower, so it belongs before committing VM
# work rather than in the edit loop.
#
# It has already paid for itself: the use-after-free in touch presented as
# a bare segfault, and ASan turned that into three stack traces naming the
# allocation, the free and the read. That is the difference between "the
# scheduler deletes fibers and touch holds a raw pointer" as a hypothesis
# and as a fact.
asan: vx_vm.cpp main.cpp vx_value.h vx_heap.h vx_vm.h vx_reader.h vx_compiler.h vx_embedded_libs.h
	@echo "=== BUILDING + RUNNING SUITE UNDER ADDRESSSANITIZER ==="
	$(Q)$(CXX) -std=c++20 -O0 -g -fsanitize=address -fno-omit-frame-pointer \
	    -fno-strict-aliasing -fexceptions -fno-rtti $(DEFVER) \
	    vx_vm.cpp main.cpp -o vx-scheme-asan
	$(Q)cd .. && src/vx-scheme-asan testcases/run_suite.scm
	$(Q)cd ../testcases && ../src/vx-scheme-asan vx-test.scm
	@rm -f vx-scheme-asan
	@echo "  ✅ [PASS] no ASan reports"

# The thread test under ThreadSanitizer. On Linux, setarch -R turns off
# address randomization, because TSan rejects the memory map that a recent
# kernel gives it ("unexpected memory mapping").
tsan: vx_vm.cpp vx_value.h vx_heap.h vx_vm.h vx_reader.h vx_compiler.h vx_embedded_libs.h
	@echo "=== BUILDING + RUNNING THE THREAD TEST UNDER THREADSANITIZER ==="
	$(Q)$(CXX) -std=c++20 -O1 -g -fsanitize=thread -fno-strict-aliasing \
	    -fexceptions -fno-rtti $(DEFVER) \
	    vx_vm.cpp ../testcases/test_vx_threads.cpp -o test-threads-tsan
	$(Q)if command -v setarch >/dev/null; then setarch $$(uname -m) -R ./test-threads-tsan; \
	    else ./test-threads-tsan; fi
	@rm -f test-threads-tsan
	@echo "  ✅ [PASS] no TSan reports"

# Deliberately NOT part of `test`: these print maze art, series tables and
# pi digits, and check nothing. test-r4rs runs the same programs against
# golden files and reports a total time. This target is for when you
# actually want to look at the output.
bench: vx-scheme
	@echo "=== CLASSIC SCHEME BENCHMARKS (visual output, unverified) ==="
	./vx-scheme ../testcases/ack.scm
	./vx-scheme ../testcases/puzzle.scm
	./vx-scheme ../testcases/maze.scm
	./vx-scheme ../testcases/pi.scm
	./vx-scheme ../testcases/sieve.scm
	./vx-scheme ../testcases/series.scm

clean:
	rm -f *.o vx_embedded_libs.h vx-scheme vx-scheme-asan test-threads-tsan vxs-* test_fibers ack_bin ack_aot.out a.out
	rm -rf *.dSYM
