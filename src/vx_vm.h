#pragma once

#include "vx_value.h"
#include "vx_heap.h"
#include <vector>
#include <deque>
#include <map>
#include <memory>
#include <fstream>
#include <unordered_map>
#include <string>
#include <iostream>
#include <sstream>
#include <cmath>
#include <numeric>
#include <stdexcept>
#include <chrono>

namespace vxs {

//=============================================================================
// Bytecode Opcodes
//=============================================================================
enum Opcode : uint8_t {
  OP_CONST = 0,
  OP_NIL,
  OP_TRUE,
  OP_FALSE,
  OP_UNSPECIFIED,

  OP_POP,

  OP_DEF_GLOBAL,
  OP_GET_GLOBAL,
  OP_SET_GLOBAL,

  OP_GET_LOCAL,
  OP_SET_LOCAL,

  OP_GET_UPVALUE,
  OP_SET_UPVALUE,

  OP_JUMP,
  OP_JUMP_IF_FALSE,

  // NOTE: there are deliberately no arithmetic or comparison opcodes.
  // +, -, <, eq? and friends are ordinary subrs, reached through OP_CALL
  // like any other procedure. Measured, a subr call costs about what a
  // Scheme closure call costs (~18ns against a ~60ns loop iteration), so
  // an opcode would buy a little speed in exchange for making these
  // names keywords — unshadowable, unpassable to map, unredefinable in a
  // test. This VM's bet is a small dispatch loop and a smarter compiler;
  // inlining `let` bought 22% across the whole suite by making the
  // compiler do more, not the loop. A set of such opcodes did once exist
  // here, fully implemented and never emitted by anything.
  OP_CALL,
  OP_TAIL_CALL,
  OP_RETURN,

  OP_CLOSURE,
  OP_FUTURE,
  OP_TOUCH,
  OP_YIELD,

  // Values in both directions across a suspension. OP_YIELD_VALUE pops
  // what the fiber is handing out; OP_PUSH_RESUME pushes what the
  // resumer handed back, and is what makes (yield v) an EXPRESSION
  // rather than a statement. Bare (yield) still compiles to two
  // dispatches — OP_YIELD, OP_PUSH_RESUME — so nothing already written
  // executes more instructions than it did.
  OP_YIELD_VALUE,
  OP_PUSH_RESUME,

  // guard, compiled inline. OP_PUSH_HANDLER carries a u16 offset to the
  // catch target, exactly as the jumps do, and parks a handler record on
  // the fiber; OP_POP_HANDLER drops it when the body finishes normally.
  // Fiber state, not C++ state — which is the whole point, since it is
  // what lets the body (yield) and lets a raise find its handler without
  // a nested dispatch to unwind.
  OP_PUSH_HANDLER,
  OP_POP_HANDLER,

  // unwind-protect support: push a cleanup closure onto the fiber's
  // winder list / pop it back onto the operand stack (to be called).
  // The winder list lives on the Fiber — not the C++ stack — which is
  // what makes (yield) inside a protected body legal: pending cleanups
  // are fiber state and survive suspension like everything else the
  // fiber owns.
  OP_PUSH_WINDER,
  OP_POP_WINDER,

  // Bind a fresh local: pop the operand stack into a slot, overwriting it
  // UNCONDITIONALLY. Deliberately not OP_SET_LOCAL, which writes *through*
  // an ObjUpvalue box if the slot holds one — see the dispatch comment.
  // Appended at the end of the enum on purpose: AOT output (main.cpp)
  // emits raw opcode bytes, so renumbering existing ops would invalidate
  // any previously generated binary.
  OP_INIT_LOCAL,

  // touch, but a failed future yields its error object as a VALUE instead
  // of raising. Exists because a raise needs a handler, `guard` cannot
  // suspend, and the failures that matter — pipeline compilation, mapAsync,
  // device-lost — are exactly the asynchronous ones. Appended at the end of
  // the enum: AOT emits raw opcode bytes, so renumbering breaks binaries.
  OP_TOUCH_VALUE
};

//=============================================================================
// Call Frame
//=============================================================================
struct CallFrame {
  ObjClosure *closure;
  const uint8_t *ip;
  size_t stack_base;
};

//=============================================================================
// SlabStack: a Value stack chunked into fixed-size, individually-owned
// slabs rather than one contiguous, reallocating buffer.
//
// Growth only ever appends a new slab — it never moves a slab that's
// already been handed out. That's what lets call_closure push a nested
// call's frame directly onto the *caller's own* fiber (rather than
// spinning up an isolated Fiber per call, see the VM's call_closure) and
// what lets a native subr hold a raw Value* into the stack for the
// duration of its call: nothing already allocated ever relocates, no
// matter how much gets pushed above it in the meantime.
//
// operator[] is index-based (does a slab lookup), so ordinary single-slot
// access (locals, upvalue capture, etc.) works exactly as it did against
// a flat std::vector<Value> — no caller needs to change. The one thing a
// chunked buffer *can't* give you for free is raw pointer arithmetic over
// a multi-slot contiguous window, which is exactly what a subr's
// `Value *args` parameter is. contiguous_range() answers "does this
// range live in one slab" so the two call sites that hand a subr a raw
// pointer (OP_CALL/OP_TAIL_CALL) can take the fast path (direct pointer,
// the overwhelmingly common case) or fall back to copying that call's
// argc-sized window into a scratch buffer on the rare occasion it
// straddles a slab boundary.
//=============================================================================
class SlabStack {
public:
  static constexpr size_t SLAB_BITS = 12;           // 4096 Values/slab (32 KB)
  static constexpr size_t SLAB_SIZE = size_t(1) << SLAB_BITS;
  static constexpr size_t SLAB_MASK = SLAB_SIZE - 1;

  inline size_t size() const { return sz; }
  inline bool empty() const { return sz == 0; }

  inline Value &operator[](size_t i) {
    return slabs[i >> SLAB_BITS][i & SLAB_MASK];
  }
  inline const Value &operator[](size_t i) const {
    return slabs[i >> SLAB_BITS][i & SLAB_MASK];
  }

  inline Value &back() {
    assert(sz > 0 && "back() on empty SlabStack");
    return (*this)[sz - 1];
  }

  inline void push_back(Value v) {
    ensure_capacity(sz + 1);
    (*this)[sz] = v;
    ++sz;
  }

  inline void pop_back() {
    assert(sz > 0 && "pop_back() on empty SlabStack");
    --sz;
  }

  inline void resize(size_t new_size, Value fill = Value::unspecified()) {
    if (new_size > sz) {
      ensure_capacity(new_size);
      for (size_t i = sz; i < new_size; ++i) (*this)[i] = fill;
    }
    sz = new_size;
  }

  // If [start, start+count) lies within a single slab, points *out at
  // its address and returns true (the common case — direct, no copy).
  // Otherwise returns false and leaves *out untouched; the caller is
  // expected to fall back to a copy.
  inline bool contiguous_range(size_t start, size_t count, Value **out) {
    if (count == 0) {
      static Value empty_sentinel = Value::unspecified();
      *out = &empty_sentinel;
      return true;
    }
    size_t first_slab = start >> SLAB_BITS;
    size_t last_slab = (start + count - 1) >> SLAB_BITS;
    if (first_slab != last_slab) return false;
    ensure_capacity(start + count);
    *out = &slabs[first_slab][start & SLAB_MASK];
    return true;
  }

private:
  std::vector<std::unique_ptr<Value[]>> slabs;
  size_t sz = 0;

  inline void ensure_capacity(size_t needed) {
    while (needed > slabs.size() * SLAB_SIZE) {
      slabs.push_back(std::make_unique<Value[]>(SLAB_SIZE));
    }
  }
};

//=============================================================================
// Fiber (Cooperative Coroutine)
//=============================================================================
// A live `guard`, parked on the fiber that entered it.
//
// The depths are what a raise restores before running the handler. R7RS
// says the clauses evaluate in the dynamic environment of the guard, not
// of the raise, so unwinding FIRST is not an optimisation — it is the
// semantics. They are recorded rather than recomputed because by the time
// a raise is looking for them, the frames that knew are gone.
struct Handler {
  Value handler;            // (lambda (var) (cond clause...))
  const uint8_t *catch_ip;  // where to resume, once unwound
  size_t frame_depth;
  size_t stack_depth;
  size_t winder_depth;
  size_t temp_roots;
  size_t temp_obj_roots;
};

struct Fiber {
  enum class State {
    Ready,
    Running,
    Suspended,
    Completed,
    Error
  };

  State state;
  SlabStack stack;
  std::deque<CallFrame> frames;   // single-element pointer stability, see SlabStack comment
  Value result;
  std::string error_message;

  // Pending unwind-protect cleanups (innermost last). Deliberately fiber
  // state rather than C++-stack state: a protected body may (yield) and
  // the cleanups outlive the suspension; escape continuations and fiber
  // errors run them on the way out (see step_fiber / call/cc's catch).
  // A fiber DISCARDED while suspended (vxs_clear_fibers) does NOT run
  // its winders — that is our custodian moment: teardown is explicit,
  // loud, and not a control transfer. Tying cleanup to fiber liveness
  // would be the guardian/finalizer tar pit by another name.
  std::vector<Value> winders;

  // Live `guard`s, innermost last — the same shape as `winders`, and for
  // the same reason: a guarded body may suspend, and the handler has to
  // outlive that. This is what replaced a C++ try/catch scoped to a
  // nested call_closure, and with it the rule that a guarded body could
  // not yield.
  std::vector<Handler> handlers;

  // Continuation snapshot for call/cc
  std::vector<Value> saved_continuation;
  Fiber *parent_fiber = nullptr;

  // The future this fiber COMPUTES (nil if it wasn't spawned by `future`).
  // ObjFuture holds a raw Fiber* with no reverse link, so when the
  // scheduler reaps a completed fiber it needs a way back to settle the
  // future and clear that pointer — otherwise the future is left holding
  // freed memory and the next `touch` reads it. Held as a Value so
  // mark_fiber traces it; see the invariant note on ObjFuture.
  Value backing_future = Value::nil();

  // The future this fiber is BLOCKED on, nil when runnable. A blocked
  // fiber deliberately stays in active_fibers — it is just a suspended
  // fiber that re-suspends until its future settles. Keeping it in the
  // ring means no second root set for the collector to remember to trace,
  // which is one fewer invariant to keep not-forgetting. The field earns
  // its place by making "blocked" observable: an embedder can report it,
  // and a wait nothing can ever satisfy becomes a diagnosable deadlock
  // rather than a silent hang.
  Value awaited = Value::nil();

  // The two halves of a coroutine handoff, and deliberately fiber state
  // rather than anything the scheduler owns: both must survive an
  // arbitrarily long suspension, and a fiber may sit suspended across
  // any number of collections. Traced by mark_fiber.
  //
  // `yielded` is what (yield v) handed out, read by whoever resumes.
  // `resume_value` is what that resumer passed back, pushed by
  // OP_PUSH_RESUME when the fiber runs again. A round-robin resume
  // leaves it unspecified, which is what every existing (yield) sees
  // and has always seen.
  Value yielded = Value::unspecified();
  Value resume_value = Value::unspecified();

  // Current ports, PER FIBER. They used to be one slot on the VM, which
  // is wrong the moment two fibers redirect at once: with-output-to-string
  // saves the previous port, rebinds, and restores on the way out, and if
  // another fiber rebinds in between it captures the FIRST one's binding
  // as its "previous". Both cleanups then run, in the wrong order, and the
  // global is left pointing at a string port belonging to a finished
  // fiber — after which every display in the VM goes somewhere nobody
  // reads. Every winder fired correctly; the state being restored was
  // simply not the restoring fiber's to own.
  //
  // Captured at spawn from whatever the parent was using, which is what
  // dynamic binding means: a fiber started inside a redirection belongs to
  // it, and one that redirects itself does not leak that outward.
  //
  // Unspecified means "no override, use the VM's" — the state a fiber
  // created before the ports exist is in, and the state all code outside
  // any fiber is in.
  Value out_port = Value::unspecified();
  Value in_port = Value::unspecified();

  // The parameter bindings in force (R7RS parameterize): an immutable
  // alist of (key . value), innermost first, so a child captures its
  // parent's by sharing the pointer and nothing it does is seen outside.
  // Captured at spawn like the ports, and unspecified in the same sense:
  // no binding of the fiber's own, use the VM's.
  Value params = Value::unspecified();

  // Set when `generator` created this fiber, so code inside can ask
  // whether it is being driven by `resume` or by the scheduler.
  //
  // (yield) itself cannot complain about being called outside a
  // generator, because doing so is perfectly legal — every demo yields to
  // the scheduler once a frame. So a form that is only meaningful under
  // `resume` — one that expects an answer back — has to ask, and this is
  // what it asks.
  bool driven_by_generator = false;

  // WHERE THIS FIBER WAS MADE. Three sites construct one and they are
  // hard to tell apart in a report: a future's child, a generator's, and
  // call_closure's throwaway scratch all look identical once something has
  // gone wrong with them. __FILE__/__LINE__ at the call is free and makes
  // a diagnostic name the culprit instead of describing it.
  //
  // A live registry comes with it, because the invariant worth checking
  // needs the LIST: is_dispatching asserts that the current_fiber ->
  // parent_fiber chain is exactly the set of fibers presently Running, and
  // mark_roots reaches a fiber only through that chain or active_fibers.
  // Neither claim is checkable without knowing which fibers exist.
  const char *birth_file;
  int birth_line;

  // Set when a heap object ADOPTS this fiber -- a generator owns its
  // fiber, and blacken_obj marks it through the generator. Such a fiber is
  // legitimately absent from active_fibers and from the current chain, so
  // check_running_fibers_rooted must not report it. Without this the
  // check drowned its own signal in 39,000 false positives.
  Obj *owner = nullptr;

  // One list per thread, not per process: a VM and its fibers stay on the
  // thread that made them, so VMs on different threads never share it.
  static std::vector<Fiber *> &live() {
    static thread_local std::vector<Fiber *> v;
    return v;
  }

  inline Fiber(const char *file = "?", int line = 0)
      : state(State::Ready), result(Value::unspecified()),
        parent_fiber(nullptr), birth_file(file), birth_line(line) {
    live().push_back(this);
  }

  inline ~Fiber() {
    auto &v = live();
    for (size_t i = 0; i < v.size(); ++i) {
      if (v[i] == this) { v[i] = v.back(); v.pop_back(); break; }
    }
  }

  inline std::string origin() const {
    const char *b = birth_file ? birth_file : "?";
    const char *slash = b;
    for (const char *p = b; *p; ++p) if (*p == '/') slash = p + 1;
    return std::string(slash) + ":" + std::to_string(birth_line);
  }

  inline void push(Value v) {
    stack.push_back(v);
  }

  inline Value pop() {
    assert(!stack.empty() && "Stack underflow");
    Value v = stack.back();
    stack.pop_back();
    return v;
  }

  inline Value &top(size_t offset = 0) {
    assert(stack.size() > offset && "Stack peek out of bounds");
    return stack[stack.size() - 1 - offset];
  }
};

// Escape-only ("bounded") continuations: call-with-current-continuation
// creates a fresh, otherwise-ordinary ObjSubr per invocation, and its own
// identity (a raw pointer, not a separately-tracked token) is what a
// throw of this type carries to identify which invocation it belongs to.
// A C++ exception is what makes this work across arbitrarily nested
// run_dispatch/call_closure/native-subr C++ call frames (map, for-each,
// filter, ...) for free, via ordinary stack unwinding — the same
// property that makes call/cc awkward for anything beyond escape-only
// use is exactly what we're not attempting here. If nothing catches it
// (the escape procedure outlived the call/cc that created it and was
// invoked again later), it surfaces at the top level as a plain runtime
// error instead of crashing, since it derives from std::exception and
// main.cpp's top-level eval_string already catches std::exception.
struct ContinuationEscape : std::runtime_error {
  Obj *target;
  Value value;
  ContinuationEscape(Obj *t, Value v)
      : std::runtime_error("escape continuation invoked outside its dynamic extent"),
        target(t), value(v) {}
};

// raise/guard's exception type. Deliberately carries NO Value payload —
// unlike ContinuationEscape above (whose value field turned out to need
// a manual GC-rooting patch at its one call site once cleanups-during-
// unwind became possible), the raised value instead lives in
// VM::in_flight_raises, a plain vector mark_roots walks directly. A
// std::string is safe to carry here since it holds no Scheme heap
// references — see run_dispatch's file header for the same "no locks
// needed, yield points are the boundaries" ethos: keeping Scheme values
// in structures the GC already knows how to find is the same idea
// applied to exception payloads instead of scheduling.
struct RaiseEscape : std::runtime_error {
  explicit RaiseEscape(const std::string &msg) : std::runtime_error(msg) {}
};

//=============================================================================
// Virtual Machine & Global Environment
//=============================================================================
struct VM {
  Heap heap;
  std::unordered_map<std::string, Value> globals;
  std::unordered_map<std::string, uint32_t> symbol_table;
  std::vector<std::string> symbol_names;
  std::unordered_map<std::string, ObjClosure *> macros;
  uint32_t next_gensym_id = 1;

  // --- Libraries: R7RS define-library and import ------------------------
  // A library's names are globals under a QUALIFIED KEY, its name and the
  // spelling: foo in (vxs wgsl) is the global "(vxs wgsl) foo". No reader
  // can produce that symbol, so it cannot collide with a top-level name.
  // The compiler resolves every free name to its key when it compiles, so
  // a library's code runs exactly as top-level code does; nothing about a
  // library exists at run time but its globals.
  //
  // (vxs base) is the built-ins, the globals and macros that exist once
  // the prelude has run. Their keys are their spellings.
  struct Library {
    std::string name;                                      // "(vxs wgsl)"
    std::unordered_map<std::string, std::string> scope;    // imported spelling -> key
    std::unordered_map<std::string, std::string> exports;  // exported spelling -> key
    bool loading = true;                                   // its body has not finished
  };
  std::unordered_map<std::string, std::unique_ptr<Library>> libraries;  // by name
  Library top_level;                   // what the top level has imported
  Library *current_library = nullptr;  // the library whose body is compiling or running

  // The global key a free name means here: an import, else in a library
  // its own qualified name, else the spelling itself.
  inline std::string global_key(const std::string &spelling) const {
    // [a b] and {k v} read as calls of these: reader syntax, not a name
    // the library chose.
    if (spelling == "%bracket-vector" || spelling == "%brace-map") return spelling;
    const Library &env = current_library ? *current_library : top_level;
    auto it = env.scope.find(spelling);
    if (it != env.scope.end()) return it->second;
    return current_library ? current_library->name + " " + spelling : spelling;
  }
  // (vxs base) exports what the VM defines when it is built. A host that
  // registers primitives of its own afterwards (the browser's canvas and
  // GPU) calls this once they are in, so that a library can import them.
  // Not later: by then the top level's own definitions are globals too.
  void extend_base_library();

  // Forget every loaded library but (vxs base), so the next import of
  // each loads it again, redefining its globals in place. The page does
  // this when a program starts afresh, as a reload of each file used to.
  // The top level's imports go too. They name the bindings of libraries
  // that are no longer loaded, and keeping them would let a program that
  // never imports a library still reach the last program's copy of it.
  inline void unload_libraries() {
    for (auto it = libraries.begin(); it != libraries.end();) {
      if (it->first == "(vxs base)") ++it;
      else it = libraries.erase(it);
    }
    top_level.scope.clear();
  }

  inline bool is_imported(const std::string &spelling) const {
    const Library &env = current_library ? *current_library : top_level;
    return env.scope.count(spelling) > 0;
  }

  // Active concurrent fibers
  std::vector<Fiber *> active_fibers;

  // Fibers an EMBEDDER owns and drives itself. They are not the
  // scheduler's to step -- so they must not go in active_fibers -- but
  // they are live across scheduler turns and hold frames, so the
  // collector has to see them.
  //
  // This is the hole that crashed a nested future/touch: main.cpp and
  // vx_wasm.cpp each build a top-level Fiber on the C++ stack, step it,
  // and on a suspend drive step_all_active_fibers and resume it. Between
  // those two calls step_fiber's guard has already restored current_fiber
  // and cleared parent_fiber, so the fiber was Suspended, not current, and
  // not active: reachable from nothing. The scheduler allocated, and its
  // frame-0 closure was collected out from under it.
  std::vector<Fiber *> pinned_fibers;

  // RAII, because the requirement is "for as long as the embedder holds
  // it" and that is a scope.
  struct FiberPin {
    VM &vm;
    Fiber *f;
    FiberPin(VM &v, Fiber &fib) : vm(v), f(&fib) { vm.pinned_fibers.push_back(f); }
    ~FiberPin() {
      auto &v = vm.pinned_fibers;
      for (size_t i = 0; i < v.size(); ++i)
        if (v[i] == f) { v[i] = v.back(); v.pop_back(); break; }
    }
    FiberPin(const FiberPin &) = delete;
    FiberPin &operator=(const FiberPin &) = delete;
  };
  Fiber *current_fiber;

  // The ObjSubr currently executing — NativeSubrFn's signature (VM&,
  // argc, args) doesn't otherwise give a subr body any way to know which
  // ObjSubr instance it's being invoked as. Needed for escape
  // continuations: every call/cc invocation creates its own otherwise-
  // identical escape-procedure ObjSubr, distinguished only by identity,
  // and the shared body needs to read that identity back out to know
  // which continuation it represents. Set/restored around every subr
  // call in run_dispatch (both OP_CALL and OP_TAIL_CALL) and by
  // call_subr below, for the many native subrs (map, for-each, filter,
  // apply, with-output-to-file, ...) that invoke another subr's fn
  // directly rather than going through the bytecode dispatch loop.
  ObjSubr *current_subr = nullptr;

  // Invokes a native subr with current_subr correctly set for the
  // duration — see the field comment above for why this matters
  // (escape continuations identify themselves via current_subr).
  // Centralizes the save/set/restore dance so it can't be forgotten at
  // one of the many direct-invocation call sites.
  inline Value call_subr(ObjSubr *subr, uint32_t argc, Value *args) {
    ObjSubr *prev_subr = current_subr;
    current_subr = subr;
    Value res = subr->fn(*this, argc, args);
    current_subr = prev_subr;
    return res;
  }

  // Ephemeral GC roots -- STORED ON THE HEAP (see Heap::temp_roots), so
  // that an allocator's guard can push and pop them without a call. These
  // forwarders exist so that no caller had to change.
  //
  // Temp roots are RAW POINTERS INTO C++ STACK FRAMES, so anything that
  // unwinds the C++ stack without running the matching pop_temp_root
  // leaves the collector holding addresses of dead locals. C++ exception
  // unwinding does exactly that: a (raise ...) crossing run_dispatch skips
  // every pop between the throw and the catch.
  //
  // So every site that catches an escape and puts the fiber back together
  // must put these back too -- and must TRUNCATE BEFORE ROOTING anything
  // of its own, or the truncation discards the root it just took.
  inline void push_temp_root(Value *v) { heap.push_temp_root(v); }
  inline void pop_temp_root() { heap.pop_temp_root(); }
  inline void truncate_temp_roots(size_t n) { heap.truncate_temp_roots(n); }
  inline void push_temp_obj_root(Obj **o) { heap.push_temp_obj_root(o); }
  inline void pop_temp_obj_root() { heap.pop_temp_obj_root(); }
  inline void truncate_temp_obj_roots(size_t n) { heap.truncate_temp_obj_roots(n); }

  // The value(s) currently mid-raise — see RaiseEscape's comment.
  // `raise` pushes before throwing; whichever %guard catch (or the
  // top-level, for an uncaught raise) is next to see this RaiseEscape
  // pops exactly one entry. A stack rather than a single Value because
  // raises can nest (an unwind-protect cleanup running during an outer
  // raise's unwind can itself raise) — LIFO matches how nested C++
  // exception propagation already unwinds. mark_roots walks it directly.
  std::vector<Value> in_flight_raises;

  // 2D Property table for (put sym prop val) and (get sym prop)
  std::map<std::pair<std::string, std::string>, Value> property_table;

  // I/O Ports — current_in_port/current_out_port are what read/write/
  // display/etc. use when not given an explicit port argument. They
  // default to stdin_port/stdout_port and get temporarily rebound by
  // things like with-output-to-file for the extent of a call.
  Value stdin_port = Value::unspecified();
  Value stdout_port = Value::unspecified();
  Value current_in_port = Value::unspecified();
  Value current_out_port = Value::unspecified();
  Value current_params = Value::nil();   // parameter bindings outside any fiber

  // The tag of every record type's own record. A record type is a record
  // (its descriptor) whose fields are its name, the procedure that calls
  // an instance, and the one that gives an instance's printed form (#f
  // for none); see %make-record-type. A descriptor is a record rather
  // than a list for the reason records are a heap type at all: nothing
  // outside the VM can take it apart.
  Value record_type_tag = Value::unspecified();
  static constexpr size_t RECORD_TYPE_APPLY = 1, RECORD_TYPE_WRITE = 2;
  // How deep the printer is in write procedures, so that one which prints
  // its own record cannot recurse forever.
  mutable int write_hook_depth = 0;
  // Set while display formats a value: strings and characters anywhere
  // in it print as their contents, and machine numbers without suffix
  // (R7RS: as if by write-string and write-char). Cleared while a write
  // procedure runs, since that is code of its own, which may call write.
  mutable bool display_mode = false;
  // Datum labels for the value being written, as R7RS write has them: a
  // compound object reached again while it is still being printed (a
  // cycle) is #n= where it is first printed and #n# after. -1 marks one
  // not yet numbered; null, no cycles. See format_value.
  mutable std::unordered_map<const Obj *, long> *print_labels = nullptr;
  mutable long next_print_label = 0;

  // Field i of v's record type, or #f if v is no record or its type has
  // no descriptor.
  inline Value record_type_slot(Value v, size_t i) const {
    if (!Heap::is_record(v)) return Value::boolean_false();
    Value t = v.as_ptr<ObjRecord>()->tag;
    if (!Heap::is_record(t)) return Value::boolean_false();
    ObjRecord *d = t.as_ptr<ObjRecord>();
    return d->tag == record_type_tag ? d->fields[i] : Value::boolean_false();
  }
  inline bool is_applicable_record(Value v) const {
    return !record_type_slot(v, RECORD_TYPE_APPLY).is_false() || is_generic_operator(v);
  }

  // An applicable record as the callee of a call on f: its type's apply
  // procedure takes its place, with the record itself as the first
  // argument, so (s x) is (apply-proc s x). The window grows by one slot.
  // False, with the fiber in error, if the window is already full.
  // The type of every generic operator (make-generic-operator), made by
  // the VM: a record of it holds the operator's name, the procedure for
  // arguments that are all built-in numbers, and the one for the rest.
  Value generic_operator_type = Value::unspecified();
  static constexpr size_t GENERIC_NAME = 0, GENERIC_FAST = 1, GENERIC_FALLBACK = 2;
  inline bool is_generic_operator(Value v) const {
    return Heap::is_record(v) && v.as_ptr<ObjRecord>()->tag == generic_operator_type;
  }

  // What a call of callee, with these arguments, really calls, when callee
  // is a record: a generic operator's fast procedure if every argument is
  // a built-in number (and it has one), else its fallback, either taking
  // the same arguments; or an applicable record's :apply procedure, which
  // takes the record first (with_self). #f for any other record.
  Value record_callable(Value callee, uint32_t argc, const Value *args, bool &with_self) const;

  // A record as the callee of a call on f, the callee being f.top(argc):
  // what it really calls takes its place, with the record inserted as the
  // first argument when record_callable says so. Answers the call's new
  // argument count, argc itself if nothing changed, or -1 with the fiber
  // in error. Out of line and cold, and by value: argc and callee stay in
  // registers in the dispatch loop, where even a reference to them, or a
  // jump back, cost every call several percent.
  __attribute__((noinline, cold)) int spread_applicable_record(Fiber &f, uint8_t argc);

  // The fiber's own binding when it has one, the VM's otherwise. Every
  // reader of "the current port" must come through these two, or it will
  // see one fiber's redirection from inside another.
  inline Value effective_out_port() const {
    if (current_fiber && !current_fiber->out_port.is_unspecified())
      return current_fiber->out_port;
    return current_out_port;
  }
  inline Value effective_in_port() const {
    if (current_fiber && !current_fiber->in_port.is_unspecified())
      return current_fiber->in_port;
    return current_in_port;
  }
  // Rebinding follows the same rule: inside a fiber it is the fiber's, so
  // it cannot outlive it or be seen by a sibling.
  inline void set_out_port(Value p) {
    if (current_fiber) current_fiber->out_port = p; else current_out_port = p;
  }
  inline void set_in_port(Value p) {
    if (current_fiber) current_fiber->in_port = p; else current_in_port = p;
  }
  // Parameter bindings follow the ports' rule exactly.
  inline Value effective_params() const {
    if (current_fiber && !current_fiber->params.is_unspecified()) return current_fiber->params;
    return current_params;
  }
  inline void set_params(Value p) {
    if (current_fiber) current_fiber->params = p; else current_params = p;
  }

  inline std::ostream &out_stream() const {
    return *effective_out_port().as_ptr<ObjPort>()->out;
  }
  inline std::istream &in_stream() const {
    return *effective_in_port().as_ptr<ObjPort>()->in;
  }

  // Hook for error diagnostics
  std::string last_error;

  // Symbol ids the COMPILER needs constantly while desugaring — `let`
  // appears eight times in vx_compiler.h, `if` eight, `quote` six.
  // Interning each on every use meant building a std::string and hashing
  // it, per desugar, forever.
  //
  // They live on the VM rather than the Compiler for two reasons. The
  // symbol table is the VM's, so this is where they belong; and a
  // Compiler is constructed for EVERY nested lambda
  // (`Compiler fn_compiler(vm, this)`), so caching there would re-intern
  // twenty names per function compiled instead of once per VM.
  //
  // No post-init needed: symbol_table is a member, so it is already
  // constructed when the constructor body runs — init_primitives() below
  // interns hundreds of names from exactly here.
  struct WellKnown {
    uint32_t s_if, s_let, s_letrec, s_lambda, s_begin, s_quote, s_cond,
             s_else, s_set, s_list, s_append, s_not, s_memv, s_loop,
             s_raise, s_void, s_arrow, s_guard_impl, s_list_to_vector,
             s_call_with_values;
  } sym;

  // lib/prelude.scm is evaluated at the end of init_primitives unless this
  // is false. --no-prelude sets it, which yields the bare kernel: compiler
  // special forms and C++ primitives only. Useful for measuring what the
  // prelude costs at startup, and for catching a kernel that has quietly
  // grown a dependency on something defined in Scheme above it.
  bool prelude_enabled = true;

  // Library sources supplied at RUNTIME, consulted by `load` ahead of the
  // copies compiled into the binary. This exists for watch-mode editing in
  // the browser: lib/*.scm is embedded at build time, so until now a change
  // to a library was invisible there until a rebuild — which bit us once
  // already, when `if` in the kernel language worked natively and did not
  // exist in the page. With an override registered from the served file,
  // saving in an editor is enough.
  //
  // Keyed by BASENAME, matching how embedded_lib_source resolves.
  std::unordered_map<std::string, std::string> lib_overrides;

  explicit VM(bool with_prelude = true) : current_fiber(nullptr) {
    prelude_enabled = with_prelude;
    heap.set_vm(this);
    sym = WellKnown{
        intern("if"),      intern("let"),    intern("letrec"),
        intern("lambda"),  intern("begin"),  intern("quote"),
        intern("cond"),    intern("else"),   intern("set!"),
        intern("list"),    intern("append"), intern("not"),
        intern("memv"),    intern("loop"),   intern("raise"),
        intern("void"),    intern("=>"),     intern("%guard"),
        intern("list->vector"), intern("call-with-values")};
    stdin_port = heap.make_std_port(true, &std::cin, nullptr);
    stdout_port = heap.make_std_port(false, nullptr, &std::cout);
    current_in_port = stdin_port;
    current_out_port = stdout_port;
    init_primitives();
  }

  ~VM() {
    for (Fiber *f : active_fibers) delete f;
    active_fibers.clear();
  }

  // Under --gc-poison, name a frame whose closure the collector took.
  // Without it the failure is a null dereference in run_dispatch's
  // prologue reading frame->closure->chunk, which says what broke and
  // nothing about who was holding it.
  inline bool report_poisoned_frame(Fiber &f, const char *where) {
    if (!heap.is_gc_poison()) return false;
    for (size_t i = 0; i < f.frames.size(); ++i) {
      Obj *c = reinterpret_cast<Obj *>(f.frames[i].closure);
      if (!c) continue;
      std::string p = heap.poison_of(c);
      if (!p.empty()) {
        // Read the state BEFORE setting Error, or the report describes
        // this function rather than the fiber.
        const int prior_state = static_cast<int>(f.state);
        f.state = Fiber::State::Error;
        bool in_active = false;
        for (Fiber *a : active_fibers) if (a == &f) { in_active = true; break; }
        bool is_current = (current_fiber == &f);
        bool in_chain = false;
        for (Fiber *c = current_fiber; c; c = c->parent_fiber)
          if (c == &f) { in_chain = true; break; }
        f.error_message = std::string("[VM Error] ") + where + ": fiber born at " +
            f.origin() + ", frame " +
            std::to_string(i) + " of " + std::to_string(f.frames.size()) +
            " holds " + p +
            " | fiber in_active=" + (in_active ? "yes" : "NO") +
            " is_current=" + (is_current ? "yes" : "no") +
            " in_current_chain=" + (in_chain ? "yes" : "NO") +
            " state=" + std::to_string(prior_state) +
            " backing_future=" + (Heap::is_future(f.backing_future) ? "yes" : "no");
        return true;
      }
    }
    return false;
  }

  // Check, at every collection under --gc-poison, the invariant two very
  // different things depend on: is_dispatching claims the
  // current_fiber -> parent_fiber chain IS the set of fibers presently
  // Running, and mark_roots reaches a fiber only through that chain or
  // active_fibers. A Running fiber in neither is both unreachable to the
  // collector AND invisible to the guard that stops the scheduler
  // re-entering a live dispatch, so it is one bug wearing two hats.
  void check_running_fibers_rooted();

  void mark_roots(Heap &h);
  inline void collect_garbage() { heap.collect_garbage(); }

  // Runs `closure` to completion on the *current* fiber, pushing its frame
  // directly onto vm.current_fiber's own stack/frames rather than spinning
  // up an isolated Fiber for the call. That's only safe because Fiber's
  // stack/frames now guarantee pointer stability across growth (SlabStack
  // + deque, see vx_vm.h) — nothing pushed by this nested call can
  // invalidate anything the caller (or anything further down the call
  // chain) is holding a pointer into.
  //
  // The payoff beyond avoiding an allocation per call: an error inside
  // the closure sets Fiber::State::Error directly on the one shared
  // fiber object the outer dispatch loop is already checking after every
  // subr call — no separate propagation step, so it can't be forgotten
  // (as it previously was: this call used to run on its own throwaway
  // Fiber, whose error state nothing ever copied back to the caller).
  //
  // Not every call_closure invocation has a fiber to piggyback on, though:
  // defmacro expansion happens inside the compiler (vx_compiler.h), which
  // runs from main.cpp's compile_top_level *before* that top-level form's
  // fiber is ever made current. That path falls back to the old
  // isolated-Fiber behavior — rare (compile-time only, not a hot path),
  // so the extra allocation there doesn't matter.
  Value call_closure(ObjClosure *closure, const std::vector<Value> &args) {
    if (closure->is_variadic) {
      if (args.size() < closure->arity) {
        last_error = "Variadic closure: expected at least " + std::to_string(closure->arity) + " args";
        if (current_fiber) {
          current_fiber->state = Fiber::State::Error;
          current_fiber->error_message = "[VM Error] " + last_error;
        }
        return Value::unspecified();
      }
    } else if (args.size() != closure->arity) {
      last_error = "Closure: expected " + std::to_string(closure->arity) + " args, got " + std::to_string(args.size());
      if (current_fiber) {
        current_fiber->state = Fiber::State::Error;
        current_fiber->error_message = "[VM Error] " + last_error;
      }
      return Value::unspecified();
    }

    // call_closure is a synchronous "run to completion" call with no
    // resume protocol, so anything other than a clean Completed (an
    // explicit (yield) escaping the call, or the instruction budget
    // running out mid-call — e.g. genuine infinite non-tail recursion)
    // is unrecoverable here. That matters more than it did before: this
    // now runs on the caller's own long-lived fiber rather than a
    // throwaway one, so failing to treat it as an error would leave
    // however many frames got pushed permanently stuck on that fiber
    // instead of being discarded with it.
    if (current_fiber) {
      Fiber &f = *current_fiber;
      size_t base_depth = f.frames.size();
      push_closure_frame(f, closure, args);
      // UNBOUNDED, no deadline: this is a synchronous run-to-completion
      // call — nothing else interleaves, so an instruction ceiling here
      // is pure liability (we bumped it once already when boyer.scm
      // legitimately outgrew it). Genuine non-termination is the
      // program's bug, exactly as it would be in any interpreter.
      StepResult res = run_dispatch(f, UNBOUNDED, base_depth);
      if (res != StepResult::Completed || f.state == Fiber::State::Error) {
        if (f.state != Fiber::State::Error) {
          f.state = Fiber::State::Error;
          f.error_message = "[VM Error] call_closure: computation did not "
                            "complete (exceeded instruction budget or "
                            "yielded mid-call)";
        }
        last_error = f.error_message;
        return Value::unspecified();
      }
      return f.result;
    }

    // No active fiber (e.g. compile-time defmacro expansion) — nothing to
    // piggyback on, so fall back to a throwaway one, same as before.
    Fiber scratch(__FILE__, __LINE__);
    push_closure_frame(scratch, closure, args);
    StepResult res = step_fiber(scratch, 100000000);
    if (res != StepResult::Completed || scratch.state == Fiber::State::Error) {
      if (scratch.error_message.empty()) {
        scratch.error_message = "[VM Error] call_closure: computation did not "
                                "complete (exceeded instruction budget or "
                                "yielded mid-call)";
      }
      last_error = scratch.error_message;
      return Value::unspecified();
    }
    return scratch.result;
  }

  // A keyword, a map or a vector applied as a procedure:
  //   (:k m [default])   m's value at :k; default (else #f) if m is no map
  //   (m k [default])    m's value at k
  //   (v i [default])    v's element i; default (else #f) out of range
  // The CALL and TAILCALL instructions and call_value all apply them here,
  // so the rule has one home. The caller checks argc >= 1.
  static bool is_accessor(Value v) {
    return v.is_keyword() || Heap::is_map(v) || Heap::is_vector(v);
  }

  static const char *accessor_kind(Value v) {
    return v.is_keyword() ? "Keyword" : Heap::is_map(v) ? "Map" : "Vector";
  }

  static Value apply_accessor(Value callee, uint32_t argc, const Value *args) {
    Value def_val = argc > 1 ? args[1] : map_missing();
    if (callee.is_keyword()) {
      return Heap::is_map(args[0]) ? args[0].as_ptr<ObjMap>()->get(callee, def_val) : def_val;
    }
    if (Heap::is_map(callee)) {
      return callee.as_ptr<ObjMap>()->get(args[0], def_val);
    }
    // A vector is a table from exact integers: an index in range gives its
    // element, and anything else the default, as a key missing from a map
    // does. So ([10 20 30] 1.0) is the default, since 1.0 is no exact
    // integer (vector-ref refuses it); a bignum is never in range.
    ObjVector *v = callee.as_ptr<ObjVector>();
    if (args[0].is_int()) {
      int64_t ix = args[0].as_int();
      if (ix >= 0 && ix < static_cast<int64_t>(v->size)) return v->get(static_cast<uint32_t>(ix));
    }
    return def_val;
  }

  // Applies anything that the CALL instruction applies: a closure, a subr,
  // or an accessor (above). The higher-order subrs (apply, map, for-each,
  // filter, the vector and string ones, call-with-values) call through
  // here. Each used to test for a subr and a closure only, so (map :k ms)
  // gave a list of () where (:k m) works, and a non-procedure gave a
  // silent nil. Now an accessor works and a non-procedure is an error.
  Value call_value(Value fn, uint32_t argc, Value *args) {
    if (Heap::is_closure(fn)) {
      return call_closure(fn.as_ptr<ObjClosure>(), std::vector<Value>(args, args + argc));
    }
    std::string error;
    if (Heap::is_subr(fn)) {
      ObjSubr *subr = fn.as_ptr<ObjSubr>();
      if (argc >= subr->min_args && argc <= subr->max_args) return call_subr(subr, argc, args);
      error = std::string(subr->name) + ": wrong number of arguments";
    } else if (is_accessor(fn)) {
      if (argc >= 1) return apply_accessor(fn, argc, args);
      error = std::string(accessor_kind(fn)) + " procedure requires at least 1 argument";
    } else if (is_applicable_record(fn)) {
      // As the CALL instruction does. All of these are rooted by our caller.
      bool with_self = false;
      Value proc = record_callable(fn, argc, args, with_self);
      if (!with_self) return call_value(proc, argc, args);
      std::vector<Value> args_with_self;
      args_with_self.reserve(argc + 1);
      args_with_self.push_back(fn);
      args_with_self.insert(args_with_self.end(), args, args + argc);
      return call_value(proc, argc + 1, args_with_self.data());
    } else {
      error = "Attempted to call non-procedure: " + format_value(fn);
    }
    last_error = error;
    if (current_fiber) {
      current_fiber->state = Fiber::State::Error;
      current_fiber->error_message = "[VM Error] " + error;
    }
    return Value::unspecified();
  }

private:
  // Pushes closure + args (handling the variadic rest-list) onto f and
  // opens its call frame — the part call_closure's two paths share.
  void push_closure_frame(Fiber &f, ObjClosure *closure, const std::vector<Value> &args) {
    f.push(Value::from_ptr(closure));
    if (closure->is_variadic) {
      // EVERY argument goes on the stack first, including the surplus,
      // and the rest list is folded from there rather than from `args`.
      //
      // `args` is an unrooted std::vector<Value>: mark_roots cannot see
      // into it, and heap.cons below allocates, so reading an element
      // across one of those conses can read an object the collection just
      // freed. `rest_list` was rooted and the ELEMENTS were not, so the
      // list came back the right length holding unrelated values -- a
      // variadic procedure's rest arg arriving as somebody else's data.
      //
      // The fiber stack is a root (mark_fiber walks it), so parking them
      // there first is the fix, and it costs no allocation: the surplus
      // slots are dropped again below and the list takes their place.
      for (size_t i = 0; i < args.size(); ++i) f.push(args[i]);
      const size_t top = f.stack.size();      // one past the last argument
      Value rest_list = Value::nil();
      push_temp_root(&rest_list);
      for (size_t i = args.size(); i > closure->arity; --i) {
        rest_list = heap.cons(f.stack[top - args.size() + i - 1], rest_list);
      }
      // The root is dropped AFTER the value is installed, not before.
      // Dropping it here and pushing afterwards leaves the list reachable
      // from nothing across the resize -- which is the same mistake this
      // whole function was fixed for once already, made again three lines
      // lower down. Install, then release.
      f.stack.resize(top - args.size() + closure->arity);
      f.push(rest_list);
      pop_temp_root();
    } else {
      for (Value a : args) f.push(a);
    }
    size_t actual_argc = closure->is_variadic ? (closure->arity + 1) : args.size();
    size_t stack_base = f.stack.size() - actual_argc - 1;
    size_t frame_slots = std::max<size_t>(actual_argc + 1, closure->max_locals);
    f.stack.resize(stack_base + frame_slots, Value::unspecified());
    f.frames.push_back({closure, closure->chunk->code.data(), stack_base});
  }

public:

  // Symbol Interning
  inline uint32_t intern(const std::string &name) {
    auto it = symbol_table.find(name);
    if (it != symbol_table.end()) return it->second;
    uint32_t id = static_cast<uint32_t>(symbol_names.size());
    symbol_names.push_back(name);
    symbol_table[name] = id;
    return id;
  }

  inline const std::string &get_symbol_name(uint32_t id) const {
    assert(id < symbol_names.size() && "Invalid symbol ID");
    return symbol_names[id];
  }

  // Fiber Execution
  //
  // The scheduling model is cooperative, full stop: a fiber runs until
  // its own (yield), completion, or error. That's the invariant Scheme
  // code is entitled to reason with — "nothing else touches shared state
  // between my yields" — and it's what makes this a language without
  // locks: in a cooperative model, the yield points ARE the lock
  // boundaries. Anything that cuts a fiber off at a boundary it didn't
  // choose is preemption, and preemption is reported honestly as
  // StepResult::Preempted, never disguised as a yield. Two opt-in
  // mechanisms can preempt:
  //   - max_instructions: an explicit instruction cap, for debugger-style
  //     "step exactly N and inspect" use on a single fiber. Never a
  //     scheduling device — no sibling fiber runs during such stepping.
  //   - deadline: a wall-clock backstop for embedders that cannot afford
  //     to block (the browser's rAF loop). Overrun is a reported error
  //     condition ("this fiber didn't yield — that's a bug"), not a mode.
  enum class StepResult {
    Completed,
    Yielded,    // the fiber executed OP_YIELD — the only voluntary suspension
    Preempted,  // cut off without asking: instruction cap or deadline hit
    Error
  };

  // "No limit" sentinels. UNBOUNDED makes the instruction-count exit
  // unreachable; NO_DEADLINE short-circuits the clock check entirely.
  static constexpr size_t UNBOUNDED = SIZE_MAX;
  static constexpr std::chrono::steady_clock::time_point NO_DEADLINE =
      std::chrono::steady_clock::time_point::max();

  // The wall-clock budget an embedder allows ONE top-level evaluation, in
  // milliseconds, and a live override a running program may set for its
  // own expensive stretch. Only the browser sets a budget at all; a native
  // run has no deadline and both of these are inert there.
  //
  // The override REPLACES an existing deadline and never creates one, so
  // (eval-budget-ms! 10000) cannot impose a limit on a native run that had
  // none — it would be a surprising way for a portable program to acquire
  // a timeout it never had. See init_primitives for the Scheme side.
  double eval_budget_ms = 750.0;
  std::chrono::steady_clock::time_point deadline_override = NO_DEADLINE;

  StepResult step_fiber(Fiber &f, size_t max_instructions = UNBOUNDED,
                        std::chrono::steady_clock::time_point deadline = NO_DEADLINE);

  // Pops and runs f's pending unwind-protect cleanups, innermost first,
  // down to (not including) index down_to. Used on the involuntary exit
  // paths: a fiber entering Error state (step_fiber), and an escape
  // continuation unwinding out of protected extents (call/cc's catch
  // runs the winders the discarded frames left behind; step_fiber runs
  // them for an out-of-extent escape leaving the fiber entirely).
  // Normal exits don't come here — the compiled OP_POP_WINDER sequence
  // runs the cleanup inline. A cleanup that itself escapes or errors
  // abandons the remaining winders (CL's unwind-protect permits the
  // same); an erroring cleanup does not clobber the original error.
  void run_pending_winders(Fiber &f, size_t down_to);

  // Steps every active fiber, each to its own yield/completion/error —
  // except under the shared wall-clock budget, computed once up front:
  // one absolute deadline for the whole call is what actually protects
  // a frame budget (per-fiber slices would just divide the overrun).
  // Returns how many fibers were preempted by the deadline this call, so
  // embedders can surface "a fiber isn't yielding" instead of hiding it.
  //
  // Atomicity is preserved even for a misbehaving fiber: if the deadline
  // cuts one off mid-flight, that fiber is remembered (preempted_fiber)
  // and resumed EXCLUSIVELY on subsequent calls — no sibling steps until
  // it reaches its own yield. A genuinely non-yielding fiber therefore
  // starves its siblings, exactly as it would block forever in the
  // browser's own event loop; the embedder stays responsive and the
  // preempted-count says why. No fiber ever observes another fiber's
  // effects at a non-yield boundary.
  // `exclude`, when set, is skipped entirely. Used by a nested touch: that
  // fiber is mid-dispatch further up the C++ stack, so stepping it again
  // from here would re-enter it recursively.
  size_t step_all_active_fibers(
      size_t instructions_per_fiber = UNBOUNDED,
      std::chrono::milliseconds wall_clock_budget = std::chrono::milliseconds::max(),
      Fiber *exclude = nullptr);

  // Settle the future a finishing fiber was computing, and sever the
  // future's pointer to it. MUST be called immediately before deleting any
  // fiber the scheduler reaps: ObjFuture holds a raw Fiber*, so without
  // this the future is left pointing at freed memory and the next touch
  // reads it (heap-use-after-free, reachable from three lines of Scheme).
  inline void settle_backing_future(Fiber *f) {
    if (!f || !Heap::is_future(f->backing_future)) return;
    ObjFuture *fut = f->backing_future.as_ptr<ObjFuture>();
    // Everything below WRITES into fut. If the future was collected while
    // this fiber still pointed at it, those writes land on freed memory.
    if (heap.warn_if_dead(reinterpret_cast<const Obj *>(fut),
                          "settle_backing_future")) return;
    if (!fut->is_completed) {
      fut->is_completed = true;
      if (f->state == Fiber::State::Error) {
        fut->is_error = true;
        fut->result = heap.make_string(
            f->error_message.empty() ? "future failed" : f->error_message);
      } else {
        fut->result = f->result;
      }
    }
    fut->fiber = nullptr;   // the invariant: never stale
    f->backing_future = Value::nil();
  }

  // Misuse of these primitives RAISES rather than setting Fiber::State::Error,
  // so `guard` can catch it in place. MANUAL §6 has since decided the
  // OPPOSITE convergence — a contract violation is a bug, uncatchable in
  // place, observed at a fiber boundary via touch — so these sites are
  // slated to converge DOWNWARD onto the fiber-state path, not the other
  // way around. Until that lands, a new contract check should use
  // numeric_contract below (or the car-style fiber-state block), not this.
  [[noreturn]] inline void raise_contract(const std::string &msg) {
    Value m = heap.make_string(msg);
    push_temp_root(&m);
    Value err = heap.make_error_object(m, {});
    pop_temp_root();
    in_flight_raises.push_back(err);
    throw RaiseEscape(msg);
  }

  inline ObjBytes *require_bytes(Value v, const char *who) {
    if (Heap::is_bytes(v)) return v.as_ptr<ObjBytes>();
    raise_contract(std::string(who) +
        ": contract violation, expected a byte buffer, got " + format_value(v));
  }

  inline ObjView *require_view(Value v, const char *who) {
    if (Heap::is_view(v)) return v.as_ptr<ObjView>();
    raise_contract(std::string(who) +
        ": contract violation, expected a view, got " + format_value(v));
  }

  // The fiber-state contract path (per §6: converge downward), phrased so
  // a subr can write `return contract_violation(who, ...)` and let the
  // dispatch loop notice before the unspecified ever lands on the stack.
  inline Value contract_violation(const char *who, const std::string &complaint) {
    if (current_fiber) {
      current_fiber->state = Fiber::State::Error;
      current_fiber->error_message = std::string("[VM Error] ") + who +
          ": contract violation, " + complaint;
    }
    return Value::unspecified();
  }

  // A non-number reaching arithmetic. Before this existed, as_real()'s
  // fall-through turned it into 0.0 — so a typo'd variable gave a
  // plausible number, and (< 'typo x) a plausible boolean.
  inline Value numeric_contract(const char *who, Value got) {
    return contract_violation(who, "expected a number, got " + format_value(got) + machine_advice(got));
  }

  // For a machine number (7u, -3i32, 1.5f) that reached a procedure taking
  // only the exact and inexact numbers: which type it is and how to
  // convert it, appended to the complaint. Empty for anything else.
  std::string machine_advice(Value got, bool want_integer = false) const {
    if (got.is_f32()) return want_integer ? ", an f32; (exact x) converts it" : ", an f32; (f64 x) converts it";
    if (got.is_u32()) return ", a u32; (exact x) converts it";
    if (got.is_i32()) return ", an i32; (exact x) converts it";
    if (got.is_m31()) return ", an element of m31; (exact x) gives its representative";
    return "";
  }

  // How to drop the host-side object a handle names. Installed by the
  // embedder — the wasm layer wires this to its JS table; a native CLI
  // has no host objects, so the default no-op is correct there rather
  // than merely harmless. Keeps the VM free of any emscripten dependency.
  std::function<void(uint32_t)> host_handle_releaser;

  inline void release_host_handle(uint32_t id) {
    if (host_handle_releaser) host_handle_releaser(id);
  }

  // Messages from fibers that DIED while the scheduler was stepping them.
  // Without this they were silently discarded: step_all_active_fibers
  // reaps an errored fiber exactly like a completed one, so a fiber that
  // blew up inside a frame simply vanished — no output, no trace, nothing
  // to search for. That cost a full debugging round trip on the first real
  // GPU page. The embedder drains this and reports.
  std::vector<std::string> fiber_errors;

  // How many times a fiber has reached (yield). This — not the browser's
  // frame rate — is how often a render loop actually completed a pass.
  // requestAnimationFrame fires at 60Hz whether the program got anywhere or
  // not, so an FPS reading says only that the browser is painting.
  size_t total_yields = 0;

  // Futures awaiting something outside the VM, keyed by the token handed
  // to whoever will settle them.
  //
  // This table is a GC ROOT, and that is the whole reason it exists rather
  // than passing an ObjFuture* out to JS. Between starting an async call
  // and its callback firing, Scheme may well drop every reference to the
  // future — nothing has touched it yet, so nothing holds it — at which
  // point the collector reclaims it and the callback settles into freed
  // memory. Exactly the use-after-free fixed in the touch rewrite,
  // arriving from the opposite direction. Registration roots it; settling
  // or clearing un-roots it.
  std::unordered_map<uint32_t, Value> pending_externals;
  uint32_t next_external_token = 1;

  // Touching a failed future RAISES rather than killing the fiber, so a
  // rejected promise — a GPU device that never arrived, a shader that
  // failed to compile — is caught by an ordinary (guard ...) like any
  // other condition. Setting Fiber::State::Error instead would make GPU
  // failures the one category of error Scheme code cannot handle, which
  // is precisely backwards for the thing most likely to fail.
  [[noreturn]] inline void raise_failed_future(ObjFuture *fut) {
    Value msg = Heap::is_string(fut->result)
                    ? fut->result
                    : heap.make_string("awaited computation failed");
    Value err = heap.make_error_object(msg, {});
    in_flight_raises.push_back(err);
    throw RaiseEscape(Heap::is_string(msg)
                          ? std::string(msg.as_ptr<ObjString>()->view())
                          : "awaited computation failed");
  }

  // Hand back a token for something outside the VM to settle later.
  inline uint32_t register_external(Value future) {
    uint32_t token = next_external_token++;
    pending_externals[token] = future;
    return token;
  }

  // Settle a pending external future. An UNKNOWN TOKEN IS A QUIET NO-OP,
  // returning false: the callback outlives the thing it was going to
  // resolve all the time — page teardown, vxs_clear_fibers, a cancelled
  // request, a promise landing in a world that no longer has a waiter.
  // That is normal operation, not an error to report.
  inline bool settle_external(uint32_t token, Value result, bool is_error) {
    auto it = pending_externals.find(token);
    if (it == pending_externals.end()) return false;
    Value fut_val = it->second;
    pending_externals.erase(it);          // un-root it
    if (!Heap::is_future(fut_val)) return false;
    ObjFuture *fut = fut_val.as_ptr<ObjFuture>();
    if (fut->is_completed) return false;  // already settled; first wins
    fut->is_completed = true;
    fut->is_error = is_error;
    fut->result = result;
    return true;
  }

  // The deadline-preempted fiber owed an exclusive resume — see above.
  Fiber *preempted_fiber = nullptr;

  // Where the next scheduling round resumes. A round cut short by the
  // wall-clock budget must continue from where it stopped, not restart at
  // index 0 — otherwise the same prefix of active_fibers wins every frame
  // and every fiber past the cutoff is starved forever, however well it
  // yields. (Measured before this existed: with 2000 fibers against an 8ms
  // budget, fiber 0 ran on all 120 ticks and 1649 fibers ran zero times.)
  size_t round_cursor = 0;

  // Take a finished/dead fiber out of active_fibers, settle its future and
  // free it, locating it BY IDENTITY — this scheduler is re-entrant, so a
  // position recorded before a step means nothing after it. See the
  // definition in vx_vm.cpp for the crash this exists to prevent.
  void retire_fiber(Fiber *f, bool record_error);

  // True if f is on the current C++ dispatch stack (current_fiber and its
  // parent_fiber chain). Such a fiber must never be stepped or retired —
  // see the definition in vx_vm.cpp.
  bool is_dispatching(const Fiber *f) const;

  // Shared dispatch loop body. step_fiber calls this with stop_at_depth=0
  // (today's behavior: run until the fiber is genuinely done). call_closure
  // calls it directly with stop_at_depth set to the frame depth it started
  // at, so control returns to the C++ caller once the nested call's own
  // frame(s) unwind back past that point — without touching current_fiber/
  // parent_fiber bookkeeping, since it's already correctly set up by
  // whichever step_fiber invocation is further up the (real) call chain.
  //
  // The deadline is checked only in THIS loop, never inside a nested
  // call_closure dispatch (which always runs UNBOUNDED): call_closure is
  // a synchronous run-to-completion contract — a Preempted result there
  // would strand frames on the shared fiber (see call_closure's comment)
  // — and it also means native primitives (map, for-each, ...) remain
  // atomic units, which is the soundness property we're defending. The
  // cost is that the deadline is best-effort: a single huge primitive
  // call can overshoot it, and the check fires as soon as control
  // returns to the outer loop.
  StepResult run_dispatch(Fiber &f, size_t max_instructions, size_t stop_at_depth,
                          std::chrono::steady_clock::time_point deadline = NO_DEADLINE);

  // Global variables
  inline void def_global(const std::string &name, Value val) {
    globals[name] = val;
  }

  inline Value get_global(const std::string &name) const {
    auto it = globals.find(name);
    if (it != globals.end()) return it->second;
    return Value::unspecified();
  }

  // String formatting / printing
  std::string format_value(Value v) const;
  std::string format_datum(Value v) const;
  std::string format_compound(Value v) const;
  void find_cycles(Value v, std::unordered_map<const Obj *, long> &labels) const;
  bool is_compound(Value v) const;
  bool prints_by_hook(Value v) const;
  bool record_write_hook(Value v, Value &datum) const;
  void display_value(Value v, std::ostream &os) const;

private:
  void init_primitives();
};

// Small integers arrive as ints and everything else as doubles, so a
// primitive that wants a number has to ask which — the same two-line dance
// view-set! does.
//-----------------------------------------------------------------------------
// Numbers: fixnum, flonum, bignum
//-----------------------------------------------------------------------------
// The exact integers are fixnums and bignums, and the invariant is that an
// integer that fits a fixnum is one. These helpers are the only code that
// knows a bignum is a libtommath mp_int, besides ObjBignum itself, so that
// the library can be replaced (see third_party/libtommath/VENDORED.md).
//
// Value::is_number() and as_real() know nothing of the heap, so a primitive
// asks vxs_is_number() and reads vxs_as_num() instead.

inline bool vxs_is_bignum(Value v) { return Heap::is_bignum(v); }
inline bool vxs_is_exact_integer(Value v) { return v.is_int() || Heap::is_bignum(v); }
// Exact: an exact integer or a ratio. Every number is this or a flonum.
inline bool vxs_is_exact(Value v) { return v.is_int() || Heap::is_bignum(v) || Heap::is_ratio(v); }
// A number of the tower: exact or a flonum. The machine numbers (u32, i32,
// f32) are numbers to number? but not this, so a primitive that reads its
// arguments through the helpers below refuses them, saying how to convert.
inline bool vxs_is_number(Value v) { return v.is_immediate_number() || vxs_is_exact(v); }
inline const mp_int *vxs_mp(Value v) { return &v.as_ptr<ObjBignum>()->z; }

// libtommath reports failure as a return code: out of memory, or a request
// past its size limit. Neither can be answered with a value, and callers
// check sizes they can foresee (vxs_bignum_bits_ok) before computing.
[[noreturn]] void vxs_mp_failed(mp_err e);
inline void mp_ok(mp_err e) {
  if (e != MP_OKAY) [[unlikely]] vxs_mp_failed(e);
}

// A scratch mp_int, cleared when it goes out of scope.
struct MpTemp {
  mp_int z;
  MpTemp() { mp_ok(mp_init(&z)); }
  ~MpTemp() { mp_clear(&z); }
  MpTemp(const MpTemp &) = delete;
  MpTemp &operator=(const MpTemp &) = delete;
  mp_int *operator&() { return &z; }
};

// An exact integer as an mp_int to read: a bignum's own digits, or tmp
// set from a fixnum. Valid while v is live and tmp in scope.
inline const mp_int *vxs_as_mp(Value v, MpTemp &tmp) {
  if (Heap::is_bignum(v)) return vxs_mp(v);
  mp_set_i64(&tmp.z, v.as_int());
  return &tmp.z;
}

// The exact integer r: a fixnum where it fits, else a bignum that takes
// over r's digits. The one place a computed bignum is born, so the
// invariant lives here.
inline Value vxs_from_mp(VM &vm, mp_int *r) {
  if (mp_count_bits(r) <= 48) {
    int64_t i = mp_get_i64(r);
    if (Value::fits_fixnum(i)) return Value::from_int(i);
  }
  return vm.heap.make_bignum(r);
}

// An exact integer from an int64_t: a fixnum where it fits, else a bignum.
// Every primitive that computes an integer it has not range-checked
// returns through here or vxs_from_mp.
inline Value vxs_integer(VM &vm, int64_t i) {
  if (Value::fits_fixnum(i)) return Value::from_int(i);
  MpTemp t;
  mp_set_i64(&t.z, i);
  return vxs_from_mp(vm, &t.z);
}

// Bignum <-> double. Both round correctly (vx_vm.cpp): the double nearest
// the bignum, ties to even, and inf past the double range; and the exact
// value of a finite, integral double.
double vxs_bignum_to_double(const mp_int *z);
void vxs_double_to_mp(double d, mp_int *out);

// Text: digits of a bignum in radix 2..36, and an integer token of any
// size (an optional sign and digits only; false for anything else).
std::string vxs_bignum_to_string(const mp_int *z, int radix);
bool vxs_parse_integer(VM &vm, std::string_view text, int radix, Value &out);

// R7RS's number syntax, for the reader and string->number (see the
// definition). Unrepresentable: a number by the grammar, with no value vxs
// can hold (1e500, 1/0); why then says what is wrong. The reader makes it
// an error, string->number #f.
enum class NumberSyntax { None, Number, Unrepresentable };
NumberSyntax vxs_parse_number(VM &vm, std::string_view text, int radix, Value &out, std::string &why);

// Exact rationals. A ratio is num/den in lowest terms with den > 1; an
// exact integer is the ratio n/1. Like the integer helpers above, these
// are the only code outside ObjRatio that knows the parts are mp_ints.

// An exact number's numerator and denominator, to read: a ratio's own
// parts, or n and 1 set in the temporaries. Valid while v is live and the
// temporaries in scope.
inline void vxs_as_ratio(Value v, const mp_int *&num, const mp_int *&den, MpTemp &nt, MpTemp &dt) {
  if (Heap::is_ratio(v)) {
    const ObjRatio *r = v.as_ptr<ObjRatio>();
    num = &r->num;
    den = &r->den;
    return;
  }
  num = vxs_as_mp(v, nt);
  mp_set_u32(&dt.z, 1);
  den = &dt.z;
}

// num/den as an exact number, den != 0: reduced to lowest terms, the sign
// moved to the numerator, and an integer when den divides num. The one
// place a ratio is born, as vxs_from_mp is for a bignum. Takes over (and
// may change) num and den.
Value vxs_make_ratio(VM &vm, mp_int *num, mp_int *den);

// The double nearest num/den (den > 0), ties to even, including in the
// subnormal range: the division is carried far enough that one rounding
// gives the answer. inf past the double range.
double vxs_ratio_to_double(const mp_int *num, const mp_int *den);

// The exact value of a finite double: an integer, or a ratio whose
// denominator is a power of two.
Value vxs_double_to_exact(VM &vm, double d);

// "num/den" in radix 10: how the ahead-of-time compiler writes a ratio.
Value vxs_ratio_from_text(VM &vm, const char *text);

// Runs a compiled top-level form to its end, in a fiber of its own. When the
// form suspends, on (yield) or on touching a future not yet settled, this
// drives the scheduler and resumes it, and it reports a touch that nothing
// can ever settle rather than spinning. False on an error, with the message
// in err.
//
// The interpreter and an AOT-compiled binary both run their forms here.
// The binary used to step its fiber once and stop: a program that touched
// a future ended at the touch, silently, printing nothing more and exiting
// 0. testcases/test_backends.js found it.
std::string vxs_qualified_key(VM &vm, Value library, Value name, bool exported);
bool vxs_run_top_level(VM &vm, ObjClosure *closure, Value &result, std::string &err);

// A number as a double: inexact, and correctly rounded for a bignum or a
// ratio.
inline double vxs_as_num(Value v) {
  if (v.is_int()) return static_cast<double>(v.as_int());
  if (v.is_double()) return v.as_double();
  if (Heap::is_ratio(v)) {
    const ObjRatio *r = v.as_ptr<ObjRatio>();
    return vxs_ratio_to_double(&r->num, &r->den);
  }
  return vxs_bignum_to_double(vxs_mp(v));
}

// The sign of a number, exactly: -1, 0 or 1, and 0 for a NaN. A ratio's
// double can be 0.0 (1/2^2000 is), so a sign test must not go through
// vxs_as_num.
inline int vxs_sign(Value v) {
  if (v.is_int()) return (v.as_int() > 0) - (v.as_int() < 0);
  if (v.is_double()) return (v.as_double() > 0.0) - (v.as_double() < 0.0);
  const mp_int *z = Heap::is_ratio(v) ? &v.as_ptr<ObjRatio>()->num : vxs_mp(v);
  return mp_iszero(z) ? 0 : mp_isneg(z) ? -1 : 1;
}

// A fixnum that a C int holds. Arguments handed on as an int (to the
// WebGPU bridge, say) were safe when fixnums were 32-bit; a wider fixnum
// would be truncated without a word.
inline bool vxs_is_int32(Value v) {
  return v.is_int() && v.as_int() >= INT32_MIN && v.as_int() <= INT32_MAX;
}

// A contract violation reported the way car reports one — fiber error
// state, not raise_contract — so every violation behaves alike whichever
// procedure notices it. See MANUAL section 6 on the two mechanisms.
inline void vxs_fail(VM &vm, const std::string &msg) {
  if (vm.current_fiber) {
    vm.current_fiber->state = Fiber::State::Error;
    vm.current_fiber->error_message = "[VM Error] " + msg;
  }
}

// NUMERIC ARGUMENTS. A primitive that unboxes a number goes through one of
// the helpers below, never through as_real()/as_int() on a value it has not
// checked. Two reasons:
//
//   - A non-number must be a contract violation. as_real() used to fall
//     through to 0.0 and as_int() to 0, so (list-ref xs 'k) was the first
//     element and (canvas-fill-rect "x" ...) drew at the origin.
//   - These are the places that learn new representations. When bignums
//     and rationals pass is_number(), every primitive that reads its
//     numbers here handles them; one that unboxes by hand would see a
//     pointer.
//
// Three kinds: a REAL (any number), an INDEX (an exact integer, as R7RS
// says: (vector-ref v 1.0) is an error, and so is 1/2), and a COUNT (an
// index that is non-negative and below 2^32, so every cast a caller makes
// to long, size_t or uint32_t is exact). An index used to be any whole
// number, flonums included, because (/ 4 2) was 2.0; it is 2 now, and a
// whole flonum as an index was found only in tests of that rule.
//
// Each kind has two reporters, because a subr uses ONE error mechanism for
// all its contracts (MANUAL section 6): vxs_*_arg records the violation in
// the fiber and returns false, and the caller returns Value::unspecified();
// vxs_*_or_raise raises, for the subrs whose other contracts raise.
enum class NumArg { Real, Index, Count };

inline bool vxs_check_num(VM &vm, Value v, const char *who, NumArg kind,
                                 double &out, std::string &why) {
  if (!vxs_is_number(v)) {
    why = std::string(who) + ": contract violation, expected " +
          (kind == NumArg::Real ? "a number" : "an integer") + ", got " + vm.format_value(v) +
          vm.machine_advice(v, kind != NumArg::Real);
    return false;
  }
  out = vxs_as_num(v);
  if (kind == NumArg::Real) return true;
  if (!vxs_is_exact_integer(v)) {
    why = std::string(who) + ": expected an exact integer, got " + vm.format_value(v);
    return false;
  }
  if (kind == NumArg::Count && (out < 0.0 || out > 4294967295.0)) {
    why = std::string(who) + ": expected a non-negative integer below 2^32, got " +
          vm.format_value(v);
    return false;
  }
  return true;
}

inline bool vxs_num_arg(VM &vm, Value v, const char *who, NumArg kind, double &out) {
  std::string why;
  if (vxs_check_num(vm, v, who, kind, out, why)) return true;
  vxs_fail(vm, why);
  return false;
}

inline double vxs_num_or_raise(VM &vm, Value v, const char *who, NumArg kind) {
  std::string why;
  double out = 0.0;
  if (!vxs_check_num(vm, v, who, kind, out, why)) vm.raise_contract(why);
  return out;
}

inline bool vxs_real_arg(VM &vm, Value v, const char *who, double &out) {
  return vxs_num_arg(vm, v, who, NumArg::Real, out);
}
inline bool vxs_index_arg(VM &vm, Value v, const char *who, double &out) {
  return vxs_num_arg(vm, v, who, NumArg::Index, out);
}
inline bool vxs_count_arg(VM &vm, Value v, const char *who, double &out) {
  return vxs_num_arg(vm, v, who, NumArg::Count, out);
}
inline double vxs_real_or_raise(VM &vm, Value v, const char *who) {
  return vxs_num_or_raise(vm, v, who, NumArg::Real);
}
inline double vxs_count_or_raise(VM &vm, Value v, const char *who) {
  return vxs_num_or_raise(vm, v, who, NumArg::Count);
}

} // namespace vxs
