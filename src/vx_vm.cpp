#include "vx_vm.h"
#include "vx_reader.h"
#include "vx_compiler.h"
#include "vx_embedded_libs.h"
#include <algorithm>
#include <iomanip>
#include <fstream>
#include <sstream>
#include <climits>
#include <chrono>
#include <cerrno>
#include <charconv>
#include <cfloat>

namespace vxs {

// Helper to read 16-bit uint from bytecode
static inline uint16_t read_u16(const uint8_t *&ip) {
  uint16_t val = (static_cast<uint16_t>(ip[0]) << 8) | static_cast<uint16_t>(ip[1]);
  ip += 2;
  return val;
}

// Shortest decimal string that reads back to exactly `d`, per std::to_chars'
// floating-point contract (C++17, <charconv>) — the same "correctly
// rounded, minimal digits" problem Steele & White's Dragon4 solved,
// implemented in the standard library rather than by hand here. Strictly
// better than a fixed setprecision: no trailing noise digits, and no risk
// of printing too few digits to round-trip.
//
// The infinities and NaN print as R7RS writes them, +inf.0, -inf.0 and
// +nan.0, which read back; to_chars's inf and nan read as symbols.
static std::string format_double(double d) {
  if (std::isnan(d)) return "+nan.0";
  if (std::isinf(d)) return d > 0 ? "+inf.0" : "-inf.0";
  char buf[32];
  auto res = std::to_chars(buf, buf + sizeof(buf), d);
  std::string s(buf, res.ptr);
  if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
      !std::isnan(d) && !std::isinf(d)) {
    s += ".0";
  }
  return s;
}

// Helper to read 32-bit uint from bytecode
[[maybe_unused]] static inline uint32_t read_u32(const uint8_t *&ip) {
  uint32_t val = (static_cast<uint32_t>(ip[0]) << 24) |
                 (static_cast<uint32_t>(ip[1]) << 16) |
                 (static_cast<uint32_t>(ip[2]) << 8) |
                 static_cast<uint32_t>(ip[3]);
  ip += 4;
  return val;
}

// Format Value as S-expression string
// format_double's contract, for a float. to_chars is overloaded on the
// argument type, so passing a float asks for the shortest decimal that
// round-trips as a FLOAT — about seven digits rather than seventeen.
//
// That matters beyond brevity: printing an f32 through its f64 widening
// shows precision that is not there, and invites comparing host and
// device values digit by digit past the point where they can agree.
static std::string format_float(float x) {
  if (std::isnan(x)) return "+nan.0";
  if (std::isinf(x)) return x > 0 ? "+inf.0" : "-inf.0";
  char buf[32];
  auto res = std::to_chars(buf, buf + sizeof(buf), x);
  std::string s(buf, res.ptr);
  if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
      !std::isnan(x) && !std::isinf(x)) {
    s += ".0";
  }
  return s;
}

Value VM::record_callable(Value callee, uint32_t argc, const Value *args, bool &with_self) const {
  with_self = false;
  if (is_generic_operator(callee)) {
    const ObjRecord *g = callee.as_ptr<ObjRecord>();
    Value fast = g->fields[GENERIC_FAST];
    if (!fast.is_false()) {
      bool numbers = true;
      for (uint32_t i = 0; i < argc && numbers; ++i)
        numbers = vxs_is_number(args[i]) || args[i].has_machine_tag();
      if (numbers) return fast;
    }
    return g->fields[GENERIC_FALLBACK];
  }
  with_self = true;
  return record_type_slot(callee, RECORD_TYPE_APPLY);
}

int VM::spread_applicable_record(Fiber &f, uint8_t argc) {
  Value callee = f.top(argc);
  Value *args;
  std::vector<Value> scratch;
  const size_t args_start = f.stack.size() - argc;
  if (!f.stack.contiguous_range(args_start, argc, &args)) {
    scratch.resize(argc);
    for (uint8_t i = 0; i < argc; ++i) scratch[i] = f.stack[args_start + i];
    args = scratch.data();
  }
  bool with_self = false;
  Value proc = record_callable(callee, argc, args, with_self);
  if (proc.is_false()) return argc;   // no procedure: the call reports a non-procedure
  if (!with_self) {
    f.stack[args_start - 1] = proc;
    return argc;
  }
  if (argc == UINT8_MAX) {
    f.state = Fiber::State::Error;
    f.error_message = "[VM Error] too many arguments to call " + format_value(callee);
    return -1;
  }
  f.push(Value::unspecified());
  const size_t at = f.stack.size() - argc - 2;   // the callee's slot
  for (size_t i = f.stack.size() - 1; i > at + 1; --i) f.stack[i] = f.stack[i - 1];
  f.stack[at + 1] = callee;
  f.stack[at] = proc;
  return argc + 1;
}

// The datum a record's type says to print in its place, if it has a
// write procedure and the procedure answers. The printer is const and the
// procedure is Scheme, so this is where printing may run code. It does
// not when the fiber is already failing (an error message is being made).
// format_value stops calling it past a modest depth (a procedure whose
// datum holds its own record).
// A procedure that fails, or answers with a record, leaves the record
// printed raw, as #<name field ...>, and the fiber as it was: printing
// must not be what kills a program, nor what hides the error it reports.
bool VM::record_write_hook(Value v, Value &datum) const {
  Value w = record_type_slot(v, RECORD_TYPE_WRITE);
  if (w.is_false()) return false;
  if (current_fiber && current_fiber->state == Fiber::State::Error) return false;
  VM *self = const_cast<VM *>(this);
  Fiber *f = current_fiber;
  const Fiber::State state = f ? f->state : Fiber::State::Running;
  const std::string message = f ? f->error_message : std::string();
  const std::string last = last_error;
  const size_t frames = f ? f->frames.size() : 0, stack = f ? f->stack.size() : 0;
  const size_t handlers = f ? f->handlers.size() : 0, winders = f ? f->winders.size() : 0;
  const bool was_display = display_mode;
  display_mode = false;   // the procedure is code of its own, which may call write
  datum = self->call_value(w, 1, &v);
  display_mode = was_display;
  if (f && f->state == Fiber::State::Error) {
    // A failed call leaves its frames on the fiber: put it back as it was,
    // running what the procedure left to clean up, as an escape would.
    f->frames.resize(frames);
    f->stack.resize(stack);
    f->handlers.resize(handlers);
    f->state = Fiber::State::Running;
    self->run_pending_winders(*f, winders);
    f->state = state;
    f->error_message = message;
    self->last_error = last;
    return false;
  }
  if (!f && !last_error.empty() && last_error != last) {   // failed on a scratch fiber
    self->last_error = last;
    return false;
  }
  return !Heap::is_record(datum);
}

// write: v with datum labels for its cycles. A first pass finds the
// objects reached again while still on the path from v (a walk with its
// own stack, so a long or deep datum costs no C++ frames there), and
// format_datum numbers them as it meets them. Shared structure that is
// not a cycle prints as often as it occurs, as R7RS write has it. A
// record with a write procedure is a leaf here: the datum it gives is
// printed as a value of its own, with labels of its own.
std::string VM::format_value(Value v) const {
  if (!is_compound(v)) return format_datum(v);
  std::unordered_map<const Obj *, long> labels;
  find_cycles(v, labels);
  struct Restore {
    const VM *vm;
    std::unordered_map<const Obj *, long> *labels;
    long next;
    ~Restore() { vm->print_labels = labels; vm->next_print_label = next; }
  } restore{this, print_labels, next_print_label};
  print_labels = labels.empty() ? nullptr : &labels;
  next_print_label = 0;
  return format_datum(v);
}

bool VM::is_compound(Value v) const {
  if (!v.is_ptr()) return false;
  switch (v.as_ptr<Obj>()->type) {
    case ObjType::Cons: case ObjType::Vector: case ObjType::Map: case ObjType::Record: return true;
    default: return false;
  }
}

// Whether a record prints as the datum its type's write procedure gives
// (if that procedure succeeds), rather than field by field.
bool VM::prints_by_hook(Value v) const {
  return !record_type_slot(v, RECORD_TYPE_WRITE).is_false() && write_hook_depth < 32;
}

void VM::find_cycles(Value root, std::unordered_map<const Obj *, long> &labels) const {
  std::unordered_map<const Obj *, bool> on_path;   // false once finished
  struct Step { Value v; bool leaving; };
  std::vector<Step> todo{{root, false}};
  auto visit = [&](Value c) { if (is_compound(c)) todo.push_back({c, false}); };
  while (!todo.empty()) {
    Step step = todo.back();
    todo.pop_back();
    const Obj *o = step.v.as_ptr<Obj>();
    if (step.leaving) { on_path[o] = false; continue; }
    auto it = on_path.find(o);
    if (it != on_path.end()) {
      if (it->second) labels[o] = -1;            // back on the path: a cycle
      continue;
    }
    on_path[o] = true;
    todo.push_back({step.v, true});
    switch (o->type) {
      case ObjType::Cons: visit(Heap::car(step.v)); visit(Heap::cdr(step.v)); break;
      case ObjType::Vector: {
        const ObjVector *ov = o->as<ObjVector>();
        for (uint32_t i = 0; i < ov->size; ++i) visit(ov->get(i));
        break;
      }
      case ObjType::Map:
        for (const auto &e : o->as<ObjMap>()->entries) { visit(e.first); visit(e.second); }
        break;
      case ObjType::Record: {
        const ObjRecord *rec = o->as<ObjRecord>();
        if (rec->tag == record_type_tag || rec->tag == generic_operator_type || prints_by_hook(step.v)) break;
        for (Value f : rec->fields) visit(f);
        break;
      }
      default: break;
    }
  }
}

// A pair, vector, map or record, its parts by format_datum, so under the
// labels of the value being written.
std::string VM::format_compound(Value v) const {
  Obj *obj = v.as_ptr<Obj>();
  switch (obj->type) {
    case ObjType::Cons: {
      std::string s = "(";
      Value cur = v;
      bool first = true;
      // A later pair with a label of its own is a tail of its own:
      // ( ... . #n#) or ( ... . #n=( ... )).
      while (Heap::is_cons(cur) &&
             (first || !print_labels || !print_labels->count(cur.as_ptr<Obj>()))) {
        if (!first) s += " ";
        first = false;
        s += format_datum(Heap::car(cur));
        cur = Heap::cdr(cur);
      }
      if (!cur.is_nil()) {
        s += " . " + format_datum(cur);
      }
      s += ")";
      return s;
    }
    case ObjType::Vector: {
      ObjVector *ov = obj->as<ObjVector>();
      std::string s = "[";
      for (uint32_t i = 0; i < ov->size; ++i) {
        if (i > 0) s += " ";
        s += format_datum(ov->get(i));
      }
      s += "]";
      return s;
    }
    case ObjType::Map: {
      ObjMap *m = obj->as<ObjMap>();
      std::string s = "{";
      for (size_t i = 0; i < m->entries.size(); ++i) {
        if (i > 0) s += " ";
        s += format_datum(m->entries[i].first) + " " + format_datum(m->entries[i].second);
      }
      s += "}";
      return s;
    }
    case ObjType::Record: {
      ObjRecord *rec = obj->as<ObjRecord>();
      // A record type's own record prints as the type, and a generic
      // operator by its name.
      if (rec->tag == record_type_tag) return "#<record-type " + format_value(rec->fields[0]) + ">";
      if (rec->tag == generic_operator_type)
        return "#<generic-operator " + format_value(rec->fields[GENERIC_NAME]) + ">";
      // A type with a write procedure prints as the datum it gives.
      // The depth counts the printing of the datum too, which is where a
      // datum holding its own record would recurse.
      Value datum;
      if (write_hook_depth < 32) {
        ++write_hook_depth;
        const bool hooked = record_write_hook(v, datum);
        std::string out;
        if (hooked) {
          VM *self = const_cast<VM *>(this);
          self->push_temp_root(&datum);   // printing it may run more hooks, which allocate
          out = format_value(datum);
          self->pop_temp_root();
        }
        --write_hook_depth;
        if (hooked) return out;
      }
      // R7RS spells type names <point>, and #<<point> 3 4> reads badly.
      // Strip the brackets the convention adds rather than making every
      // caller pass a second, undecorated name.
      std::string nm = format_value(rec->name);
      if (nm.size() > 2 && nm.front() == '<' && nm.back() == '>') {
        nm = nm.substr(1, nm.size() - 2);
      }
      std::string out = "#<" + nm;
      if (prints_by_hook(v)) {
        // Its write procedure failed, and find_cycles did not look
        // inside: each field is a value of its own, one level deeper, so
        // that a field holding this record ends in plain records, whose
        // cycles are found.
        ++write_hook_depth;
        for (Value f : rec->fields) out += " " + format_value(f);
        --write_hook_depth;
      } else {
        for (Value f : rec->fields) out += " " + format_datum(f);
      }
      return out + ">";
    }
    default:
      return format_datum(v);
  }
}

std::string VM::format_datum(Value v) const {
  if (v.is_int()) {
    return std::to_string(v.as_int());
  }
  // A machine number keeps its suffix, so that read inverts write: 7u,
  // -3i32, 1.5f, +inf.0f. display drops it.
  // An m31 element has no read syntax yet, so it writes as an object does.
  if (v.is_m31()) return "#<m31 " + std::to_string(v.as_m31()) + ">";
  if (v.is_machine()) {
    if (v.is_u32()) return std::to_string(v.as_u32()) + (display_mode ? "" : "u");
    if (v.is_i32()) return std::to_string(v.as_i32()) + (display_mode ? "" : "i32");
    return format_float(v.as_f32()) + (display_mode ? "" : "f");
  }
  if (v.is_double()) {
    return format_double(v.as_double());
  }
  if (v.is_char()) {
    char c = v.as_char();
    if (display_mode) return std::string(1, c);
    if (c == ' ') return "#\\space";
    if (c == '\n') return "#\\newline";
    if (c == '\t') return "#\\tab";
    if (c == '\r') return "#\\return";
    if (c == '\0') return "#\\null";
    if (c == '\a') return "#\\alarm";
    if (c == '\b') return "#\\backspace";
    if (c == '\x1b') return "#\\escape";
    if (c == '\x7f') return "#\\delete";
    // Any other byte that is not printable ASCII by its hex code, which
    // reads back: written raw, a control byte is invisible, and a byte
    // past 127 is half of some UTF-8 character.
    unsigned char u = static_cast<unsigned char>(c);
    if (u < 0x20 || u >= 0x7f) {
      char buf[8];
      std::snprintf(buf, sizeof buf, "#\\x%x", u);
      return buf;
    }
    return std::string("#\\") + c;
  }
  if (v.is_bool()) {
    return v.as_bool() ? "#t" : "#f";
  }
  if (v.is_nil()) {
    return "()";
  }
  if (v.is_unspecified()) {
    return "#<unspecified>";
  }
  if (v.is_eof()) {
    return "#<eof>";
  }
  if (v.is_symbol()) {
    return get_symbol_name(v.as_symbol_id());
  }
  if (v.is_keyword()) {
    return ":" + get_symbol_name(v.as_keyword_id());
  }
  if (v.is_ptr()) {
    Obj *obj = v.as_ptr<Obj>();
    switch (obj->type) {
      case ObjType::Cons: case ObjType::Vector: case ObjType::Map: case ObjType::Record: {
        if (print_labels) {
          auto it = print_labels->find(obj);
          if (it != print_labels->end()) {
            if (it->second >= 0) return "#" + std::to_string(it->second) + "#";
            it->second = next_print_label++;
            return "#" + std::to_string(it->second) + "=" + format_compound(v);
          }
        }
        return format_compound(v);
      }
      case ObjType::String: {
        ObjString *os = obj->as<ObjString>();
        if (display_mode) return std::string(os->view());
        std::string s = "\"";
        for (char c : os->view()) {
          if (c == '"' || c == '\\') s += '\\';
          s += c;
        }
        s += "\"";
        return s;
      }
      case ObjType::Symbol: {
        ObjSymbol *os = obj->as<ObjSymbol>();
        return os->name;
      }
      case ObjType::Closure: {
        return "#<procedure>";
      }
      case ObjType::Subr: {
        ObjSubr *subr = obj->as<ObjSubr>();
        return "#<primitive:" + std::string(subr->name) + ">";
      }
      case ObjType::Generator: {
        ObjGenerator *g = obj->as<ObjGenerator>();
        if (!g->done) return "#<generator (live)>";
        if (g->is_error) return "#<generator (failed)>";
        return "#<generator (finished: " + format_value(g->result) + ")>";
      }
      case ObjType::Future: {
        ObjFuture *fut = obj->as<ObjFuture>();
        if (fut->is_completed) {
          return "#<future (completed: " + format_value(fut->result) + ")>";
        } else {
          return "#<future (pending)>";
        }
      }
      case ObjType::Fiber: {
        return "#<fiber>";
      }
      case ObjType::Upvalue: {
        ObjUpvalue *uv = obj->as<ObjUpvalue>();
        return format_value(uv->value);
      }
      case ObjType::Port: {
        ObjPort *p = obj->as<ObjPort>();
        return std::string("#<") + (p->is_input ? "input" : "output") +
               "-port" + (p->closed ? " (closed)" : "") + ">";
      }
      case ObjType::Handle: {
        ObjHandle *h = obj->as<ObjHandle>();
        return std::string("#<") + get_symbol_name(h->kind) + " " +
               std::to_string(h->id) + (h->released ? " (released)" : "") + ">";
      }
      case ObjType::Bignum:
        return vxs_bignum_to_string(&obj->as<ObjBignum>()->z, 10);
      case ObjType::Ratio:
        return vxs_bignum_to_string(&obj->as<ObjRatio>()->num, 10) + "/" +
               vxs_bignum_to_string(&obj->as<ObjRatio>()->den, 10);
      case ObjType::Bytes: {
        ObjBytes *b = obj->as<ObjBytes>();
        return "#<bytes " + std::to_string(b->data.size()) + " " +
               (b->residency == ObjBytes::Residency::Building ? "building" : "sealed") + ">";
      }
      case ObjType::View: {
        ObjView *vw = obj->as<ObjView>();
        const char *n = "u8";
        switch (vw->elem) {
          case ElemType::U8:  n = "u8";  break;
          case ElemType::I32: n = "i32"; break;
          case ElemType::U32: n = "u32"; break;
          case ElemType::F32: n = "f32"; break;
          case ElemType::F64: n = "f64"; break;
        }
        std::string out = std::string("#<view ") + n + " ✕" +
                          std::to_string(vw->count) + " [";

        // TRUNCATED, and it costs nothing to truncate because #<...> has no
        // read syntax. A printed representation that `read` cannot consume
        // is already not a faithful transcription of the object, so it is
        // under no obligation to show every element — Colin's point, and
        // the reason this needs no apology.
        //
        // *view-print-length* is the Lisp answer to exactly this problem
        // (Common Lisp's *print-length*, Emacs's print-length), so it is
        // spelled the way people already expect. #f means no limit, for
        // when you have asked for it on purpose.
        long limit = 8;
        Value lv = get_global("*view-print-length*");
        if (vxs_is_number(lv)) {
          limit = static_cast<long>(vxs_as_num(lv));
          if (limit < 0) limit = 0;
        } else if (lv.is_false()) {
          limit = -1;                       // #f: show everything
        }

        long shown = static_cast<long>(vw->count);
        bool clipped = false;
        if (limit >= 0 && shown > limit) { shown = limit; clipped = true; }

        const uint8_t *base =
            vw->bytes.as_ptr<ObjBytes>()->data.data() + vw->offset;
        for (long i = 0; i < shown; ++i) {
          if (i) out += " ";
          const uint8_t *p = base + static_cast<size_t>(i) * vw->stride;
          switch (vw->elem) {
            case ElemType::U8:  out += std::to_string(static_cast<unsigned>(*p)); break;
            case ElemType::I32: { int32_t x;  std::memcpy(&x, p, 4); out += std::to_string(x); break; }
            case ElemType::U32: { uint32_t x; std::memcpy(&x, p, 4); out += std::to_string(x); break; }
            // An f32 holds about seven significant digits, so printing the
            // seventeen its f64 widening produces shows precision that is
            // not there — and invites comparing host and device values
            // digit by digit past the point where they can agree.
            case ElemType::F32: { float x; std::memcpy(&x, p, 4);
                                  out += format_float(x); break; }
            case ElemType::F64: { double x; std::memcpy(&x, p, 8);
                                  out += format_value(Value::from_double(x)); break; }
          }
        }
        if (clipped) out += (shown ? " …" : "…");
        return out + "]>";
      }
      // Deliberately falls out of the switch: the poison lookup below
      // says what it WAS, which is more than any case here could.
      case ObjType::Poisoned: break;
    }
  }
  // A quarantined object under --gc-poison: say what it WAS. "#<unknown>"
  // on its own is what made the same use-after-free look like a different
  // bug on every run.
  if (v.is_ptr()) {
    std::string p = heap.poison_of(v.as_ptr<Obj>());
    if (!p.empty()) return "#<freed: " + p + ">";
  }
  return "#<unknown>";
}

// display is write with strings and characters as their contents,
// wherever they appear (R7RS 6.13.3), and machine numbers without their
// suffix: the printer's display_mode.
void VM::display_value(Value v, std::ostream &os) const {
  if (Heap::is_string(v)) {
    os << v.as_ptr<ObjString>()->view();
    return;
  }
  const bool was = display_mode;
  display_mode = true;
  std::string s = format_value(v);
  display_mode = was;
  os << s;
}

//=============================================================================
// Mark-and-Sweep Garbage Collector Implementation
//=============================================================================

// Out of line because Fiber is only forward-declared in vx_heap.h.
ObjGenerator::~ObjGenerator() { delete fiber; }

void Heap::mark_fiber(Fiber *f) {
  if (!f) return;
  for (size_t i = 0; i < f->stack.size(); ++i) {
    mark_value(f->stack[i]);
  }
  for (const CallFrame &frame : f->frames) {
    if (frame.closure) {
      mark_obj(frame.closure);
    }
  }
  mark_value(f->result);
  mark_value(f->backing_future);
  mark_value(f->awaited);
  mark_value(f->yielded);
  mark_value(f->resume_value);
  mark_value(f->out_port);
  mark_value(f->in_port);
  mark_value(f->params);
  for (Value v : f->saved_continuation) {
    mark_value(v);
  }
  // Pending unwind-protect cleanups are live closures a suspended fiber
  // will eventually call — invisible everywhere else, rooted here.
  for (Value v : f->winders) {
    mark_value(v);
  }
  // A parked guard's clauses are a live closure nothing else roots.
  for (const Handler &h : f->handlers) {
    mark_value(h.handler);
  }
}

void Heap::blacken_obj(Obj *obj) {
  if (!obj) return;
  switch (obj->type) {
    case ObjType::Cons: {
      auto *c = static_cast<ObjCons *>(obj);
      mark_value(c->car);
      mark_value(c->cdr);
      break;
    }
    case ObjType::Vector: {
      auto *vec = static_cast<ObjVector *>(obj);
      for (uint32_t i = 0; i < vec->size; ++i) {
        mark_value(vec->data[i]);
      }
      break;
    }
    case ObjType::Closure: {
      auto *cl = static_cast<ObjClosure *>(obj);
      if (cl->chunk) {
        for (Value c : cl->chunk->constants) {
          mark_value(c);
        }
      }
      for (uint32_t i = 0; i < cl->env_size; ++i) {
        mark_value(cl->env[i]);
      }
      break;
    }
    case ObjType::Map: {
      auto *m = static_cast<ObjMap *>(obj);
      for (const auto &pair : m->entries) {
        mark_value(pair.first);
        mark_value(pair.second);
      }
      break;
    }
    case ObjType::Future: {
      auto *fut = static_cast<ObjFuture *>(obj);
      mark_value(fut->result);
      if (fut->fiber) {
        mark_fiber(fut->fiber);
      }
      break;
    }
    // The ONLY root for a suspended generator's fiber. It is not in
    // active_fibers, so if this object is unreachable so is everything
    // its fiber holds — which is the intended behaviour, and also why
    // the marking has to be here and not left to the scheduler.
    case ObjType::Record: {
      auto *rec = static_cast<ObjRecord *>(obj);
      mark_value(rec->tag);
      mark_value(rec->name);
      for (Value f : rec->fields) mark_value(f);
      break;
    }
    case ObjType::Generator: {
      auto *g = static_cast<ObjGenerator *>(obj);
      mark_value(g->result);
      if (g->fiber) {
        mark_fiber(g->fiber);
      }
      break;
    }
    case ObjType::Upvalue: {
      auto *uv = static_cast<ObjUpvalue *>(obj);
      mark_value(uv->value);
      break;
    }
    case ObjType::View: {
      // A view holds its buffer alive. Nothing else may: `(bytes-view b ...)`
      // is routinely the only surviving reference once b goes out of scope.
      mark_value(obj->as<ObjView>()->bytes);
      break;
    }
    case ObjType::String:
    case ObjType::Symbol:
    case ObjType::Subr:
    case ObjType::Fiber:
    case ObjType::Port:
    case ObjType::Handle:
    case ObjType::Bytes:
    case ObjType::Bignum:
    case ObjType::Ratio:
      // Leaf objects - no child references
      break;
    // Reaching a corpse from the MARK phase is itself the diagnosis:
    // something still live refers to an object an earlier collection
    // freed. There is nothing left to trace, so name the victim and go
    // on -- under --gc-poison this line is the report, and without it
    // the read-after-free is silent.
    case ObjType::Poisoned:
      std::fprintf(stderr, "[gc] READ-AFTER-FREE while marking: %s\n",
                   poison_of(obj).c_str());
      break;
  }
}

void VM::check_running_fibers_rooted() {
  for (Fiber *f : Fiber::live()) {
    // Ready and Suspended hold frames just as Running does, and the
    // original version of this check looked only at Running -- which is
    // exactly why it stayed silent on the bug it was written to find.
    if (f->state == Fiber::State::Completed ||
        f->state == Fiber::State::Error) continue;
    if (f->owner) continue;   // reachable through the object that owns it
    bool rooted = false;
    for (Fiber *a : active_fibers) if (a == f) { rooted = true; break; }
    if (!rooted)
      for (Fiber *p : pinned_fibers) if (p == f) { rooted = true; break; }
    if (!rooted)
      for (Fiber *c = current_fiber; c; c = c->parent_fiber)
        if (c == f) { rooted = true; break; }
    if (!rooted) {
      std::fprintf(stderr,
          "[gc-poison] a live fiber born at %s is in no root set "
          "(active=%zu, chain from current=%s)\n",
          f->origin().c_str(), active_fibers.size(),
          current_fiber ? "set" : "NULL");
    }
  }
}

void VM::mark_roots(Heap &h) {
  h.mark_value(stdin_port);
  h.mark_value(stdout_port);
  h.mark_value(current_in_port);
  h.mark_value(current_out_port);
  h.mark_value(current_params);
  h.mark_value(record_type_tag);
  h.mark_value(generic_operator_type);
  for (const auto &kv : globals) {
    h.mark_value(kv.second);
  }
  for (const auto &kv : macros) {
    if (kv.second) h.mark_obj(kv.second);
  }
  for (const auto &kv : property_table) {
    h.mark_value(kv.second);
  }
  for (Fiber *f : active_fibers) {
    h.mark_fiber(f);
  }
  // An embedder's own fiber, live across scheduler turns. See
  // pinned_fibers: without this a suspended top-level form is reachable
  // from nothing while the scheduler it is waiting on allocates.
  for (Fiber *f : pinned_fibers) {
    h.mark_fiber(f);
  }
  for (Fiber *f = current_fiber; f != nullptr; f = f->parent_fiber) {
    h.mark_fiber(f);
  }
  for (Value *vp : heap.temp_roots) {
    if (vp) h.mark_value(*vp);
  }
  for (Obj **op : heap.temp_obj_roots) {
    if (op && *op) h.mark_obj(*op);
  }
  for (Value v : in_flight_raises) {
    h.mark_value(v);
  }
  // In-flight external futures. Nothing else may be holding these: the
  // program can drop a future before anyone touches it, and the callback
  // that will settle it lives outside the VM entirely.
  for (const auto &kv : pending_externals) {
    h.mark_value(kv.second);
  }
}

void Heap::collect_garbage() {
  if (gc_paused_depth > 0 || !vm) return;
  if (gc_poison) {
    vm->check_running_fibers_rooted();
    poison_context = [this] {
      std::string s = "current=" +
          std::string(vm->current_fiber ? "set" : "NULL") +
          " active=" + std::to_string(vm->active_fibers.size()) + " chain=";
      size_t n = 0;
      for (Fiber *f = vm->current_fiber; f; f = f->parent_fiber) ++n;
      return s + std::to_string(n);
    };
  }

  // 1. Mark phase
  vm->mark_roots(*this);

  // Drain gray stack
  while (!gray_stack.empty()) {
    Obj *obj = gray_stack.back();
    gray_stack.pop_back();
    blacken_obj(obj);
  }

  // 2. Sweep phase (sweep() already counts what it reclaimed; keep it
  // rather than discarding, so "did that collection actually do work?"
  // is answerable without a profiler.)
  last_gc_freed = sweep();
  total_objects_freed += last_gc_freed;
  ++gc_count;

  // 3. Dynamic threshold adjustment (grow by 2x of live bytes, floor is
  // min_gc_threshold — normally 512KB, but overridable via
  // set_gc_threshold/--gc-threshold so a caller lowering it for GC-pressure
  // testing doesn't just get one aggressive collection before it snaps
  // back to the default).
  gc_threshold = std::max(min_gc_threshold, bytes_allocated * 2);
}

size_t Heap::sweep() {
  // bytes_allocated is RECOMPUTED from the survivors, not decremented per
  // corpse. Subtracting was wrong for any object that grows after it is
  // allocated: make_bytes allocates an empty ObjBytes and then sizes its
  // vector, so allocation charged the header alone while the sweep credited
  // back the header PLUS the data. One megabyte buffer added 1,248 bytes to
  // the counter and removed 1,001,248 — and the counter is unsigned, so it
  // wrapped. In the 32-bit wasm build that reads as a heap of about 4.19GB,
  // which is how it was noticed. ObjMap had the same shape, its entries
  // vector growing long after the object was created.
  //
  // Summing the survivors costs nothing: the sweep already walks every
  // object. It also makes the figure EXACT after each collection rather
  // than a running approximation that can only drift.
  size_t freed_count = 0;
  size_t live_bytes = 0;
  Obj **cur = &head_obj;
  while (*cur) {
    Obj *obj = *cur;
    if (!obj->gc_mark) {
      *cur = obj->next_all;
      destroy_obj(obj);
      ++freed_count;
    } else {
      obj->gc_mark = false; // Reset mark for next cycle
      live_bytes += obj_allocated_size(obj);
      cur = &obj->next_all;
    }
  }
  bytes_allocated = live_bytes;
  return freed_count;
}

// Step one fiber — to its own yield/completion/error by default, or to
// an opt-in instruction cap / wall-clock deadline (see StepResult's
// comment in vx_vm.h for the scheduling model these must respect).
VM::StepResult VM::step_fiber(Fiber &f, size_t max_instructions,
                              std::chrono::steady_clock::time_point deadline) {
  if (f.state == Fiber::State::Completed || f.state == Fiber::State::Error) {
    return StepResult::Completed;
  }

  f.parent_fiber = current_fiber;
  current_fiber = &f;
  f.state = Fiber::State::Running;
  const size_t entry_temp_roots = heap.temp_roots.size();
  const size_t entry_temp_obj_roots = heap.temp_obj_roots.size();

  struct FiberGuard {
    VM &vm;
    Fiber &fiber;
    FiberGuard(VM &v, Fiber &fb) : vm(v), fiber(fb) {}
    ~FiberGuard() {
      vm.current_fiber = fiber.parent_fiber;
      fiber.parent_fiber = nullptr;
    }
  } fiber_guard(*this, f);

  if (f.frames.empty()) {
    f.state = Fiber::State::Completed;
    return StepResult::Completed;
  }

  try {
    StepResult res = run_dispatch(f, max_instructions, 0, deadline);
    if (res == StepResult::Error) {
      // Error is terminal for a fiber; its pending unwind-protect
      // cleanups run now, before anyone inspects the corpse — this is
      // what keeps e.g. with-output-to-file's redirection from
      // outliving a crashed body.
      run_pending_winders(f, 0);
    }
    return res;
  } catch (RaiseEscape &e) {
    // An uncaught raise/error is a fiber death like any other, and has to
    // be REPORTED as one. Letting it unwind past here skipped everything
    // downstream that knows what to do with a dead fiber: the scheduler
    // never reaped it, so it sat in active_fibers raising the same error
    // every frame; fiber_errors never learned of it, so nothing printed
    // the message; and in the browser it escaped the wasm call entirely
    // and reached JS as the string "#<CppException>", carrying none of the
    // tag, message or irritants.
    //
    // Cleanups still run first, exactly as on the StepResult::Error path
    // above — an uncaught error must not leave with-output-to-file's
    // redirection in place.
    // Same obligation as the escape catches in the guard subrs: unwinding
    // skipped every pop_temp_root between the throw and here.
    truncate_temp_roots(entry_temp_roots);
    truncate_temp_obj_roots(entry_temp_obj_roots);
    run_pending_winders(f, 0);
    f.state = Fiber::State::Error;
    f.error_message = e.what();
    return StepResult::Error;
  } catch (ContinuationEscape &) {
    // An escape targeting nothing in this fiber (invoked outside its
    // dynamic extent) is leaving the VM entirely — run the cleanups on
    // its way through, then let it surface as the usual top-level error.
    truncate_temp_roots(entry_temp_roots);
    truncate_temp_obj_roots(entry_temp_obj_roots);
    run_pending_winders(f, 0);
    throw;
  }
}

void VM::run_pending_winders(Fiber &f, size_t down_to) {
  Fiber::State saved_state = f.state;
  std::string saved_error = f.error_message;
  // `w` IS ROOTED, and pop_back is why. mark_fiber reaches a pending
  // cleanup through f->winders and nowhere else, so the pop removes the
  // last thing the collector can see — and call_closure allocates, so the
  // collection it triggers frees the very closure it is about to run. The
  // callee is then recycled memory, which surfaces as "Attempted to call
  // non-procedure" naming whatever now occupies it.
  //
  // The same mistake as subr_map's `out`: take a value out of a rooted
  // place into a bare C++ local, then allocate. Reproduce with --gc-stress
  // and five lines -- a guard whose body raises, around an unwind-protect
  // whose cleanup touches a captured variable.
  Value w = Value::nil();
  push_temp_root(&w);
  while (f.winders.size() > down_to) {
    w = f.winders.back();
    f.winders.pop_back();
    if (!Heap::is_closure(w)) continue;
    // call_closure needs a runnable fiber; the original disposition
    // (and error message — first error wins) is restored afterward.
    f.state = Fiber::State::Running;
    call_closure(w.as_ptr<ObjClosure>(), {});
  }
  pop_temp_root();   // w
  f.state = saved_state;
  f.error_message = saved_error;
}

// The dispatch loop proper — see the declaration in vx_vm.h for how
// stop_at_depth lets call_closure re-enter this on an already-running
// fiber without going through step_fiber's setup again, and for why the
// deadline is checked only here, never in a nested call_closure dispatch.
VM::StepResult VM::run_dispatch(Fiber &f, size_t max_instructions, size_t stop_at_depth,
                                std::chrono::steady_clock::time_point deadline) {
  if (report_poisoned_frame(f, "run_dispatch entry")) return StepResult::Error;
  CallFrame *frame = &f.frames.back();
  const uint8_t *ip = frame->ip;
  const BytecodeChunk *chunk = frame->closure->chunk.get();

  size_t count = 0;

// ONE catch per dispatch loop, not one per guarded call. That is the whole
// difference: `guard` used to be a subr whose body ran through
// call_closure inside a C++ try, so the fiber had native frames above it
// and physically could not suspend — no (yield), no host-settled (touch).
// Compiled inline, the body runs right here, and a raise finds its handler
// by searching f.handlers instead of by unwinding C++.
//
// The throw is still a throw: `raise` and `error` are subrs, and a subr
// must return through its C++ caller. What changed is how far it travels —
// to this loop, rather than to a try that only exists because someone
// called a closure to make one.
//
// stop_at_depth is the boundary this loop may not cross. A handler at or
// below it belongs to an OUTER dispatch, with native C++ frames in
// between that only a rethrow can unwind; the rethrow reaches that
// dispatch's own catch, which resumes the search at its level.
//
// Zero-cost on the happy path: no runtime penalty until something throws.
restart:
  try {
  while (count < max_instructions) {
    ++count;
    // Wall-clock backstop, sampled every 1024 instructions (bitmask, not
    // a divide) and short-circuited away entirely when no deadline is
    // set — the common native/synchronous case pays one predicted branch.
    // deadline_override is read HERE and not hoisted out of the loop: the
    // program can set it from inside this very dispatch (eval-budget-ms!),
    // and a value sampled at entry would miss exactly the call that asked
    // for more room.
    if (deadline != NO_DEADLINE && (count & 0x3FF) == 0 &&
        std::chrono::steady_clock::now() >=
            (deadline_override != NO_DEADLINE ? deadline_override : deadline)) {
      frame->ip = ip;
      f.state = Fiber::State::Suspended; // suspended, just not voluntarily —
      return StepResult::Preempted;      // the result carries that bit
    }
    uint8_t op = *ip++;

    switch (op) {
      case OP_CONST: {
        uint16_t const_ix = read_u16(ip);
        assert(const_ix < chunk->constants.size());
        f.push(chunk->constants[const_ix]);
        break;
      }
      case OP_NIL:
        f.push(Value::nil());
        break;
      case OP_TRUE:
        f.push(Value::boolean_true());
        break;
      case OP_FALSE:
        f.push(Value::boolean_false());
        break;
      case OP_UNSPECIFIED:
        f.push(Value::unspecified());
        break;

      case OP_POP:
        f.pop();
        break;

      case OP_DEF_GLOBAL: {
        uint16_t name_ix = read_u16(ip);
        Value val = f.pop();
        Value name_val = chunk->constants[name_ix];
        std::string name = get_symbol_name(name_val.as_symbol_id());
        def_global(name, val);
        break;
      }

      case OP_GET_GLOBAL: {
        uint16_t name_ix = read_u16(ip);
        Value name_val = chunk->constants[name_ix];
        std::string name = get_symbol_name(name_val.as_symbol_id());
        auto it = globals.find(name);
        if (it == globals.end()) {
          f.state = Fiber::State::Error;
          f.error_message = "[VM Error] Unbound global variable: " + name;
          return StepResult::Error;
        }
        f.push(it->second);
        break;
      }

      case OP_SET_GLOBAL: {
        uint16_t name_ix = read_u16(ip);
        Value val = f.top();
        Value name_val = chunk->constants[name_ix];
        std::string name = get_symbol_name(name_val.as_symbol_id());
        globals[name] = val;
        break;
      }

      case OP_GET_LOCAL: {
        uint16_t slot = read_u16(ip);
        Value v = f.stack[frame->stack_base + slot];
        if (Heap::is_upvalue(v)) {
          f.push(v.as_ptr<ObjUpvalue>()->value);
        } else {
          f.push(v);
        }
        break;
      }

      case OP_SET_LOCAL: {
        uint16_t slot = read_u16(ip);
        Value &slot_ref = f.stack[frame->stack_base + slot];
        if (Heap::is_upvalue(slot_ref)) {
          slot_ref.as_ptr<ObjUpvalue>()->value = f.top();
        } else {
          slot_ref = f.top();
        }
        break;
      }

      case OP_INIT_LOCAL: {
        uint16_t slot = read_u16(ip);
        // Unconditional raw store — the one thing OP_SET_LOCAL must not do.
        // Entering a scope creates a NEW binding, so if a previous entry's
        // binding was captured (OP_CLOSURE boxes the slot in place), this
        // must overwrite the slot rather than assign through that box. The
        // old box stays owned by the closure that captured it, which is
        // exactly the fresh-binding-per-entry semantics `let` requires.
        f.stack[frame->stack_base + slot] = f.pop();
        break;
      }

      case OP_GET_UPVALUE: {
        uint16_t slot = read_u16(ip);
        assert(slot < frame->closure->env_size);
        Value uv = frame->closure->env[slot];
        if (Heap::is_upvalue(uv)) {
          f.push(uv.as_ptr<ObjUpvalue>()->value);
        } else {
          f.push(uv);
        }
        break;
      }

      case OP_SET_UPVALUE: {
        uint16_t slot = read_u16(ip);
        assert(slot < frame->closure->env_size);
        Value uv = frame->closure->env[slot];
        if (Heap::is_upvalue(uv)) {
          uv.as_ptr<ObjUpvalue>()->value = f.top();
        } else {
          frame->closure->env[slot] = f.top();
        }
        break;
      }

      case OP_JUMP: {
        uint16_t offset = read_u16(ip);
        ip += offset;
        break;
      }

      case OP_JUMP_IF_FALSE: {
        uint16_t offset = read_u16(ip);
        Value cond = f.pop();
        if (cond.is_false()) {
          ip += offset;
        }
        break;
      }

      case OP_CALL: {
        uint8_t argc = *ip++;
        Value callee = f.top(argc);
        // An applicable record gives way to its type's apply procedure,
        // with itself first. One type test here; the rest is out of line.
        if (Heap::is_record(callee)) [[unlikely]] {
          const int n = spread_applicable_record(f, argc);
          if (n < 0) return StepResult::Error;
          argc = static_cast<uint8_t>(n);
          callee = f.top(argc);
        }

        if (Heap::is_subr(callee)) {
          ObjSubr *subr = callee.as_ptr<ObjSubr>();
          if (argc < subr->min_args || argc > subr->max_args) {
            f.state = Fiber::State::Error;
            f.error_message = "[VM Error] " + std::string(subr->name) + ": wrong number of arguments";
            return StepResult::Error;
          }
          Value *args;
          std::vector<Value> args_scratch;
          size_t args_start = f.stack.size() - argc;
          if (!f.stack.contiguous_range(args_start, argc, &args)) {
            // Rare: this call's argument window straddles a slab
            // boundary. Copy it into a scratch buffer so subr bodies can
            // keep doing ordinary args[i] pointer arithmetic.
            args_scratch.resize(argc);
            for (uint8_t i = 0; i < argc; ++i) args_scratch[i] = f.stack[args_start + i];
            args = args_scratch.data();
          }
          Value res = call_subr(subr, argc, args);
          if (f.state == Fiber::State::Error) return StepResult::Error;
          f.stack.resize(f.stack.size() - argc - 1);
          f.push(res);
        } else if (Heap::is_closure(callee)) {
          ObjClosure *closure = callee.as_ptr<ObjClosure>();
          if (closure->is_variadic) {
            if (argc < closure->arity) {
              f.state = Fiber::State::Error;
              f.error_message = "[VM Error] Variadic closure call: expected at least " + std::to_string(closure->arity) + " args, got " + std::to_string(argc);
              return StepResult::Error;
            }
            Value rest_list = Value::nil();
            push_temp_root(&rest_list);
            for (size_t i = argc; i > closure->arity; --i) {
              Value arg_val = f.stack[f.stack.size() - argc + (i - 1)];
              rest_list = heap.cons(arg_val, rest_list);
            }
            pop_temp_root();
            size_t old_top = f.stack.size() - argc;
            f.stack.resize(old_top + closure->arity);
            f.push(rest_list);
            argc = closure->arity + 1;
          } else {
            if (argc != closure->arity) {
              f.state = Fiber::State::Error;
              f.error_message = "[VM Error] Closure call: expected " + std::to_string(closure->arity) + " args, got " + std::to_string(argc);
              return StepResult::Error;
            }
          }
          frame->ip = ip; // Save current IP
          size_t stack_base = f.stack.size() - argc - 1;
          size_t frame_slots = std::max<size_t>(argc + 1, closure->max_locals);
          f.stack.resize(stack_base + frame_slots, Value::unspecified());
          f.frames.push_back({closure, closure->chunk->code.data(), stack_base});
          frame = &f.frames.back();
          ip = frame->ip;
          chunk = frame->closure->chunk.get();
        } else if (is_accessor(callee)) {
          // A keyword, map or vector as a procedure: see apply_accessor.
          if (argc < 1) {
            f.state = Fiber::State::Error;
            f.error_message = "[VM Error] " + std::string(accessor_kind(callee)) + " procedure requires at least 1 argument";
            return StepResult::Error;
          }
          Value res = apply_accessor(callee, argc, &f.stack[f.stack.size() - argc]);
          f.stack.resize(f.stack.size() - argc - 1);
          f.push(res);
        } else {
          f.state = Fiber::State::Error;
          f.error_message = "[VM Error] Attempted to call non-procedure: " + format_value(callee);
          return StepResult::Error;
        }
        break;
      }

      case OP_TAIL_CALL: {
        uint8_t argc = *ip++;
        Value callee = f.top(argc);
        if (Heap::is_record(callee)) [[unlikely]] {
          const int n = spread_applicable_record(f, argc);
          if (n < 0) return StepResult::Error;
          argc = static_cast<uint8_t>(n);
          callee = f.top(argc);
        }

        auto return_tail_val = [&](Value res) -> bool {
          f.stack.resize(frame->stack_base);
          f.frames.pop_back();

          if (f.frames.size() <= stop_at_depth) {
            f.result = res;
            if (stop_at_depth == 0) {
              f.state = Fiber::State::Completed;
            }
            return false;
          }

          f.push(res);
          frame = &f.frames.back();
          ip = frame->ip;
          chunk = frame->closure->chunk.get();
          return true;
        };

        if (Heap::is_subr(callee)) {
          ObjSubr *subr = callee.as_ptr<ObjSubr>();
          if (argc < subr->min_args || argc > subr->max_args) {
            f.state = Fiber::State::Error;
            f.error_message = "[VM Error] " + std::string(subr->name) + ": wrong number of arguments";
            return StepResult::Error;
          }
          Value *args;
          std::vector<Value> args_scratch;
          size_t args_start = f.stack.size() - argc;
          if (!f.stack.contiguous_range(args_start, argc, &args)) {
            args_scratch.resize(argc);
            for (uint8_t i = 0; i < argc; ++i) args_scratch[i] = f.stack[args_start + i];
            args = args_scratch.data();
          }
          Value res = call_subr(subr, argc, args);
          if (f.state == Fiber::State::Error) {
            return StepResult::Error;
          }
          if (!return_tail_val(res)) return StepResult::Completed;
        } else if (Heap::is_closure(callee)) {
          ObjClosure *closure = callee.as_ptr<ObjClosure>();
          if (closure->is_variadic) {
            if (argc < closure->arity) {
              f.state = Fiber::State::Error;
              f.error_message = "[VM Error] Variadic closure call: expected at least " + std::to_string(closure->arity) + " args, got " + std::to_string(argc);
              return StepResult::Error;
            }
            Value rest_list = Value::nil();
            push_temp_root(&rest_list);
            for (size_t i = argc; i > closure->arity; --i) {
              Value arg_val = f.stack[f.stack.size() - argc + (i - 1)];
              rest_list = heap.cons(arg_val, rest_list);
            }
            pop_temp_root();
            size_t old_top = f.stack.size() - argc;
            f.stack.resize(old_top + closure->arity);
            f.push(rest_list);
            argc = closure->arity + 1;
          } else {
            if (argc != closure->arity) {
              f.state = Fiber::State::Error;
              f.error_message = "[VM Error] Closure call: expected " + std::to_string(closure->arity) + " args, got " + std::to_string(argc);
              return StepResult::Error;
            }
          }
          // Shift callee + arguments down to current frame's stack base
          size_t old_base = frame->stack_base;
          f.stack[old_base] = callee;
          for (size_t i = 0; i < argc; ++i) {
            f.stack[old_base + 1 + i] = f.stack[f.stack.size() - argc + i];
          }
          size_t frame_slots = std::max<size_t>(argc + 1, closure->max_locals);
          f.stack.resize(old_base + frame_slots, Value::unspecified());
          frame->closure = closure;
          frame->ip = closure->chunk->code.data();
          ip = frame->ip;
          chunk = frame->closure->chunk.get();
        } else if (is_accessor(callee)) {
          if (argc < 1) {
            f.state = Fiber::State::Error;
            f.error_message = "[VM Error] " + std::string(accessor_kind(callee)) + " procedure requires at least 1 argument";
            return StepResult::Error;
          }
          Value res = apply_accessor(callee, argc, &f.stack[f.stack.size() - argc]);
          if (!return_tail_val(res)) return StepResult::Completed;
        } else {
          f.state = Fiber::State::Error;
          f.error_message = "[VM Error] Attempted to call non-procedure: " + format_value(callee);
          return StepResult::Error;
        }
        break;
      }

      case OP_RETURN: {
        Value res = f.pop();
        f.stack.resize(frame->stack_base);
        f.frames.pop_back();

        if (f.frames.size() <= stop_at_depth) {
          f.result = res;
          if (stop_at_depth == 0) {
            f.state = Fiber::State::Completed;
          }
          return StepResult::Completed;
        }

        // Push result into caller's stack slot
        f.push(res);

        frame = &f.frames.back();
        ip = frame->ip;
        chunk = frame->closure->chunk.get();
        break;
      }

      case OP_CLOSURE: {
        uint16_t const_ix = read_u16(ip);
        uint8_t uv_count = *ip++;
        ObjClosure *proto = chunk->constants[const_ix].as_ptr<ObjClosure>();
        ObjClosure *instance = heap.allocate<ObjClosure>(proto->chunk, proto->arity, proto->is_variadic, uv_count, proto->max_locals);
        push_temp_obj_root(reinterpret_cast<Obj**>(&instance));
        for (uint8_t i = 0; i < uv_count; ++i) {
          uint8_t is_local = *ip++;
          uint8_t index = *ip++;
          if (is_local) {
            Value &slot_ref = f.stack[frame->stack_base + index];
            if (!Heap::is_upvalue(slot_ref)) {
              ObjUpvalue *box = heap.allocate<ObjUpvalue>(slot_ref);
              slot_ref = Value::from_ptr(box);
            }
            instance->env[i] = slot_ref;
          } else {
            instance->env[i] = frame->closure->env[index];
          }
        }
        pop_temp_obj_root();
        f.push(Value::from_ptr(instance));
        break;
      }

      case OP_YIELD: {
        // Bare (yield) hands out nothing. Cleared rather than left alone,
        // so a generator resumed after a valueless yield cannot observe
        // the value from some EARLIER yield.
        f.yielded = Value::unspecified();
        frame->ip = ip;
        f.state = Fiber::State::Suspended;
        ++total_yields;
        return StepResult::Yielded;
      }

      case OP_YIELD_VALUE: {
        f.yielded = f.pop();
        frame->ip = ip;
        f.state = Fiber::State::Suspended;
        ++total_yields;
        return StepResult::Yielded;
      }

      case OP_PUSH_RESUME: {
        // Consumed, not merely read: leaving it in place would let a
        // fiber that yields twice without being handed anything the
        // second time see the first resumer's value again.
        f.push(f.resume_value);
        f.resume_value = Value::unspecified();
        break;
      }

      case OP_PUSH_HANDLER: {
        uint16_t offset = read_u16(ip);
        Value h = f.pop();
        // Depths recorded AFTER the pop, so unwinding restores the stack
        // to what the guard form itself found, not one deeper.
        f.handlers.push_back(Handler{h, ip + offset, f.frames.size(),
                                     f.stack.size(), f.winders.size(),
                                     heap.temp_roots.size(), heap.temp_obj_roots.size()});
        break;
      }

      case OP_POP_HANDLER: {
        assert(!f.handlers.empty() && "OP_POP_HANDLER with no live handler");
        f.handlers.pop_back();
        break;
      }

      case OP_PUSH_WINDER: {
        f.winders.push_back(f.pop());
        break;
      }

      case OP_POP_WINDER: {
        // Back onto the operand stack; the compiler follows this with
        // OP_CALL 0 / OP_POP so the cleanup runs inline in this very
        // dispatch loop (yield-legal), its result discarded, the
        // protected body's value left on top.
        assert(!f.winders.empty() && "OP_POP_WINDER with no pending winder");
        f.push(f.winders.back());
        f.winders.pop_back();
        break;
      }

      case OP_FUTURE: {
        // Pop nullary lambda closure and spawn fiber
        Value closure_val = f.pop();
        assert(Heap::is_closure(closure_val));
        ObjClosure *closure = closure_val.as_ptr<ObjClosure>();

        Fiber *child = new Fiber(__FILE__, __LINE__);
        // Dynamic binding: the child starts where the parent stands.
        child->out_port = effective_out_port();
        child->in_port = effective_in_port();
        child->params = effective_params();
        child->push(closure_val);
        child->stack.resize(std::max<size_t>(1, closure->max_locals), Value::unspecified());
        child->frames.push_back({closure, closure->chunk->code.data(), 0});
        active_fibers.push_back(child);

        Value fut_val = heap.make_future(child);
        // Reverse link, so the scheduler can settle this future when the
        // child finishes. The child is already in active_fibers, so it is
        // rooted across the allocation above.
        child->backing_future = fut_val;
        f.push(fut_val);
        break;
      }

      case OP_TOUCH:
      case OP_TOUCH_VALUE: {
        // Identical except on failure: OP_TOUCH raises, OP_TOUCH_VALUE
        // hands the error object back as an ordinary value. Sharing the
        // path matters — the suspension logic below is the delicate part
        // and must not be duplicated.
        const bool as_value = (op == OP_TOUCH_VALUE);
        Value fut_val = f.pop();
        if (!Heap::is_future(fut_val)) {
          f.state = Fiber::State::Error;
          f.error_message = as_value
              ? "[VM Error] touch/or-error: expected a future"
              : "[VM Error] touch: expected a future";
          return StepResult::Error;
        }
        ObjFuture *fut = fut_val.as_ptr<ObjFuture>();
        if (fut->is_completed) {
          f.awaited = Value::nil();   // no longer waiting on anything
          if (fut->is_error) {
            if (!as_value) raise_failed_future(fut);
            // As a value: hand back a real error object, so the caller can
            // ask error-object? / error-object-message exactly as a guard
            // clause would have.
            Value msg = Heap::is_string(fut->result)
                ? fut->result
                : heap.make_string("awaited computation failed");
            push_temp_root(&msg);
            Value err = heap.make_error_object(msg, {});
            pop_temp_root();
            f.push(err);
            break;
          }
          f.push(fut->result);
          break;
        }

        // Nested inside a native call (load/map/apply/for-each/force):
        // this fiber's continuation includes C++ frames from
        // call_closure, so it physically cannot suspend — the same reason
        // (yield) is rejected there. Drive the computing fiber directly
        // instead. That is the old behaviour, kept ONLY where suspending
        // is impossible, and now null-safe and deadline-bounded instead
        // of an unbounded loop over a possibly-freed pointer.
        if (stop_at_depth > 0) {
          if (!fut->fiber) {
            // An EXTERNAL future can only be settled by the host event
            // loop, and we cannot return to it from here: this fiber's
            // continuation includes C++ frames (guard, map, apply,
            // for-each, load, force all call back in through
            // call_closure), so it physically cannot suspend.
            //
            // `guard` USED to be the one that bit in practice — wrapping a
            // GPU call in an error handler is the obvious thing to write,
            // and it was exactly what could not work. It compiles inline
            // now and is no longer on this list; the message must not go
            // on naming it, or it sends people to rewrite the one form
            // that is already fine.
            f.state = Fiber::State::Error;
            f.error_message =
                "[VM Error] touch: cannot await a host-settled future here. "
                "This touch is inside map/apply/for-each/load/force or "
                "dynamic-wind, which call your code from native frames, so "
                "the fiber cannot suspend and the event loop can never run "
                "to settle it. Await it in the fiber body directly, outside "
                "that form. (guard is fine — it compiles inline.)";
            return StepResult::Error;
          }
          // Pump the whole scheduler, not just this future's fiber: what
          // we await may itself be waiting on a third fiber, and driving
          // one in isolation livelocks the chain. Everyone but us runs.
          while (!fut->is_completed) {
            if (deadline != NO_DEADLINE && std::chrono::steady_clock::now() >=
                    (deadline_override != NO_DEADLINE ? deadline_override : deadline)) {
              frame->ip = ip - 1;   // resumable: re-touch on the next slice
              f.push(fut_val);
              return StepResult::Preempted;
            }
            step_all_active_fibers(max_instructions, std::chrono::milliseconds::max(), &f);
            // The nested round collects; say so here if it took one of
            // OUR frames, while the cause is still one line away.
            if (report_poisoned_frame(f, "after the nested scheduler round"))
              return StepResult::Error;
            if (fut->is_completed) break;
            // Can anything still make progress? Every other fiber being
            // blocked on an unsettled future means no, and spinning would
            // just hang. Report it instead.
            bool progress_possible = false;
            for (Fiber *cand : active_fibers) {
              if (cand == &f) continue;
              if (!Heap::is_future(cand->awaited)) { progress_possible = true; break; }
              if (cand->awaited.as_ptr<ObjFuture>()->is_completed) { progress_possible = true; break; }
            }
            if (!progress_possible) {
              f.state = Fiber::State::Error;
              f.error_message = "[VM Error] touch: awaiting a future that nothing "
                                "can complete (deadlock)";
              return StepResult::Error;
            }
          }
          if (fut->is_error) {
            if (!as_value) raise_failed_future(fut);
            Value msg = Heap::is_string(fut->result)
                ? fut->result
                : heap.make_string("awaited computation failed");
            push_temp_root(&msg);
            Value err = heap.make_error_object(msg, {});
            pop_temp_root();
            f.push(err);
            break;
          }
          f.push(fut->result);
          break;
        }

        // Not ready. Previously this drove the child fiber inline —
        //   while (fut->fiber && ...) step_fiber(*fut->fiber, 1000);
        // which had three defects: it read fut->fiber without knowing the
        // scheduler may already have deleted it (use-after-free), it ran
        // unbounded with no deadline (a hole straight through the frame
        // budget), and it dereferenced a null fiber for any future the VM
        // is not itself computing.
        //
        // Instead: suspend, and let the scheduler make progress. Rewind to
        // re-execute this very OP_TOUCH on resume, with its operand pushed
        // back — so waking up re-tests the condition rather than trusting
        // anything cached. The fiber stays in active_fibers while blocked
        // (skipped, not removed) so it needs no second root set and the
        // collector keeps tracing its stack.
        f.push(fut_val);
        frame->ip = ip - 1;   // back to the OP_TOUCH byte itself
        f.awaited = fut_val;
        f.state = Fiber::State::Suspended;
        return StepResult::Yielded;
      }

      default:
        f.state = Fiber::State::Error;
        f.error_message = "[VM Error] Unknown opcode: " + std::to_string(op);
        return StepResult::Error;
    }
  }
  } catch (RaiseEscape &) {
    // Is there a live guard this loop may serve? One at or below
    // stop_at_depth belongs to an outer dispatch, with native C++ frames
    // between here and it that only a rethrow can unwind.
    if (f.handlers.empty() || f.handlers.back().frame_depth <= stop_at_depth) {
      throw;
    }
    Handler h = f.handlers.back();
    f.handlers.pop_back();

    // Whichever raise got us here pushed exactly one value; it is ours to
    // pop (see in_flight_raises' note on LIFO nesting).
    Value raised = in_flight_raises.back();
    in_flight_raises.pop_back();

    // TRUNCATE BEFORE ROOTING, not after. Unwinding skipped every
    // pop_temp_root between the throw and here, and each skipped one
    // leaves the collector a pointer to a dead stack local — so the
    // truncation has to happen. But it truncates to a depth from BEFORE
    // this frame existed, so anything rooted first is thrown away with
    // the stale entries, and the matching pop then takes somebody else's
    // root. Clear the dead ones, then establish ours.
    truncate_temp_roots(h.temp_roots);
    truncate_temp_obj_roots(h.temp_obj_roots);

    // BOTH of these must survive what follows. mark_fiber reaches a
    // parked guard's clauses through f->handlers and nothing else, so the
    // pop_back above left h.handler visible only to this C++ local — and
    // run_pending_winders calls a cleanup, which allocates. The
    // collection that follows freed the clause closure, and the push
    // below then handed OP_CALL recycled memory, reported as "Attempted
    // to call non-procedure" naming whatever now sits there.
    //
    // A cleanup that allocates is all it takes; the five-line case is a
    // guard whose body raises around an unwind-protect whose cleanup
    // conses. Deterministic under --gc-stress, invisible without it.
    push_temp_root(&raised);
    push_temp_root(&h.handler);

    // Unwind FIRST, then run the clauses: R7RS says they evaluate in the
    // dynamic environment of the guard, not of the raise.
    f.frames.resize(h.frame_depth);
    f.stack.resize(h.stack_depth);
    run_pending_winders(f, h.winder_depth);
    pop_temp_root();   // h.handler
    pop_temp_root();   // raised

    // The catch site is a bare OP_CALL 1, so leave it what a call wants:
    // the closure, then its argument.
    f.push(h.handler);
    f.push(raised);

    frame = &f.frames.back();
    chunk = frame->closure->chunk.get();
    ip = h.catch_ip;
    goto restart;
  }

  // Fell off the counted loop: the opt-in instruction cap was exhausted.
  // This is preemption and is reported as such — for years-of-one-session
  // this returned Yielded, indistinguishable from OP_YIELD, which meant
  // an instruction budget could silently interleave fibers at boundaries
  // they never chose. (Unreachable when max_instructions == UNBOUNDED.)
  frame->ip = ip;
  f.state = Fiber::State::Suspended;
  return StepResult::Preempted;
}

// Is this fiber currently mid-dispatch — i.e. somewhere on the C++ stack
// above us, waiting for a nested call to return?
//
// step_fiber links each fiber to the one it interrupted (parent_fiber) and
// makes itself current, so the chain from current_fiber IS the set of
// fibers that are presently running. None of them may be stepped: doing so
// re-enters a dispatch that is already in flight, and if it runs to
// completion the scheduler retires and frees a fiber whose stack frames an
// outer C++ frame is about to write to.
//
// step_all_active_fibers takes an `exclude` argument for exactly this, but
// one pointer only ever names the INNERMOST such fiber. That was enough
// while the scheduler could be re-entered once. It is not enough now that
// a rescue can nest — fiber A blocks inside guard and pumps the scheduler,
// which runs fiber B, which blocks inside map and pumps it again. That
// inner round excludes B and steps A, which is already running. Found by
// AddressSanitizer as a heap-use-after-free; the chain costs a pointer
// walk of depth equal to the nesting, which is one or two.
bool VM::is_dispatching(const Fiber *f) const {
  for (const Fiber *c = current_fiber; c != nullptr; c = c->parent_fiber) {
    if (c == f) return true;
  }
  return false;
}

// Retire a fiber that has finished or died: take it out of
// active_fibers, settle whatever was waiting on it, and free it.
//
// LOCATES IT BY IDENTITY rather than trusting a position recorded before
// it ran. That is not defensive habit, it is required: this scheduler is
// RE-ENTRANT. A fiber touching a future backed by another fiber, from
// somewhere it cannot suspend (inside guard, map, apply, ...), pumps the
// whole scheduler from inside its own step — see OP_TOUCH's rescue path.
// The nested round appends fibers, retires others, and moves round_cursor,
// so by the time the outer step_fiber returns, neither the index nor the
// iterator it started with means anything.
//
// Both callers below used to erase by a stale position. It was a genuine
// memory-safety bug, not a theoretical one: erase() past the end computes
// a negative move size, which is a SIGBUS natively and an out-of-bounds
// memory access in wasm. Reachable from ordinary Scheme —
//
//   (future (guard (e (#t 'caught)) (touch (future 42))))
//
// — and it crashed the whole VM rather than raising anything catchable.
void VM::retire_fiber(Fiber *f, bool record_error) {
  if (record_error && !f->error_message.empty()) {
    fiber_errors.push_back(f->error_message);
  }
  auto it = std::find(active_fibers.begin(), active_fibers.end(), f);
  if (it != active_fibers.end()) {
    size_t pos = static_cast<size_t>(it - active_fibers.begin());
    active_fibers.erase(it);
    // Everything after pos shifted down one; keep the cursor pointing at
    // whatever fiber it was pointing at before.
    if (round_cursor > pos) --round_cursor;
  }
  if (preempted_fiber == f) preempted_fiber = nullptr;
  settle_backing_future(f);
  delete f;
}

// Step all active background fibers — see the declaration's comment for
// the shared-deadline and exclusive-resume (preempted_fiber) policies.
size_t VM::step_all_active_fibers(size_t instructions_per_fiber,
                                  std::chrono::milliseconds wall_clock_budget,
                                  Fiber *exclude) {
  auto deadline = (wall_clock_budget == std::chrono::milliseconds::max())
                      ? NO_DEADLINE
                      : std::chrono::steady_clock::now() + wall_clock_budget;
  size_t preempted_count = 0;

  // A fiber the deadline cut off mid-flight last call is owed an
  // exclusive resume: nothing else may step until it reaches its own
  // yield, so no sibling ever observes its half-finished work.
  if (preempted_fiber && preempted_fiber != exclude &&
      !is_dispatching(preempted_fiber)) {
    // Membership is checked, but no iterator is carried across the step:
    // step_fiber can re-enter this whole function (see retire_fiber).
    if (std::find(active_fibers.begin(), active_fibers.end(),
                  preempted_fiber) == active_fibers.end()) {
      preempted_fiber = nullptr; // it died elsewhere; nothing owed
    } else {
      Fiber *f = preempted_fiber;
      StepResult res = step_fiber(*f, instructions_per_fiber, deadline);
      if (res == StepResult::Preempted) {
        return 1; // still not at a yield point — keep its exclusivity
      }
      preempted_fiber = nullptr;
      if (res == StepResult::Completed || res == StepResult::Error) {
        retire_fiber(f, res == StepResult::Error);
      }
      // it yielded (or finished) — the round may proceed below
    }
  }

  // Round-robin from where the last round left off. Visiting at most one
  // full lap keeps a single call bounded even with no deadline set, which
  // is what (run-fibers) relies on to make exactly one pass per round.
  const size_t lap = active_fibers.size();
  size_t visited = 0;
  while (visited < lap && !active_fibers.empty()) {
    // Deadline already spent: don't start another fiber against it
    // (its first check is 1024 instructions in — it would overshoot).
    // The cursor stays put, so the next call picks up exactly here — that
    // is what turns "too much work" into every fiber running slower
    // rather than a lucky prefix running at full rate and the rest never.
    if (deadline != NO_DEADLINE && std::chrono::steady_clock::now() >=
            (deadline_override != NO_DEADLINE ? deadline_override : deadline)) {
      break;
    }
    if (round_cursor >= active_fibers.size()) round_cursor = 0;
    Fiber *f = active_fibers[round_cursor];
    if (f == exclude || is_dispatching(f)) {  // mid-dispatch above us; stepping it would recurse
      ++visited;
      ++round_cursor;
      if (round_cursor >= active_fibers.size()) round_cursor = 0;
      continue;
    }
    StepResult res = step_fiber(*f, instructions_per_fiber, deadline);
    ++visited;
    if (res == StepResult::Completed || res == StepResult::Error) {
      // NOT active_fibers.begin() + round_cursor: the step may have
      // re-entered this function and moved f, or moved the cursor, or
      // both. retire_fiber finds it by identity and fixes the cursor.
      retire_fiber(f, res == StepResult::Error);
      // Successor shifted into this slot: leave the cursor where it is.
    } else if (res == StepResult::Preempted) {
      // First preemption ends the round: this fiber takes the exclusive-
      // resume slot, and no sibling may step past it — under an
      // instruction cap this serializes progress into atomic inter-yield
      // sections rather than interleaving mid-flight fibers (the old,
      // unsound behavior), and under a deadline the budget is spent
      // anyway. Advance past it so that once it finally yields, the round
      // resumes with its siblings rather than re-serving it immediately.
      ++preempted_count;
      preempted_fiber = f;
      ++round_cursor;
      if (round_cursor >= active_fibers.size()) round_cursor = 0;
      break;
    } else {
      ++round_cursor;
      if (round_cursor >= active_fibers.size()) round_cursor = 0;
    }
  }
  return preempted_count;
}

// --- bignums ----------------------------------------------------------
[[noreturn]] void vxs_mp_failed(mp_err e) {
  std::fprintf(stderr, "vxs: bignum arithmetic failed: %s\n", mp_error_to_string(e));
  std::abort();
}

// The double nearest z, ties to even; inf past the double range.
// libtommath's mp_get_double makes no promise about rounding, and R7RS's
// inexact asks for the closest double.
double vxs_bignum_to_double(const mp_int *z) {
  const bool neg = mp_isneg(z);
  const int bits = mp_count_bits(z);
  if (bits <= 53) {
    double m = static_cast<double>(mp_get_mag_u64(z));
    return neg ? -m : m;
  }
  // 2^1024 overflows; stop before shifting a huge number to find that out.
  if (bits > 1025) return neg ? -HUGE_VAL : HUGE_VAL;
  // Keep the top 54 bits: 53 for the mantissa and one to round with, and
  // note whether any 1 lies below them (the sticky bit).
  const int shift = bits - 54;
  MpTemp top;
  mp_ok(mp_div_2d(z, shift, &top.z, nullptr));
  uint64_t t = mp_get_mag_u64(&top.z);
  const bool sticky = mp_cnt_lsb(z) < shift;
  const bool round_bit = (t & 1) != 0;
  t >>= 1;
  if (round_bit && (sticky || (t & 1))) ++t;  // may carry to 2^53: still exact
  double r = std::ldexp(static_cast<double>(t), shift + 1);
  return neg ? -r : r;
}

// The exact value of d, which must be finite and integral.
void vxs_double_to_mp(double d, mp_int *out) {
  assert(std::isfinite(d) && d == std::floor(d));
  if (std::fabs(d) < 9223372036854775808.0) {  // 2^63
    mp_set_i64(out, static_cast<int64_t>(d));
    return;
  }
  int e;
  double m = std::frexp(std::fabs(d), &e);  // |d| = m * 2^e, m in [0.5, 1)
  mp_set_u64(out, static_cast<uint64_t>(std::ldexp(m, 53)));
  mp_ok(mp_mul_2d(out, e - 53, out));
  if (d < 0) mp_ok(mp_neg(out, out));
}

// num/den reduced: see vx_vm.h.
Value vxs_make_ratio(VM &vm, mp_int *num, mp_int *den) {
  assert(!mp_iszero(den));
  if (mp_isneg(den)) {
    mp_ok(mp_neg(num, num));
    mp_ok(mp_neg(den, den));
  }
  MpTemp g;
  mp_ok(mp_gcd(num, den, &g.z));
  if (mp_cmp_d(&g.z, 1) != MP_EQ) {
    mp_ok(mp_div(num, &g.z, num, nullptr));
    mp_ok(mp_div(den, &g.z, den, nullptr));
  }
  if (mp_cmp_d(den, 1) == MP_EQ) return vxs_from_mp(vm, num);
  return vm.heap.make_ratio(num, den);
}

// The double nearest num/den, den > 0. The quotient is carried to at least
// two bits below the last place the result can hold (53 bits below its
// leading bit, or 2^-1074 in the subnormal range), with a sticky bit for
// any remainder, and rounded once, half to even.
double vxs_ratio_to_double(const mp_int *num, const mp_int *den) {
  if (mp_iszero(num)) return 0.0;
  const bool neg = mp_isneg(num);
  MpTemp a;
  mp_ok(mp_abs(num, &a.z));
  // num/den lies in [2^(e-1), 2^(e+1)).
  const int e = mp_count_bits(&a.z) - mp_count_bits(den);
  if (e > 1025) return neg ? -HUGE_VAL : HUGE_VAL;
  if (e < -1076) return neg ? -0.0 : 0.0;  // below half of 2^-1074
  // The last place, for the smaller leading bit, two guard bits below it.
  const int ulp_guess = std::max(e - 1 - 52, -1074);
  const int k = 2 - ulp_guess;  // q = floor(num * 2^k / den)
  MpTemp q, r, scaled;
  if (k >= 0) {
    mp_ok(mp_mul_2d(&a.z, k, &scaled.z));
    mp_ok(mp_div(&scaled.z, den, &q.z, &r.z));
  } else {
    mp_ok(mp_mul_2d(den, -k, &scaled.z));
    mp_ok(mp_div(&a.z, &scaled.z, &q.z, &r.z));
  }
  const bool sticky = !mp_iszero(&r.z);
  // The value is q * 2^-k (plus less than one unit of that), leading bit
  // at 2^lead; the last place it may keep is 2^ulp.
  const int lead = mp_count_bits(&q.z) - 1 - k;
  const int ulp = std::max(lead - 52, -1074);
  const int drop = ulp + k;  // low bits of q below the last place: >= 2
  MpTemp low, kept;
  mp_ok(mp_div_2d(&q.z, drop, &kept.z, &low.z));
  uint64_t m = mp_get_mag_u64(&kept.z);
  MpTemp half;
  mp_ok(mp_2expt(&half.z, drop - 1));
  const int c = mp_cmp(&low.z, &half.z);
  if (c == MP_GT || (c == MP_EQ && (sticky || (m & 1)))) ++m;  // may reach 2^53: exact
  const double x = std::ldexp(static_cast<double>(m), ulp);
  return neg ? -x : x;
}

// The exact value of a finite double.
Value vxs_double_to_exact(VM &vm, double d) {
  assert(std::isfinite(d));
  if (d == std::floor(d)) {
    if (std::fabs(d) < 140737488355328.0) return Value::from_int(static_cast<int64_t>(d));
    MpTemp z;
    vxs_double_to_mp(d, &z.z);
    return vxs_from_mp(vm, &z.z);
  }
  int e;
  const double f = std::frexp(d, &e);  // d = f * 2^e, |f| in [0.5, 1)
  // d = m / 2^(53 - e), with m a 53-bit integer, and 53 - e > 0 since d
  // has a fraction.
  MpTemp num, den;
  mp_set_i64(&num.z, static_cast<int64_t>(std::ldexp(f, 53)));
  mp_ok(mp_2expt(&den.z, 53 - e));
  return vxs_make_ratio(vm, &num.z, &den.z);
}

// "num/den" in radix 10, as the ahead-of-time compiler writes a ratio
// constant (main.cpp).
Value vxs_ratio_from_text(VM &vm, const char *text) {
  std::string_view t(text);
  const size_t slash = t.find('/');
  MpTemp num, den;
  mp_ok(mp_read_radix(&num.z, std::string(t.substr(0, slash)).c_str(), 10));
  mp_ok(mp_read_radix(&den.z, std::string(t.substr(slash + 1)).c_str(), 10));
  return vxs_make_ratio(vm, &num.z, &den.z);
}

// Digits in radix 2..36, lower case, as number->string writes them.
std::string vxs_bignum_to_string(const mp_int *z, int radix) {
  int size = 0;
  mp_ok(mp_radix_size(z, radix, &size));
  std::string out(static_cast<size_t>(size), '\0');
  size_t written = 0;
  mp_ok(mp_to_radix(z, out.data(), out.size(), &written, radix));
  out.resize(written > 0 ? written - 1 : 0);  // written counts the NUL
  for (char &c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

// An integer written in radix 2..36: an optional sign, then one or more
// digits, nothing else. Exact whatever its size. Returns false for any
// other text, which the caller may then read some other way.
bool vxs_parse_integer(VM &vm, std::string_view text, int radix, Value &out) {
  size_t i = 0;
  bool neg = false;
  if (i < text.size() && (text[i] == '+' || text[i] == '-')) neg = text[i++] == '-';
  if (i == text.size()) return false;
  for (size_t k = i; k < text.size(); ++k) {
    int c = std::tolower(static_cast<unsigned char>(text[k]));
    int digit = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'z') ? c - 'a' + 10 : 99;
    if (digit >= radix) return false;
  }
  std::string digits(text.substr(i));
  if (digits.size() <= 12) {  // below 36^12 < 2^63: no overflow
    int64_t v = std::stoll(digits, nullptr, radix);
    out = vxs_integer(vm, neg ? -v : v);
    return true;
  }
  MpTemp z;
  mp_ok(mp_read_radix(&z.z, digits.c_str(), radix));
  if (neg) mp_ok(mp_neg(&z.z, &z.z));
  out = vxs_from_mp(vm, &z.z);
  return true;
}

// The largest result a shift or a power may ask for: 2^27 bits, 16 MB. Past
// it the answer is refused rather than computed, because libtommath cannot
// report running out of memory as anything but a failure.
constexpr int64_t kMaxBignumBits = int64_t{1} << 27;

// R7RS 7.1.1's <number>, for the real numbers: what the reader reads and
// string->number converts, by one definition.
//
//   prefix    #x #b #o #d (radix), #e #i (exactness), at most one of each,
//             in either order; a radix argument is only the default
//   integer   [sign] digits                     exact, any size
//   ratio     [sign] digits/digits              exact, reduced
//   decimal   [sign] digits[.digits][e[sign]digits], or .digits..., in
//             radix 10 only: inexact, the nearest double
//   infnan    +inf.0 -inf.0 +nan.0 -nan.0       the sign is required
//
// Case does not matter in digits, prefixes and the exponent marker. #e of
// a decimal is the exact value of the text, so #e1.1 is 11/10, not the
// exact value of the double nearest 1.1; #i of an integer or a ratio is
// the double nearest it.
//
// Anything else is no number, so inf, nan, -inf, 1e and 0x10 are
// symbols (strtod used to read the first three, and hex); and text that
// is a number but has no value vxs can hold is an error, with `why`
// saying so: 1e500 (no double; R7RS's rule for exact constants, 6.2.3,
// in spirit), 1/0, #e+inf.0, and #e1e100000000 (past kMaxBignumBits).
static NumberSyntax parse_tower_number(VM &vm, std::string_view text, int radix, Value &out, std::string &why) {
  if (text.empty()) return NumberSyntax::None;
  {
    // The common case, a symbol, decided by its first character.
    const int c = std::tolower(static_cast<unsigned char>(text[0]));
    const bool digit0 = (c >= '0' && c <= '9') || (radix > 10 && c >= 'a' && c < 'a' + radix - 10);
    if (!(digit0 || c == '+' || c == '-' || c == '.' || c == '#')) return NumberSyntax::None;
  }
  char exactness = 0;
  bool radix_given = false;
  size_t i = 0;
  while (i < text.size() && text[i] == '#') {
    if (i + 1 >= text.size()) return NumberSyntax::None;
    const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(text[i + 1])));
    if (c == 'x' || c == 'b' || c == 'o' || c == 'd') {
      if (radix_given) return NumberSyntax::None;
      radix_given = true;
      radix = c == 'x' ? 16 : c == 'b' ? 2 : c == 'o' ? 8 : 10;
    } else if (c == 'e' || c == 'i') {
      if (exactness) return NumberSyntax::None;
      exactness = c;
    } else {
      return NumberSyntax::None;
    }
    i += 2;
  }
  const std::string_view r = text.substr(i);
  if (r.empty()) return NumberSyntax::None;

  // An inexact result: refused past the largest double, under #e too.
  auto inexact = [&](double d) -> NumberSyntax {
    if (std::isinf(d)) {
      why = "is beyond the largest double";
      return NumberSyntax::Unrepresentable;
    }
    out = Value::from_double(d);
    return NumberSyntax::Number;
  };

  if (r == "+inf.0" || r == "-inf.0" || r == "+nan.0" || r == "-nan.0") {
    if (exactness == 'e') {
      why = "has no exact value";
      return NumberSyntax::Unrepresentable;
    }
    out = Value::from_double(r[1] == 'i' ? (r[0] == '-' ? -HUGE_VAL : HUGE_VAL)
                                         : std::numeric_limits<double>::quiet_NaN());
    return NumberSyntax::Number;
  }

  auto digit = [radix](char ch) {
    const int c = std::tolower(static_cast<unsigned char>(ch));
    const int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'z') ? c - 'a' + 10 : 99;
    return d < radix;
  };
  size_t k = 0;
  const bool neg = r[0] == '-';
  if (r[0] == '+' || r[0] == '-') k = 1;
  const size_t int_start = k;
  while (k < r.size() && digit(r[k])) ++k;
  const size_t int_end = k;

  // An integer.
  if (k == r.size()) {
    if (int_end == int_start) return NumberSyntax::None;
    Value v;
    vxs_parse_integer(vm, r, radix, v);
    if (exactness != 'i') {
      out = v;
      return NumberSyntax::Number;
    }
    return inexact(v.is_int() ? static_cast<double>(v.as_int()) : vxs_bignum_to_double(vxs_mp(v)));
  }

  // A ratio.
  if (r[k] == '/') {
    if (int_end == int_start) return NumberSyntax::None;
    const size_t den_start = ++k;
    while (k < r.size() && digit(r[k])) ++k;
    if (k != r.size() || k == den_start) return NumberSyntax::None;
    MpTemp n, d;
    mp_ok(mp_read_radix(&n.z, std::string(r.substr(int_start, int_end - int_start)).c_str(), radix));
    mp_ok(mp_read_radix(&d.z, std::string(r.substr(den_start)).c_str(), radix));
    if (neg) mp_ok(mp_neg(&n.z, &n.z));
    if (mp_iszero(&d.z)) {
      why = "has a zero denominator";
      return NumberSyntax::Unrepresentable;
    }
    if (exactness == 'i') return inexact(vxs_ratio_to_double(&n.z, &d.z));
    out = vxs_make_ratio(vm, &n.z, &d.z);
    return NumberSyntax::Number;
  }

  // A decimal: radix 10 only.
  if (radix != 10) return NumberSyntax::None;
  size_t frac_start = k, frac_end = k;
  if (r[k] == '.') {
    frac_start = ++k;
    while (k < r.size() && digit(r[k])) ++k;
    frac_end = k;
  }
  if (int_end == int_start && frac_end == frac_start) return NumberSyntax::None;
  int64_t expo = 0;
  if (k < r.size() && (r[k] == 'e' || r[k] == 'E')) {
    ++k;
    bool eneg = false;
    if (k < r.size() && (r[k] == '+' || r[k] == '-')) eneg = r[k++] == '-';
    const size_t exp_start = k;
    while (k < r.size() && digit(r[k])) {
      if (expo < (int64_t{1} << 40)) expo = expo * 10 + (r[k] - '0');  // saturates: past any limit
      ++k;
    }
    if (k == exp_start) return NumberSyntax::None;
    if (eneg) expo = -expo;
  }
  if (k != r.size()) return NumberSyntax::None;

  if (exactness == 'e') {
    // digits * 10^(expo - number of fraction digits), exactly.
    MpTemp m, p;
    std::string digits(r.substr(int_start, int_end - int_start));
    digits += r.substr(frac_start, frac_end - frac_start);
    mp_ok(mp_read_radix(&m.z, digits.c_str(), 10));
    if (neg) mp_ok(mp_neg(&m.z, &m.z));
    if (mp_iszero(&m.z)) {
      out = Value::from_int(0);
      return NumberSyntax::Number;
    }
    const int64_t scale = expo - static_cast<int64_t>(frac_end - frac_start);
    const int64_t magnitude = scale < 0 ? -scale : scale;
    // log2(10) < 3.33: 10^magnitude has under 3.33 * magnitude bits.
    if (static_cast<double>(magnitude) * 3.33 + mp_count_bits(&m.z) > static_cast<double>(kMaxBignumBits)) {
      why = "is past the 2^27 bits an exact number may have";
      return NumberSyntax::Unrepresentable;
    }
    mp_set_u32(&p.z, 10);
    mp_ok(mp_expt_n(&p.z, static_cast<int>(magnitude), &p.z));
    if (scale >= 0) {
      mp_ok(mp_mul(&m.z, &p.z, &m.z));
      out = vxs_from_mp(vm, &m.z);
    } else {
      out = vxs_make_ratio(vm, &m.z, &p.z);
    }
    return NumberSyntax::Number;
  }
  // strtod rounds correctly; the grammar above has already refused what
  // it would accept beyond R7RS (hex, inf, nan, leading space). It wants
  // a terminated copy.
  const std::string copy(r);
  return inexact(std::strtod(copy.c_str(), nullptr));
}

// The machine numbers' literals: 7u and 1.5f, as WGSL and C write them,
// and -3i32, as Rust does. WGSL's -3i is R7RS's imaginary number -3i, and
// R7RS reserves the unsigned 3i by making it no number at all, so an i32
// takes the long form and leaves i to complex numbers.
//
//   u, i32 an integer by the grammar above, any radix prefix (#xffu), in
//          the type's range: -1u is an error, as 1e500 is
//   f      a decimal or an integer, radix 10 only, since #x1f is 31; the
//          nearest f32 to the text, rounded once; +inf.0f and +nan.0f
//
// No exactness prefix: the suffix says what the number is. Text the
// grammar reads as a number is that number first, so in radix 16 "1f" is
// 31 and "ffu" is 255u.
NumberSyntax vxs_parse_number(VM &vm, std::string_view text, int radix, Value &out, std::string &why) {
  const NumberSyntax tower = parse_tower_number(vm, text, radix, out, why);
  if (tower != NumberSyntax::None || text.size() < 2) return tower;
  auto lower = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
  const size_t n = text.size();
  const bool i32 = n > 3 && lower(text[n - 3]) == 'i' && text[n - 2] == '3' && text[n - 1] == '2';
  const char suffix = i32 ? 'i' : lower(text.back());
  if (!i32 && suffix != 'u' && suffix != 'f') return NumberSyntax::None;  // 3i is no number
  const std::string_view body = text.substr(0, n - (i32 ? 3 : 1));
  size_t digits = 0;  // where the prefixes end
  while (digits + 1 < body.size() && body[digits] == '#') {
    const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(body[digits + 1])));
    if (c == 'e' || c == 'i') return NumberSyntax::None;
    if (suffix == 'f' && c != 'd') return NumberSyntax::None;
    digits += 2;
  }
  if (body.find('/') != std::string_view::npos) return NumberSyntax::None;
  if (suffix == 'f' && radix != 10 && digits == 0) return NumberSyntax::None;
  Value v;
  std::string body_why;
  const NumberSyntax b = parse_tower_number(vm, body, suffix == 'f' ? 10 : radix, v, body_why);
  if (b == NumberSyntax::None) return NumberSyntax::None;
  if (suffix == 'f') {
    if (b == NumberSyntax::Unrepresentable) {
      why = "is beyond the largest f32";
      return NumberSyntax::Unrepresentable;
    }
    float f;
    if (v.is_double() && !std::isfinite(v.as_double())) {
      f = static_cast<float>(v.as_double());  // +inf.0f, -inf.0f, +nan.0f
    } else {
      const std::string t(body.substr(digits));
      f = std::strtof(t.c_str(), nullptr);  // the text's nearest float, one rounding
      if (std::isinf(f)) {
        why = "is beyond the largest f32";
        return NumberSyntax::Unrepresentable;
      }
    }
    out = Value::from_f32(f);
    return NumberSyntax::Number;
  }
  if (b == NumberSyntax::Unrepresentable || !vxs_is_exact_integer(v)) return NumberSyntax::None;
  const bool is_signed = suffix == 'i';
  if (!v.is_int() || v.as_int() < (is_signed ? INT32_MIN : 0) ||
      v.as_int() > (is_signed ? INT32_MAX : static_cast<int64_t>(UINT32_MAX))) {
    why = is_signed ? "is outside the i32 range" : "is outside the u32 range";
    return NumberSyntax::Unrepresentable;
  }
  out = is_signed ? Value::from_i32(static_cast<int32_t>(v.as_int()))
                  : Value::from_u32(static_cast<uint32_t>(v.as_int()));
  return NumberSyntax::Number;
}

// --- eqv? and equal? (R7RS 6.1) -------------------------------------
// eqv? is true when no program could tell its arguments apart. Every
// immediate value has exactly one representation (fixnums are canonical,
// and from_double turns every NaN into the one canonical NaN), so for
// immediates eqv? is identity of the 64 bits. That makes 2 and 2.0
// different, as R7RS says, since exact? tells them apart; and 0.0 and
// -0.0, since (/ 1 x) does. = is the predicate that compares numbers by
// value. These used to compare a fixnum and a flonum by value, each in
// its own copy: (memv 2 '(2.0)) found 2.0 while (eqv? 2 2.0) was #f, and
// (equal? 1 1.0) was #t. Bignums compare by value (and rationals will).
static inline bool values_eqv(Value a, Value b) {
  if (a.raw == b.raw) return true;
  // Two bignums are eqv? when their values are; by the fixnum invariant a
  // bignum is never eqv? to a fixnum.
  if (Heap::is_bignum(a) && Heap::is_bignum(b)) return mp_cmp(vxs_mp(a), vxs_mp(b)) == MP_EQ;
  if (Heap::is_ratio(a) && Heap::is_ratio(b)) {
    const ObjRatio *x = a.as_ptr<ObjRatio>(), *y = b.as_ptr<ObjRatio>();
    return mp_cmp(&x->num, &y->num) == MP_EQ && mp_cmp(&x->den, &y->den) == MP_EQ;
  }
  return false;
}

// equal?: eqv?, extended through pairs, vectors, strings and bytevectors.
// The cdr is followed in a loop, so a long list costs no C++ frames.
static bool values_equal(Value a, Value b) {
  for (;;) {
    if (values_eqv(a, b)) return true;
    if (Heap::is_cons(a) && Heap::is_cons(b)) {
      if (!values_equal(Heap::car(a), Heap::car(b))) return false;
      a = Heap::cdr(a);
      b = Heap::cdr(b);
      continue;
    }
    if (Heap::is_string(a) && Heap::is_string(b))
      return a.as_ptr<ObjString>()->view() == b.as_ptr<ObjString>()->view();
    if (Heap::is_vector(a) && Heap::is_vector(b)) {
      ObjVector *va = a.as_ptr<ObjVector>();
      ObjVector *vb = b.as_ptr<ObjVector>();
      if (va->size != vb->size) return false;
      for (uint32_t i = 0; i < va->size; ++i)
        if (!values_equal(va->get(i), vb->get(i))) return false;
      return true;
    }
    if (Heap::is_bytes(a) && Heap::is_bytes(b))
      return a.as_ptr<ObjBytes>()->data == b.as_ptr<ObjBytes>()->data;
    return false;
  }
}

bool vxs_equal(Value a, Value b) { return values_equal(a, b); }

static Value subr_equal(VM &, uint32_t, Value *args) {
  return Value::from_bool(values_equal(args[0], args[1]));
}

// A hash that agrees with equal?, for an equal? map's index: it walks what
// equal? walks, and hashes everything else as eqv? compares it. The walk
// stops after EQUAL_HASH_NODES nodes, so a long key costs a bounded hash
// and a deep one a bounded C++ recursion; keys that agree on their first
// nodes then share a hash, and equal? tells them apart.
static constexpr int EQUAL_HASH_NODES = 256;

static uint64_t equal_hash_mix(uint64_t h, uint64_t x) { return ObjMap::KeyHash{}(h ^ x) + 0x9e3779b97f4a7c15ULL; }

static uint64_t equal_hash_walk(Value v, uint64_t h, int &budget) {
  for (;;) {
    if (--budget < 0) return h;
    if (Heap::is_cons(v)) {
      h = equal_hash_walk(Heap::car(v), equal_hash_mix(h, 1), budget);
      v = Heap::cdr(v);
      continue;
    }
    if (Heap::is_string(v))
      return equal_hash_mix(h, std::hash<std::string_view>{}(v.as_ptr<ObjString>()->view()));
    if (Heap::is_vector(v)) {
      const ObjVector *vec = v.as_ptr<ObjVector>();
      h = equal_hash_mix(h, 2 + vec->size);
      for (uint32_t i = 0; i < vec->size && budget > 0; ++i) h = equal_hash_walk(vec->get(i), h, budget);
      return h;
    }
    if (Heap::is_bytes(v)) {
      const std::vector<uint8_t> &d = v.as_ptr<ObjBytes>()->data;
      return equal_hash_mix(h, std::hash<std::string_view>{}(
                                   std::string_view(reinterpret_cast<const char *>(d.data()), d.size())));
    }
    if (const Obj *n = ObjMap::number_key(v)) return equal_hash_mix(h, ObjMap::number_hash(n));
    return equal_hash_mix(h, v.raw);
  }
}

uint64_t vxs_equal_hash(Value v) {
  int budget = EQUAL_HASH_NODES;
  return equal_hash_walk(v, 0, budget);
}

// --- generic arithmetic ----------------------------------------------
// The primitives keep a fast path for fixnums and flonums, which is where
// nearly all arithmetic happens, and come here when a bignum is involved.
// Any flonum makes the result inexact, as R7RS says.

enum class ArithOp { Add, Sub, Mul };

// The machine numbers (u32, i32, f32) have their own arithmetic, defined
// further down with the rest of their support.
static Value machine_arith(VM &vm, uint32_t argc, Value *args, char op, const char *who);
static bool machine_type_of(VM &vm, const char *who, uint32_t argc, Value *args, uint64_t &type,
                            bool m31_ok = false);
static int machine_compare(Value a, Value b);
static bool any_machine(uint32_t argc, Value *args);
static bool any_m31(uint32_t argc, Value *args);

static Value exact_arith(VM &vm, Value a, Value b, ArithOp op) {
  if (a.is_int() && b.is_int()) {
    int64_t r;
    bool wrapped = op == ArithOp::Add ? __builtin_add_overflow(a.as_int(), b.as_int(), &r)
                 : op == ArithOp::Sub ? __builtin_sub_overflow(a.as_int(), b.as_int(), &r)
                                      : __builtin_mul_overflow(a.as_int(), b.as_int(), &r);
    if (!wrapped) return vxs_integer(vm, r);
  }
  // Computed before anything is allocated, so a and b need no rooting
  // while vxs_from_mp allocates the result.
  MpTemp ta, tb, r;
  const mp_int *x = vxs_as_mp(a, ta), *y = vxs_as_mp(b, tb);
  mp_ok(op == ArithOp::Add ? mp_add(x, y, &r.z)
        : op == ArithOp::Sub ? mp_sub(x, y, &r.z)
                             : mp_mul(x, y, &r.z));
  return vxs_from_mp(vm, &r.z);
}

// a op b for exact numbers, at least one a ratio: n/d op m/e over d*e.
static Value rational_arith(VM &vm, Value a, Value b, ArithOp op) {
  MpTemp ant, adt, bnt, bdt, n, d, t;
  const mp_int *an, *ad, *bn, *bd;
  vxs_as_ratio(a, an, ad, ant, adt);
  vxs_as_ratio(b, bn, bd, bnt, bdt);
  if (op == ArithOp::Mul) {
    mp_ok(mp_mul(an, bn, &n.z));
  } else {
    mp_ok(mp_mul(an, bd, &n.z));
    mp_ok(mp_mul(bn, ad, &t.z));
    mp_ok(op == ArithOp::Add ? mp_add(&n.z, &t.z, &n.z) : mp_sub(&n.z, &t.z, &n.z));
  }
  mp_ok(mp_mul(ad, bd, &d.z));
  return vxs_make_ratio(vm, &n.z, &d.z);
}

// a / b for exact numbers, b not zero.
static Value rational_div(VM &vm, Value a, Value b) {
  if (a.is_int() && b.is_int() && a.as_int() % b.as_int() == 0)
    return vxs_integer(vm, a.as_int() / b.as_int());  // -2^47 / -1 leaves the fixnums
  MpTemp ant, adt, bnt, bdt, n, d;
  const mp_int *an, *ad, *bn, *bd;
  vxs_as_ratio(a, an, ad, ant, adt);
  vxs_as_ratio(b, bn, bd, bnt, bdt);
  mp_ok(mp_mul(an, bd, &n.z));
  mp_ok(mp_mul(ad, bn, &d.z));
  return vxs_make_ratio(vm, &n.z, &d.z);
}

static Value num_arith(VM &vm, Value a, Value b, ArithOp op) {
  if (vxs_is_exact_integer(a) && vxs_is_exact_integer(b)) return exact_arith(vm, a, b, op);
  if (vxs_is_exact(a) && vxs_is_exact(b)) return rational_arith(vm, a, b, op);
  double x = vxs_as_num(a), y = vxs_as_num(b);
  return Value::from_double(op == ArithOp::Add ? x + y : op == ArithOp::Sub ? x - y : x * y);
}

// (op a0 a1 ...) folded left, for argument lists that hold a bignum.
static Value num_fold(VM &vm, uint32_t argc, Value *args, ArithOp op) {
  Value acc = args[0];
  for (uint32_t i = 1; i < argc; ++i) acc = num_arith(vm, acc, args[i], op);
  return acc;
}

// The general path of + - and *, for argc >= 1: (op a b c) is
// (op (op a b) c), as with the binary operation. Fixnums fold in int64
// while no step wraps, and flonums in double starting from the first
// argument; any other mix folds one num_arith step at a time. These used
// to start + from 0.0, so (+ -0.0) was 0.0, and to convert every argument
// to a double first, which rounds a product of fixnums before it is done.
// Each step is checked: the int64 product of (* 65536 65536 65536 65536)
// wraps to 0 only at its fourth factor, past any test at the end.
static Value arith_fold(VM &vm, uint32_t argc, Value *args, ArithOp op, const char *who) {
  bool all_int = true, all_double = true;
  for (uint32_t i = 0; i < argc; ++i) {
    if (!vxs_is_number(args[i])) {
      if (any_machine(argc, args) || any_m31(argc, args))
        return machine_arith(vm, argc, args, op == ArithOp::Add ? '+' : op == ArithOp::Sub ? '-' : '*', who);
      return vm.numeric_contract(who, args[i]);
    }
    all_int = all_int && args[i].is_int();
    all_double = all_double && args[i].is_double();
  }
  if (all_int) {
    int64_t acc = args[0].as_int();
    bool wrapped = false;
    for (uint32_t i = 1; i < argc && !wrapped; ++i) {
      const int64_t x = args[i].as_int();
      wrapped = op == ArithOp::Add ? __builtin_add_overflow(acc, x, &acc)
              : op == ArithOp::Sub ? __builtin_sub_overflow(acc, x, &acc)
                                   : __builtin_mul_overflow(acc, x, &acc);
    }
    if (!wrapped) return vxs_integer(vm, acc);
  } else if (all_double) {
    double acc = args[0].as_double();
    for (uint32_t i = 1; i < argc; ++i) {
      const double x = args[i].as_double();
      acc = op == ArithOp::Add ? acc + x : op == ArithOp::Sub ? acc - x : acc * x;
    }
    return Value::from_double(acc);
  }
  return num_fold(vm, argc, args, op);
}


static Value exact_negate(VM &vm, Value a) {
  if (a.is_int()) return vxs_integer(vm, -a.as_int());
  if (Heap::is_ratio(a)) {
    MpTemp n, d;
    mp_ok(mp_neg(&a.as_ptr<ObjRatio>()->num, &n.z));
    mp_ok(mp_copy(&a.as_ptr<ObjRatio>()->den, &d.z));
    return vxs_make_ratio(vm, &n.z, &d.z);
  }
  MpTemp r;
  mp_ok(mp_neg(vxs_mp(a), &r.z));
  return vxs_from_mp(vm, &r.z);
}

// The order of two numbers: -1, 0 or 1, or 2 if either is a NaN.
//
// Two immediates compare as doubles, which is exact: every fixnum is one.
// Two exact numbers compare exactly, and so do an exact one and a flonum,
// in the exact direction. R7RS asks that =
// and < be transitive and points out that converting to inexact is not:
// with big = 2^1000, (= (- (inexact big) 1) (inexact big)) and
// (= (inexact big) (+ big 1)) would both hold. The flonum is converted
// instead, which is exact for a finite one.
// --- rationalize (R7RS 6.2.6) ---------------------------------------------

// A finite double as n/d, d > 0, not necessarily reduced; no allocation.
static void double_to_mp_ratio(double x, mp_int *n, mp_int *d) {
  int e;
  const double f = std::frexp(x, &e);  // x = f * 2^e, |f| in [0.5, 1)
  mp_set_i64(n, static_cast<int64_t>(std::ldexp(f, 53)));
  mp_set_u32(d, 1);
  const int k = e - 53;
  if (k >= 0) mp_ok(mp_mul_2d(n, k, n));
  else mp_ok(mp_mul_2d(d, -k, d));
}

// An exact number or a finite double as n/d, d > 0.
static void rational_parts(Value v, mp_int *n, mp_int *d) {
  if (v.is_double()) {
    double_to_mp_ratio(v.as_double(), n, d);
    return;
  }
  MpTemp nt, dt;
  const mp_int *pn, *pd;
  vxs_as_ratio(v, pn, pd, nt, dt);
  mp_ok(mp_copy(pn, n));
  mp_ok(mp_copy(pd, d));
}

// The simplest rational in [pn/pd, qn/qd], 0 < p <= q, denominators
// positive: the one with the smallest denominator, which is unique. The two
// ends' continued fractions are taken together while they agree; where
// they part, the simplest term between them ends it. Overwrites its
// arguments. Iterative, since a continued fraction can be long.
static void simplest_rational(mp_int *pn, mp_int *pd, mp_int *qn, mp_int *qd,
                              mp_int *outn, mp_int *outd) {
  std::vector<std::unique_ptr<MpTemp>> terms;
  MpTemp a, r, b, t;
  for (;;) {
    mp_ok(mp_div(pn, pd, &a.z, &r.z));  // a = floor(p): p is positive
    terms.push_back(std::make_unique<MpTemp>());
    mp_int *term = &terms.back()->z;
    if (mp_iszero(&r.z)) {  // p is an integer: p itself
      mp_ok(mp_copy(&a.z, term));
      break;
    }
    mp_ok(mp_div(qn, qd, &b.z, nullptr));
    if (mp_cmp(&a.z, &b.z) == MP_LT) {  // an integer lies in (p, q]
      mp_ok(mp_add_d(&a.z, 1, term));
      break;
    }
    mp_ok(mp_copy(&a.z, term));
    // p, q := 1/(q - a), 1/(p - a): q - a = (qn - a qd)/qd, p - a = r/pd.
    mp_ok(mp_mul(&a.z, qd, &t.z));
    mp_ok(mp_sub(qn, &t.z, &t.z));
    mp_exch(pn, qd);  // pn = qd
    mp_exch(qn, pd);  // qn = pd
    mp_ok(mp_copy(&t.z, pd));
    mp_ok(mp_copy(&r.z, qd));
  }
  // Fold back: x = t_i + 1/x, so (n, d) := (t_i n + d, n).
  mp_ok(mp_copy(&terms.back()->z, outn));
  mp_set_u32(outd, 1);
  for (size_t i = terms.size() - 1; i-- > 0;) {
    mp_ok(mp_mul(&terms[i]->z, outn, &t.z));
    mp_ok(mp_add(&t.z, outd, &t.z));
    mp_exch(outn, outd);
    mp_exch(outn, &t.z);
  }
}

static int mp_sign_of(int c) { return c == MP_LT ? -1 : c == MP_GT ? 1 : 0; }

enum class Rounding { Floor, Ceiling, Truncate, Round };

// The log of a positive exact integer of any size: past 1000 bits, of its
// top 64 bits, plus the shift times log 2.
static double mp_log(const mp_int *z) {
  const int bits = mp_count_bits(z);
  if (bits <= 1000) return std::log(vxs_bignum_to_double(z));
  const int shift = bits - 64;
  MpTemp top;
  mp_ok(mp_div_2d(z, shift, &top.z, nullptr));
  return std::log(vxs_bignum_to_double(&top.z)) + shift * std::log(2.0);
}

// A ratio rounded to an integer. mp_div truncates toward zero, leaving a
// remainder with the numerator's sign; floor, ceiling and round adjust
// from there, round taking a half to even.
static Value ratio_round(VM &vm, Value v, Rounding mode) {
  const ObjRatio *r = v.as_ptr<ObjRatio>();
  MpTemp q, rem;
  mp_ok(mp_div(&r->num, &r->den, &q.z, &rem.z));  // rem != 0: v is no integer
  const bool neg = mp_isneg(&r->num);
  bool away = false;  // one step further from zero than truncation
  switch (mode) {
    case Rounding::Floor:    away = neg; break;
    case Rounding::Ceiling:  away = !neg; break;
    case Rounding::Truncate: away = false; break;
    case Rounding::Round: {
      MpTemp twice;
      mp_ok(mp_abs(&rem.z, &twice.z));
      mp_ok(mp_mul_2(&twice.z, &twice.z));
      const int c = mp_cmp(&twice.z, &r->den);
      away = c == MP_GT || (c == MP_EQ && mp_isodd(&q.z));
      break;
    }
  }
  if (away) mp_ok(neg ? mp_sub_d(&q.z, 1, &q.z) : mp_add_d(&q.z, 1, &q.z));
  return vxs_from_mp(vm, &q.z);
}

// num/den (den > 0) against a finite double, exactly and without
// allocating: d = m * 2^k with m an integer, so compare num * 2^-k with
// den * m, or num with den * m * 2^k.
static int compare_exact_double(const mp_int *num, const mp_int *den, double d) {
  int e;
  const double f = std::frexp(d, &e);
  MpTemp m, lhs, rhs;
  mp_set_i64(&m.z, static_cast<int64_t>(std::ldexp(f, 53)));
  const int k = e - 53;
  mp_ok(mp_mul(den, &m.z, &rhs.z));
  if (k >= 0) {
    mp_ok(mp_mul_2d(&rhs.z, k, &rhs.z));
    return mp_sign_of(mp_cmp(num, &rhs.z));
  }
  mp_ok(mp_mul_2d(num, -k, &lhs.z));
  return mp_sign_of(mp_cmp(&lhs.z, &rhs.z));
}

static int num_compare(Value a, Value b) {
  if (a.is_immediate_number() && b.is_immediate_number()) {
    double x = a.as_immediate_real(), y = b.as_immediate_real();
    return x < y ? -1 : x > y ? 1 : x == y ? 0 : 2;
  }
  if (vxs_is_exact_integer(a) && vxs_is_exact_integer(b)) {
    MpTemp ta, tb;
    return mp_sign_of(mp_cmp(vxs_as_mp(a, ta), vxs_as_mp(b, tb)));
  }
  if (vxs_is_exact(a) && vxs_is_exact(b)) {
    // n/d against m/e: n*e against m*d, the denominators being positive.
    MpTemp ant, adt, bnt, bdt, x, y;
    const mp_int *an, *ad, *bn, *bd;
    vxs_as_ratio(a, an, ad, ant, adt);
    vxs_as_ratio(b, bn, bd, bnt, bdt);
    mp_ok(mp_mul(an, bd, &x.z));
    mp_ok(mp_mul(bn, ad, &y.z));
    return mp_sign_of(mp_cmp(&x.z, &y.z));
  }
  // One exact (a bignum or a ratio), one flonum.
  const bool flip = a.is_double();
  const Value exact = flip ? b : a;
  const double d = (flip ? a : b).as_double();
  if (std::isnan(d)) return 2;
  int c;
  if (std::isinf(d)) {
    c = d > 0 ? -1 : 1;
  } else {
    MpTemp nt, dt;
    const mp_int *n, *den;
    vxs_as_ratio(exact, n, den, nt, dt);
    c = compare_exact_double(n, den, d);
  }
  return flip ? -c : c;
}

template <typename Holds>
static Value compare_chain(VM &vm, const char *who, uint32_t argc, Value *args, Holds holds) {
  // Two fixnums or flonums: the common case, compared as doubles (exact,
  // since every fixnum is one), with no NaN case needed: a comparison with
  // a NaN is false, and so is every holds() of the 2 it would give.
  if (argc == 2 && args[0].is_immediate_number() && args[1].is_immediate_number()) {
    double x = args[0].as_immediate_real(), y = args[1].as_immediate_real();
    return Value::from_bool(x == x && y == y && holds(x < y ? -1 : x > y ? 1 : 0));
  }
  // m31 has = and no order.
  if (any_m31(argc, args)) {
    if (std::strcmp(who, "=") != 0)
      return vm.contract_violation(who, "m31 has no order, got " + vm.format_value(args[0]) +
                                            (argc > 1 ? " and " + vm.format_value(args[1]) : ""));
    uint64_t type;
    if (!machine_type_of(vm, who, argc, args, type, true)) return Value::unspecified();
    for (uint32_t i = 1; i < argc; ++i)
      if (args[i] != args[0]) return Value::boolean_false();
    return Value::boolean_true();
  }
  if (any_machine(argc, args)) {
    uint64_t type;
    if (!machine_type_of(vm, who, argc, args, type)) return Value::unspecified();
    for (uint32_t i = 1; i < argc; ++i) {
      int c = machine_compare(args[i - 1], args[i]);
      if (c == 2 || !holds(c)) return Value::boolean_false();
    }
    return Value::boolean_true();
  }
  for (uint32_t i = 0; i < argc; ++i)
    if (!vxs_is_number(args[i])) return vm.numeric_contract(who, args[i]);
  for (uint32_t i = 1; i < argc; ++i) {
    int c = num_compare(args[i - 1], args[i]);
    if (c == 2 || !holds(c)) return Value::boolean_false();
  }
  return Value::boolean_true();
}

// --- integer operands -----------------------------------------------
// An operand of an integer operation: even?, quotient, gcd, the bitwise
// family, ash. R7RS asks for an integer, exact or inexact, so a flonum has
// to be whole. These used to truncate whatever they were given: (even? 2.5)
// was #t and (quotient 7.5 2) was 3.
struct IntOperand {
  bool exact;
  bool big;   // a bignum: read it with vxs_mp, not i
  int64_t i;  // the value, when a fixnum (a flonum's saturates; use d)
  double d;   // the value as a double, exact or not
};

static bool integer_operand(VM &vm, Value v, const char *who, IntOperand &out) {
  if (v.is_int()) {
    out = {true, false, v.as_int(), static_cast<double>(v.as_int())};
    return true;
  }
  if (Heap::is_bignum(v)) {
    out = {true, true, 0, vxs_as_num(v)};
    return true;
  }
  if (v.is_double()) {
    double d = v.as_double();
    if (std::isfinite(d) && d == std::floor(d)) {
      out = {false, false, v.as_int(), d};
      return true;
    }
  }
  vm.contract_violation(who, "expected an integer, got " + vm.format_value(v));
  return false;
}

// An integer operand as an mp_int to read. A whole flonum becomes its exact
// value: the bitwise family takes one as the integer it names, as indices
// do for now.
static const mp_int *operand_mp(Value v, MpTemp &tmp) {
  if (v.is_double()) {
    vxs_double_to_mp(v.as_double(), &tmp.z);
    return &tmp.z;
  }
  return vxs_as_mp(v, tmp);
}


static double gcd_double(double a, double b) {
  a = std::fabs(a);
  b = std::fabs(b);
  while (b != 0.0) {
    double t = std::fmod(a, b);
    a = b;
    b = t;
  }
  return a;
}

enum class IntDiv { Quotient, Remainder, Modulo };

// quotient, remainder and modulo. Exact operands give an exact result; an
// inexact one gives an inexact result, as R7RS says.
static Value integer_division(VM &vm, Value *args, const char *who, IntDiv op) {
  IntOperand a, b;
  if (!integer_operand(vm, args[0], who, a) || !integer_operand(vm, args[1], who, b))
    return Value::unspecified();
  if (b.d == 0.0) return vm.contract_violation(who, "division by zero");
  if (a.exact && b.exact && !a.big && !b.big) {
    int64_t q = a.i / b.i, r = a.i % b.i;  // fixnums: neither can overflow
    if (op == IntDiv::Quotient) return vxs_integer(vm, q);  // -2^47 / -1 is not a fixnum
    if (op == IntDiv::Modulo && r != 0 && ((r < 0) != (b.i < 0))) r += b.i;
    return Value::from_int(r);
  }
  if (a.exact && b.exact) {
    MpTemp ta, tb, q, r;
    const mp_int *x = vxs_as_mp(args[0], ta), *y = vxs_as_mp(args[1], tb);
    mp_ok(mp_div(x, y, &q.z, &r.z));  // truncating: r has the sign of x
    if (op == IntDiv::Quotient) return vxs_from_mp(vm, &q.z);
    if (op == IntDiv::Modulo && !mp_iszero(&r.z) && (mp_isneg(&r.z) != mp_isneg(y)))
      mp_ok(mp_add(&r.z, y, &r.z));
    return vxs_from_mp(vm, &r.z);
  }
  double r = std::fmod(a.d, b.d);  // exact, with the sign of a
  if (op == IntDiv::Quotient) return Value::from_double(std::round((a.d - r) / b.d));
  if (op == IntDiv::Modulo && r != 0.0 && ((r < 0.0) != (b.d < 0.0))) r += b.d;
  return Value::from_double(r);
}

// --- machine numbers: u32, i32 and f32 -----------------------------
// The scalar types of the GPU targets (vx_value.h). Arithmetic stays
// within one type: u32 and i32 wrap, as WGSL defines them (two's
// complement for i32), and f32 computes in f64 and rounds, which is
// correctly rounded for + - * / and sqrt (53 >= 2*24 + 2). Mixing two
// types, or a machine number with an exact number or a flonum, is an
// error that says what to write instead.
//
// They are opt-in: nothing in the tower produces one, and a typed view
// reads as an exact integer or a flonum. A program meets them only by
// writing 7u, -3i32 or 1.5f, or by converting with (u32 x), (i32 x) or
// (f32 x).

static const char *machine_name(uint64_t type) {
  return type == Value::MACHINE_U32 ? "u32" : type == Value::MACHINE_I32 ? "i32"
       : type == Value::MACHINE_F32 ? "f32" : "m31";
}

// What kind of number v is, for a message about two that don't mix.
static std::string number_kind(Value v) {
  if (v.has_machine_tag()) return machine_name(v.machine_type());
  if (vxs_is_exact_integer(v)) return "exact integer";
  if (Heap::is_ratio(v)) return "exact rational";
  return "flonum";
}

// x converted to a u32 (is_signed false) or an i32: its integer value,
// which must be in the type's range. With truncate, a flonum, an f32 or a
// ratio is first truncated toward zero, as WGSL's u32(x) and i32(x) do;
// without it, x must already be an integer. False if x has no such value.
static bool machine_int_of(Value x, bool is_signed, bool truncate, int64_t &out) {
  const int64_t lo = is_signed ? INT32_MIN : 0, hi = is_signed ? INT32_MAX : UINT32_MAX;
  int64_t v;
  if (x.is_int()) {
    v = x.as_int();
  } else if (x.is_u32()) {
    v = x.as_u32();
  } else if (x.is_i32()) {
    v = x.as_i32();
  } else if (Heap::is_bignum(x)) {
    return false;  // outside both ranges
  } else if (Heap::is_ratio(x)) {
    if (!truncate) return false;  // a ratio is never an integer
    const ObjRatio *r = x.as_ptr<ObjRatio>();
    MpTemp q, rem;
    mp_ok(mp_div(&r->num, &r->den, &q.z, &rem.z));  // truncates toward zero
    if (mp_count_bits(&q.z) > 40) return false;
    v = mp_get_i64(&q.z);
  } else if (x.is_double() || x.is_f32()) {
    double d = x.is_double() ? x.as_double() : static_cast<double>(x.as_f32());
    if (!std::isfinite(d)) return false;
    if (truncate) d = std::trunc(d);
    else if (d != std::floor(d)) return false;
    if (d < static_cast<double>(lo) || d > static_cast<double>(hi)) return false;
    v = static_cast<int64_t>(d);
  } else {
    return false;
  }
  if (v < lo || v > hi) return false;
  out = v;
  return true;
}

// The f32 nearest x, ties to even, for any number. A u32, an i32 and a
// flonum convert with one rounding. An exact number goes through the
// nearest double, and that second rounding is wrong only when the double
// falls exactly halfway between two floats while x does not: then which
// side of it x lies on decides.
static float f32_of(Value x) {
  if (x.is_f32()) return x.as_f32();
  if (x.is_u32()) return static_cast<float>(x.as_u32());
  if (x.is_i32()) return static_cast<float>(x.as_i32());
  if (x.is_double()) return static_cast<float>(x.as_double());
  const double d = vxs_as_num(x);
  const float f = static_cast<float>(d);
  if (!std::isfinite(d) || static_cast<double>(f) == d) return f;
  // The floats either side of d, as doubles; past the largest float, the
  // upper one is 2^128, where rounding to an infinity begins.
  const double near = std::isinf(f) ? (d > 0 ? FLT_MAX : -FLT_MAX) : static_cast<double>(f);
  const double far_f = static_cast<double>(std::nextafter(static_cast<float>(near), d > near ? INFINITY : -INFINITY));
  const double far = std::isinf(far_f) ? std::copysign(std::ldexp(1.0, 128), d) : far_f;
  const double lo = std::min(near, far), hi = std::max(near, far);
  if (d - lo != hi - d) return f;  // not a tie, so f is right
  const int c = num_compare(x, Value::from_double(d));
  if (c == 0) return f;  // a true tie: the cast took it to even
  const double pick = c > 0 ? hi : lo;
  return std::fabs(pick) >= std::ldexp(1.0, 128) ? static_cast<float>(std::copysign(INFINITY, pick))
                                                  : static_cast<float>(pick);
}

// x converted exactly to the machine type, or false: a u32 or i32 needs an
// integer in range, an f32 a value that a float holds without rounding.
// What the mixing error offers as a literal to write.
static bool machine_exactly(Value x, uint64_t type, Value &out) {
  // Another machine type, or an m31 element, which has no literal: the
  // conversion is the advice.
  if (x.has_machine_tag() || type == Value::MACHINE_M31) return false;
  if (type == Value::MACHINE_F32) {
    const float f = f32_of(x);
    if (!std::isfinite(f) || num_compare(x, Value::from_double(f)) != 0) return false;
    out = Value::from_f32(f);
    return true;
  }
  int64_t v;
  if (!vxs_is_exact_integer(x) || !machine_int_of(x, type == Value::MACHINE_I32, false, v)) return false;
  out = type == Value::MACHINE_I32 ? Value::from_i32(static_cast<int32_t>(v)) : Value::from_u32(static_cast<uint32_t>(v));
  return true;
}

// The error for arguments that are not all of the machine type `type`:
// names the first one that isn't, and what to write instead.
//   +: contract violation, u32 and exact integer don't mix in (+ 0u 0); write 0u or (u32 0)
static Value machine_mix(VM &vm, const char *who, uint32_t argc, Value *args, uint64_t type) {
  uint32_t k = 0;
  while (k < argc && args[k].has_machine_tag() && args[k].machine_type() == type) ++k;
  const Value bad = args[k];
  if (!bad.has_machine_tag() && !vxs_is_number(bad)) return vm.numeric_contract(who, bad);
  std::string call = std::string("(") + who;
  for (uint32_t i = 0; i < argc; ++i) call += " " + vm.format_value(args[i]);
  call += ")";
  // What to write instead, unless one side is an m31 element, which
  // converts to nothing else and from nothing but an exact number.
  std::string fix;
  if (!bad.is_m31() && (type != Value::MACHINE_M31 || vxs_is_exact(bad))) {
    fix = "; write ";
    Value lit;
    if (machine_exactly(bad, type, lit)) fix += vm.format_value(lit) + " or ";
    fix += std::string("(") + machine_name(type) + " " + vm.format_value(bad) + ")";
  }
  return vm.contract_violation(who, std::string(machine_name(type)) + " and " + number_kind(bad) +
                                        " don't mix in " + call + fix);
}

// The machine type every argument shares, or false after reporting the
// mix. The type is the first machine argument's.
// An m31 element is refused unless m31_ok: only + - * / and = take one.
static bool machine_type_of(VM &vm, const char *who, uint32_t argc, Value *args, uint64_t &type,
                            bool m31_ok) {
  uint32_t first = 0;
  while (!args[first].has_machine_tag()) ++first;  // the caller saw one
  type = args[first].machine_type();
  if (type == Value::MACHINE_M31 && !m31_ok) {
    vm.numeric_contract(who, args[first]);
    return false;
  }
  for (uint32_t i = 0; i < argc; ++i) {
    if (!args[i].has_machine_tag() || args[i].machine_type() != type) {
      machine_mix(vm, who, argc, args, type);
      return false;
    }
  }
  return true;
}

static inline Value machine_int(uint64_t type, uint32_t bits) {
  return type == Value::MACHINE_I32 ? Value::from_i32(static_cast<int32_t>(bits)) : Value::from_u32(bits);
}

// --- m31: the prime field of order p = 2^31 - 1 ----------------------
// An element is held as its representative in [0, p), so equal elements
// are equal bits, for eqv? and hashing. Products fit in 64 bits.
static constexpr uint32_t kM31 = Value::M31_P;

static inline uint32_t m31_add(uint32_t a, uint32_t b) { uint32_t s = a + b; return s >= kM31 ? s - kM31 : s; }
static inline uint32_t m31_sub(uint32_t a, uint32_t b) { return a >= b ? a - b : a + kM31 - b; }
static inline uint32_t m31_mul(uint32_t a, uint32_t b) {
  return static_cast<uint32_t>((static_cast<uint64_t>(a) * b) % kM31);
}
// a^e for e >= 0, by squaring.
static inline uint32_t m31_pow(uint32_t a, uint64_t e) {
  uint32_t r = 1;
  while (e) {
    if (e & 1) r = m31_mul(r, a);
    a = m31_mul(a, a);
    e >>= 1;
  }
  return r;
}
// The inverse of a nonzero a: a^(p-2), by Fermat.
static inline uint32_t m31_inv(uint32_t a) { return m31_pow(a, kM31 - 2); }

// n mod p, in [0, p), for an exact integer n.
static uint32_t m31_reduce(Value n) {
  if (n.is_int()) {
    const int64_t r = n.as_int() % static_cast<int64_t>(kM31);
    return static_cast<uint32_t>(r < 0 ? r + kM31 : r);
  }
  MpTemp p, r;
  mp_set_u32(&p.z, kM31);
  mp_ok(mp_mod(vxs_mp(n), &p.z, &r.z));  // non-negative for a positive modulus
  return static_cast<uint32_t>(mp_get_u32(&r.z));
}

// The class of x in m31, if it has one: an exact integer, a u32 or an i32
// reduces mod p; a ratio n/d is n times the inverse of d, which exists
// unless p divides d. False, with why, otherwise.
static bool m31_of(Value x, uint32_t &out, std::string &why) {
  if (x.is_m31()) { out = x.as_m31(); return true; }
  if (x.is_u32()) { out = x.as_u32() % kM31; return true; }
  if (x.is_i32()) { out = m31_reduce(Value::from_int(x.as_i32())); return true; }
  if (vxs_is_exact_integer(x)) { out = m31_reduce(x); return true; }
  if (Heap::is_ratio(x)) {
    const ObjRatio *r = x.as_ptr<ObjRatio>();
    MpTemp p, n, d;
    mp_set_u32(&p.z, kM31);
    mp_ok(mp_mod(&r->num, &p.z, &n.z));
    mp_ok(mp_mod(&r->den, &p.z, &d.z));
    const uint32_t dn = static_cast<uint32_t>(mp_get_u32(&d.z));
    if (dn == 0) {
      why = "its denominator is a multiple of p = 2^31 - 1, so it has no class in m31";
      return false;
    }
    out = m31_mul(static_cast<uint32_t>(mp_get_u32(&n.z)), m31_inv(dn));
    return true;
  }
  why = "expected an exact number, got a " + number_kind(x);
  return false;
}

// + - * and / over m31 elements, folded left. (- x) is the additive
// inverse and (/ x) the multiplicative one; dividing by 0 is an error.
static Value m31_arith(VM &vm, uint32_t argc, Value *args, char op, const char *who) {
  const bool unary_inverse = argc == 1 && (op == '-' || op == '/');
  uint32_t acc = unary_inverse ? (op == '-' ? 0u : 1u) : args[0].as_m31();
  for (uint32_t i = unary_inverse ? 0 : 1; i < argc; ++i) {
    const uint32_t y = args[i].as_m31();
    switch (op) {
      case '+': acc = m31_add(acc, y); break;
      case '-': acc = m31_sub(acc, y); break;
      case '*': acc = m31_mul(acc, y); break;
      default:
        if (y == 0) return vm.contract_violation(who, "division by zero in m31");
        acc = m31_mul(acc, m31_inv(y));
    }
  }
  return Value::from_m31(acc);
}

static bool any_m31(uint32_t argc, Value *args) {
  for (uint32_t i = 0; i < argc; ++i)
    if (args[i].is_m31()) return true;
  return false;
}

// + - * and / over machine numbers of one type, folded left. (- x) is
// (- 0 x), and (/ x) is (/ 1 x). Integer division truncates toward zero,
// and dividing by zero is an error: WGSL returns the dividend there, a
// value the host refuses to make up. The most negative i32 divided by -1
// wraps to itself, as WGSL defines it.
static Value machine_arith(VM &vm, uint32_t argc, Value *args, char op, const char *who) {
  uint64_t type;
  if (!machine_type_of(vm, who, argc, args, type, true)) return Value::unspecified();
  if (type == Value::MACHINE_M31) return m31_arith(vm, argc, args, op, who);
  if (type == Value::MACHINE_F32) {
    // (- x) negates, so (- 0f) is -0f, where 0 - 0f would be 0f.
    if (argc == 1 && op == '-') return Value::from_f32(-args[0].as_f32());
    double acc = argc == 1 ? (op == '/' ? 1.0 : args[0].as_f32()) : args[0].as_f32();
    for (uint32_t i = argc == 1 && (op == '-' || op == '/') ? 0 : 1; i < argc; ++i) {
      const double y = args[i].as_f32();
      acc = static_cast<float>(op == '+' ? acc + y : op == '-' ? acc - y : op == '*' ? acc * y : acc / y);
    }
    return Value::from_f32(static_cast<float>(acc));
  }
  const bool is_signed = type == Value::MACHINE_I32;
  uint32_t acc = argc == 1 ? (op == '-' ? 0u : op == '/' ? 1u : args[0].machine_bits()) : args[0].machine_bits();
  for (uint32_t i = argc == 1 && (op == '-' || op == '/') ? 0 : 1; i < argc; ++i) {
    const uint32_t y = args[i].machine_bits();
    switch (op) {
      case '+': acc += y; break;  // unsigned arithmetic wraps; i32 shares its bits
      case '-': acc -= y; break;
      case '*': acc *= y; break;
      default:
        if (y == 0) return vm.contract_violation(who, std::string("division of a ") + machine_name(type) + " by zero");
        if (is_signed) {
          const int32_t a = static_cast<int32_t>(acc), b = static_cast<int32_t>(y);
          acc = (a == INT32_MIN && b == -1) ? acc : static_cast<uint32_t>(a / b);
        } else {
          acc /= y;
        }
    }
  }
  return machine_int(type, acc);
}

// -1, 0 or 1, or 2 if either is a NaN; a and b of one machine type.
static int machine_compare(Value a, Value b) {
  if (a.is_f32()) {
    const float x = a.as_f32(), y = b.as_f32();
    return x < y ? -1 : x > y ? 1 : x == y ? 0 : 2;
  }
  if (a.is_i32()) return (a.as_i32() > b.as_i32()) - (a.as_i32() < b.as_i32());
  return (a.as_u32() > b.as_u32()) - (a.as_u32() < b.as_u32());
}

static bool any_machine(uint32_t argc, Value *args) {
  for (uint32_t i = 0; i < argc; ++i)
    if (args[i].is_machine()) return true;
  return false;
}

// A one-argument real function at an f32: computed in f64 and rounded.
// Anything else that is not a number of the tower is refused. For the
// rounding functions (floor and the rest), a u32 or i32 is already whole.
static Value f32_unary(VM &vm, const char *who, Value x, double (*f)(double), bool ints_whole = false) {
  if (x.is_f32()) return Value::from_f32(static_cast<float>(f(x.as_f32())));
  if (ints_whole && x.is_machine()) return x;
  return vm.numeric_contract(who, x);
}

// quotient, remainder and modulo for two u32s or two i32s. remainder has
// the dividend's sign, as WGSL's % does; modulo the divisor's.
static Value machine_division(VM &vm, Value *args, const char *who, IntDiv op) {
  uint64_t type;
  if (!machine_type_of(vm, who, 2, args, type)) return Value::unspecified();
  if (type == Value::MACHINE_F32)
    return vm.contract_violation(who, "expected integers, got the f32 " + vm.format_value(args[0]));
  if (args[1].machine_bits() == 0)
    return vm.contract_violation(who, std::string("division of a ") + machine_name(type) + " by zero");
  if (type == Value::MACHINE_U32) {
    const uint32_t a = args[0].as_u32(), b = args[1].as_u32();
    return Value::from_u32(op == IntDiv::Quotient ? a / b : a % b);
  }
  const int32_t a = args[0].as_i32(), b = args[1].as_i32();
  if (b == -1) return Value::from_i32(op == IntDiv::Quotient ? static_cast<int32_t>(0u - static_cast<uint32_t>(a)) : 0);
  if (op == IntDiv::Quotient) return Value::from_i32(a / b);
  int32_t r = a % b;
  if (op == IntDiv::Modulo && r != 0 && ((r < 0) != (b < 0))) r += b;
  return Value::from_i32(r);
}

// bitwise-and, -ior, -xor and -not over u32s or i32s of one type: the
// operations on their 32 bits.
static Value machine_bitwise(VM &vm, uint32_t argc, Value *args, char op, const char *who) {
  uint64_t type;
  if (!machine_type_of(vm, who, argc, args, type)) return Value::unspecified();
  if (type == Value::MACHINE_F32)
    return vm.contract_violation(who, "expected integers, got the f32 " + vm.format_value(args[0]));
  uint32_t acc = args[0].machine_bits();
  if (op == '~') return machine_int(type, ~acc);
  for (uint32_t i = 1; i < argc; ++i) {
    const uint32_t y = args[i].machine_bits();
    acc = op == '&' ? acc & y : op == '|' ? acc | y : acc ^ y;
  }
  return machine_int(type, acc);
}

// (arithmetic-shift n count) for a u32 or i32 n and an exact count with
// |count| < 32: left shifts wrap, and a right shift is logical for a u32
// and arithmetic for an i32, as WGSL's >> is. A count of 32 or more is
// undefined in WGSL, and an error here.
static Value machine_shift(VM &vm, Value n, Value count) {
  const char *who = "arithmetic-shift";
  if (!n.is_u32() && !n.is_i32()) {
    if (n.is_f32()) return vm.contract_violation(who, "expected an integer, got the f32 " + vm.format_value(n));
    return vm.contract_violation(who, "the count is a machine number; write it as an exact integer, got " +
                                          vm.format_value(count));
  }
  if (!count.is_int() || count.as_int() <= -32 || count.as_int() >= 32)
    return vm.contract_violation(who, "a " + std::string(machine_name(n.machine_type())) +
                                          " shifts by an exact integer between -31 and 31, got " + vm.format_value(count));
  const int64_t c = count.as_int();
  const uint32_t bits = n.machine_bits();
  if (c >= 0) return machine_int(n.machine_type(), bits << c);
  if (n.is_u32()) return Value::from_u32(bits >> -c);
  return Value::from_i32(n.as_i32() >> -c);  // C++20: arithmetic
}

// --- unsigned 32-bit helpers ---------------------------------------
// Coerce any number to a u32 bit pattern: a negative fixnum is read as
// two's complement, a flonum is wrapped into [0, 2^32).
static inline uint32_t to_u32(Value v) {
  if (v.is_int()) return static_cast<uint32_t>(v.as_int());
  if (v.is_u32() || v.is_i32()) return v.machine_bits();
  if (v.is_f32()) v = Value::from_double(v.as_f32());
  if (Heap::is_bignum(v)) return mp_get_u32(vxs_mp(v));  // the low 32 bits, two's complement
  double d = vxs_as_num(v);
  double m = std::fmod(d, 4294967296.0);
  if (m < 0.0) m += 4294967296.0;
  return static_cast<uint32_t>(m);
}

// Return a u32 as an exact integer. Every u32 is a fixnum since fixnums
// became 48-bit; before, those above 2^31 were flonums.
static inline Value from_u32(uint32_t x) {
  return Value::from_int(x);
}

// Case-insensitive three-way compare, shared by the string-ci*? family.
// A free function rather than a local lambda: NativeSubrFn is a plain
// function pointer, so the subr lambdas below must stay capture-less —
// calling this by name costs nothing, capturing it would forbid the
// pointer conversion make_subr needs.
static int ci_compare(std::string_view a, std::string_view b) {
  size_t n = std::min(a.size(), b.size());
  for (size_t i = 0; i < n; ++i) {
    unsigned char ca = std::tolower(static_cast<unsigned char>(a[i]));
    unsigned char cb = std::tolower(static_cast<unsigned char>(b[i]));
    if (ca != cb) return ca < cb ? -1 : 1;
  }
  if (a.size() == b.size()) return 0;
  return a.size() < b.size() ? -1 : 1;
}

// Resolves the optional trailing port argument I/O primitives take
// (e.g. (display obj [port]), (read-char [port])) — falls back to the
// VM's current in/out port when absent, ignores a wrong-direction or
// closed port rather than crashing on it.
static std::ostream *resolve_out(VM &vm, uint32_t argc, Value *args, uint32_t port_arg_index) {
  if (argc > port_arg_index && Heap::is_port(args[port_arg_index])) {
    ObjPort *p = args[port_arg_index].as_ptr<ObjPort>();
    if (!p->is_input && !p->closed && p->out) return p->out;
  }
  return &vm.out_stream();
}

static std::istream *resolve_in(VM &vm, uint32_t argc, Value *args, uint32_t port_arg_index) {
  if (argc > port_arg_index && Heap::is_port(args[port_arg_index])) {
    ObjPort *p = args[port_arg_index].as_ptr<ObjPort>();
    if (p->is_input && !p->closed && p->in) return p->in;
  }
  return &vm.in_stream();
}

// The body of read and read-constant. `program` makes the strings
// immutable, as in program text (R7RS section 3.4).
// The text of one datum, taken from `is` and nothing past it: the
// whitespace and comments before it, then the datum. A list or a string
// ends at its closer; an atom ends where peek finds a delimiter, which is
// left in the stream. So nothing is ever read ahead, and a pipe or a
// terminal can be read a datum at a time.
//
// read used to take in the whole rest of the port, parse one datum from
// it and seek back. On a pipe it waited for end of file and the seek
// failed, so a second read saw end of file; on a file, reading datum by
// datum copied the rest of the file each time.
//
// This only finds where the datum ends; the Reader parses it, and reports
// whatever is wrong with it. It knows as much of the syntax as that takes:
// brackets, strings, ; comments, #\ chars, and the quote prefixes.
static void take_datum_text(std::istream &is, std::string &out) {
  constexpr int kEnd = std::char_traits<char>::eof();
  auto take = [&]() { char c = static_cast<char>(is.get()); out += c; return c; };
  auto delimiter = [](int c) {
    return c == kEnd || std::isspace(c) || c == '(' || c == ')' || c == '[' || c == ']' ||
           c == '{' || c == '}' || c == '"' || c == ';';
  };
  auto take_string_rest = [&]() {   // after the opening quote
    while (is.peek() != kEnd) {
      char c = take();
      if (c == '\\') { if (is.peek() != kEnd) take(); }
      else if (c == '"') return;
    }
  };
  auto take_char_rest = [&]() {     // after #\, as the Reader reads a char
    if (is.peek() == kEnd) return;
    if (std::isalpha(static_cast<unsigned char>(take())))
      while (is.peek() != kEnd && std::isalnum(is.peek())) take();
  };
  // Whitespace and comments.
  while (is.peek() != kEnd) {
    int c = is.peek();
    if (std::isspace(c)) take();
    else if (c == ';') { while (is.peek() != kEnd && is.peek() != '\n') take(); }
    else break;
  }
  if (is.peek() == kEnd) return;
  char c = take();
  if (c == '\'' || c == '`' || c == ',') {
    if (c == ',' && is.peek() == '@') take();
    take_datum_text(is, out);
    return;
  }
  if (c == '"') { take_string_rest(); return; }
  if (c == ')' || c == ']' || c == '}') return;   // the Reader says what is wrong
  bool open = c == '(' || c == '[' || c == '{';
  if (c == '#') {
    if (is.peek() == '\\') { take(); take_char_rest(); return; }
    if (is.peek() == '(' || is.peek() == '{') { take(); open = true; }
  }
  if (!open) {   // an atom
    while (!delimiter(is.peek())) take();
    return;
  }
  int depth = 1;
  while (depth > 0 && is.peek() != kEnd) {
    char d = take();
    if (d == '(' || d == '[' || d == '{') ++depth;
    else if (d == ')' || d == ']' || d == '}') --depth;
    else if (d == '"') take_string_rest();
    else if (d == ';') { while (is.peek() != kEnd && is.peek() != '\n') take(); }
    else if (d == '#' && is.peek() == '\\') { take(); take_char_rest(); }
  }
}

static Value read_datum(VM &vm, uint32_t argc, Value *args, bool program) {
  std::istream *is = resolve_in(vm, argc, args, 0);
  std::string s;
  take_datum_text(*is, s);
  // Covers quote_materialize below too, not just the read itself — it
  // recursively reallocates the whole parsed tree (every cons cell, not
  // just vector/map-shaped parts), and unlike the compiler's use of the
  // same function (implicitly covered by compile_top_level's GCGuard),
  // nothing here otherwise roots the freshly-read `form` between when
  // the reader's own internal guard releases and quote_materialize
  // finishes walking it.
  GCGuard guard(vm.heap);
  Reader reader(vm, s, program);
  // A malformed datum is an error the program can handle, like any other:
  // the ReaderError used to escape the subr and end the whole program, so
  // (read port) on "(1 2" or "1e500" could not be guarded. Its text has
  // been taken from the port, so the next read goes on after it, as an
  // input loop that skips a bad entry wants.
  Value form;
  try {
    form = reader.read_form();
  } catch (const ReaderError &e) {
    return vm.contract_violation("read", e.what());
  }
  if (form.is_eof()) return form;
  // read has no compilation pass of its own (unlike code, which goes
  // through the compiler's quote/quasiquote handling), so without this
  // a [...]/{...} in the input would come back as the inert
  // (vector ...)/(hash-map ...) call form the reader produces rather
  // than an actual vector/map — see quote_materialize's comment.
  return quote_materialize(vm, form);
}

// Formats a raised value for human consumption — used both to build an
// error-object's own display (indirectly, via error's construction
// below) and as RaiseEscape's fallback message, for whatever ends up
// seeing an uncaught raise (main.cpp's top-level catch, vx_wasm.cpp's).
// An error-object formats the way `error` always has (message, then
// each irritant write-formatted); any other raised value — (raise 'foo)
// is perfectly legal R7RS — just shows what it is.
static std::string format_raised_value(const VM &vm, Value v) {
  if (Heap::is_error_object(v)) {
    ObjVector *ov = v.as_ptr<ObjVector>();
    std::ostringstream oss;
    vm.display_value(ov->get(0), oss);
    for (uint32_t i = 1; i < ov->size; ++i) {
      oss << " " << vm.format_value(ov->get(i));
    }
    return "[Scheme Error] " + oss.str();
  }
  return "uncaught exception: " + vm.format_value(v);
}

// Raise from inside a generator primitive, by the same route `error`
// takes, so the text and the guard-ability match every other error.
[[noreturn]] static void generator_fault(VM &vm, const std::string &msg) {
  // THE NAIVE FORM, AND IT IS SAFE NOW -- which is the whole point of
  // Fresh, so this is left written the obvious way on purpose.
  //
  // This was a use-after-free. make_string's result is a bare C++
  // temporary, reachable from nothing while make_error_object allocates
  // the vector about to hold it; under --gc-stress it was collected there
  // every time, and format_raised_value then read it through
  // display_value. Guard malloc is what finally named it -- without a
  // sanitizer it was a SIGSEGV or a malloc freelist trap depending on what
  // had reused the memory, at a line that moved whenever anything else in
  // the program changed.
  //
  // Both allocators return Fresh now, so make_string's guard lives to the
  // end of THIS full-expression, which is past make_error_object's
  // allocation. Four lines of push/pop bookkeeping became none, and the
  // safety belongs to the compiler rather than to whoever reads this next.
  Rooted err(vm.heap, vm.heap.make_error_object(vm.heap.make_string(msg), {}));
  std::string text = format_raised_value(vm, err);
  vm.in_flight_raises.push_back(err);   // rooted by mark_roots from here
  throw RaiseEscape(text);
}

// erfc and its inverse, from lib/stat.wgsl — Press NR 3ed's low-order
// Chebyshev fit, and the Mimir Games inverse with one Newton refinement.
//
// Native for the same reason Threefry is: measurement. random-normal is
// inverse-CDF, so every normal draw evaluates inv_erf, which evaluates
// erfc, which is a nine-term Horner plus an exp. In bytecode that is the
// whole cost of a normal — bulk normals ran at ~1M/s against 185M/s for
// bulk uniforms, a 185x gap that is entirely this polynomial.
//
// The coefficients are duplicated from lib/vxs/dist.scm's erfc-coefficients,
// which layer 22 reads back out of the .wgsl text. This copy is pinned to
// that one by asserting the two agree across a range — the same chain of
// custody the native Threefry has to lib/vxs/threefry.scm.
static const double VXS_ERFC_C[9] = {
  1.00002368, 0.37409196, 0.09678418, -0.18628806, 0.27886807,
  -1.13520398, 1.48851587, -0.82215223, 0.17087277};

static inline double vxs_erfc(double x) {
  double z = std::fabs(x);
  double t = 2.0 / (2.0 + z);
  double acc = 0.0;
  for (int i = 8; i >= 0; --i) acc = VXS_ERFC_C[i] + t * acc;
  double ans = t * std::exp(-z * z - 1.26551223 + t * acc);
  return x >= 0.0 ? ans : 2.0 - ans;
}

static inline double vxs_inv_erfc(double x) {
  double pp = (x < 1.0) ? x : 2.0 - x;
  double t = std::sqrt(-2.0 * std::log(pp / 2.0));
  double r = -0.70711 * ((2.30753 + t * 0.27061) /
                         (1.0 + t * (0.99229 + t * 0.04481)) - t);
  double er = vxs_erfc(r) - pp;
  r += er / (1.12837916709551257 * std::exp(-r * r) - r * er);
  return x > 1.0 ? -r : r;
}

static inline double vxs_inv_erf(double x) { return vxs_inv_erfc(1.0 - x); }

// Read element i of a view as a double. Buffer reductions all need this
// and none of them should care whether the buffer is f32 or f64.
static inline double vxs_view_load(ObjView *v, size_t i) {
  const uint8_t *p = v->bytes.as_ptr<ObjBytes>()->data.data() + v->offset + i * v->stride;
  switch (v->elem) {
    case ElemType::F32: { float x;    std::memcpy(&x, p, 4); return static_cast<double>(x); }
    case ElemType::F64: { double x;   std::memcpy(&x, p, 8); return x; }
    case ElemType::I32: { int32_t x;  std::memcpy(&x, p, 4); return static_cast<double>(x); }
    case ElemType::U32: { uint32_t x; std::memcpy(&x, p, 4); return static_cast<double>(x); }
    case ElemType::U8:  return static_cast<double>(*p);
  }
  return 0.0;
}

// vxs_as_num, vxs_fail and the numeric-argument helpers live in vx_vm.h,
// so the wasm primitives read their numbers the same way.

// A distribution parameter that is either a constant or a column.
//
// The curve fit is what forces this: every y_i is scored against f(x_i),
// so `loc` differs per element while `scale` does not. Requiring both to
// be scalars means scoring a fitted curve is a Scheme loop, and requiring
// both to be views means allocating a column of identical numbers.
//
// It is also the first half of vectorising: with parameters that may be
// columns, one pass covers K samples instead of K passes covering one.
struct Operand {
  ObjView *view;    // null when scalar
  double scalar;
  inline double at(size_t i) const {
    return view ? vxs_view_load(view, i) : scalar;
  }
};

// Reads a parameter, requiring a view to be long enough for the range it
// will be indexed over. Checked once here rather than per element.
static inline bool vxs_operand(VM &vm, Value v, const char *who, const char *what,
                               long start, long count, Operand &out) {
  if (Heap::is_view(v)) {
    ObjView *w = v.as_ptr<ObjView>();
    if (start + count > static_cast<long>(w->count)) {
      vxs_fail(vm, std::string(who) + ": " + what + " is a view of " +
                       std::to_string(w->count) + ", too short for " +
                       std::to_string(start + count));
      return false;
    }
    out.view = w; out.scalar = 0.0;
    return true;
  }
  if (!vxs_is_number(v)) {
    vxs_fail(vm, std::string(who) + ": " + what +
                     " must be a number or a view, got " + vm.format_value(v));
    return false;
  }
  out.view = nullptr; out.scalar = vxs_as_num(v);
  return true;
}



// Threefry-4x32-13. Must stay bit-identical to lib/vxs/threefry.scm (which the
// nine published known-answer vectors in layer 13 pin) and to
// threefry4x32 in lib/rng.wgsl. Three implementations of one algorithm is
// two too many in principle; in practice one is the portable reference,
// one runs on the GPU, and this one is here because measurement said the
// round loop was the cost. Layer 22 asserts this against the reference.
static inline void vxs_threefry13(const uint32_t ctr[4], const uint32_t key[4],
                                  uint32_t out[4]) {
  static const uint32_t rot[16] = {10, 26, 11, 21, 13, 27, 23, 5,
                                    6, 20, 17, 11, 25, 10, 18, 20};
  const uint32_t parity = 0x1BD11BDAu;
  uint32_t ks[5] = {key[0], key[1], key[2], key[3],
                    parity ^ key[0] ^ key[1] ^ key[2] ^ key[3]};
  uint32_t x0 = ctr[0] + ks[0], x1 = ctr[1] + ks[1];
  uint32_t x2 = ctr[2] + ks[2], x3 = ctr[3] + ks[3];
  for (uint32_t r = 0; r < 13u; ++r) {
    if (r > 0u && (r % 4u) == 0u) {
      uint32_t sN = r / 4u;
      x0 += ks[(sN + 0u) % 5u];
      x1 += ks[(sN + 1u) % 5u];
      x2 += ks[(sN + 2u) % 5u];
      x3 += ks[(sN + 3u) % 5u] + sN;
    }
    uint32_t i = 2u * (r % 8u), p = rot[i], q = rot[i + 1u];
    // Rotations are all in 5..27, so neither shift is by the full width —
    // which would be undefined, exactly as the WGSL note says.
    if ((r % 2u) == 0u) {
      x0 += x1; x1 = ((x1 << p) | (x1 >> (32u - p))) ^ x0;
      x2 += x3; x3 = ((x3 << q) | (x3 >> (32u - q))) ^ x2;
    } else {
      x0 += x3; x3 = ((x3 << p) | (x3 >> (32u - p))) ^ x0;
      x2 += x1; x1 = ((x1 << q) | (x1 >> (32u - q))) ^ x2;
    }
  }
  out[0] = x0; out[1] = x1; out[2] = x2; out[3] = x3;
}

// One word from the state buffer, refilling the block when it runs dry.
// Mirrors rng_u32 in lib/rng.wgsl including the counter advance: it is
// ctr.y that increments, so the stream and point coordinates stay put.
static inline uint32_t vxs_rng_u32(uint32_t *w) {
  if (w[12] == 0u) {
    vxs_threefry13(&w[0], &w[4], &w[8]);
    w[1] += 1u;          // ctr.y
    w[12] = 4u;
  }
  uint32_t v = w[8];
  w[8] = w[9]; w[9] = w[10]; w[10] = w[11]; w[11] = 0u;
  w[12] -= 1u;
  return v;
}

// Tries filename, then testcases/filename, ../testcases/filename,
// ../filename — the same search order `load` already used, so scripts
// run from either the repo root or src/ can find testcases/ files.
static std::unique_ptr<std::ifstream> open_input_with_fallback(const std::string &filename) {
  auto ifs = std::make_unique<std::ifstream>(filename);
  if (!ifs->is_open()) ifs->open("testcases/" + filename);
  if (!ifs->is_open()) ifs->open("../testcases/" + filename);
  if (!ifs->is_open()) ifs->open("../" + filename);
  if (!ifs->is_open()) return nullptr;
  return ifs;
}

// Builtin primitive registration
// lib/ compiled into the binary. A file in a subdirectory of lib/ is
// embedded by its path inside lib/ ("vxs/wgsl.sld"), so a path that reaches
// through lib/ tries that name first. Otherwise by BASENAME, so that
// (load "lib/demo.scm"), (load "demo.scm") and a bare name all resolve
// to the same entry — the browser has no directories to be relative to.
static const char *embedded_lib_source(const std::string &path) {
  size_t lib = path.rfind("lib/");
  if (lib != std::string::npos) {
    std::string rel = path.substr(lib + 4);
    for (int i = 0; i < VX_EMBEDDED_LIB_COUNT; ++i) {
      if (rel == VX_EMBEDDED_LIBS[i].name) return VX_EMBEDDED_LIBS[i].source;
    }
  }
  size_t slash = path.find_last_of('/');
  std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
  for (int i = 0; i < VX_EMBEDDED_LIB_COUNT; ++i) {
    if (base == VX_EMBEDDED_LIBS[i].name) return VX_EMBEDDED_LIBS[i].source;
  }
  return nullptr;
}

// The source of a file `load` or a library names. On disk first, from the
// current directory and the places the tests run from, so editing a file
// takes effect without a rebuild; then a runtime override (the browser's
// watch mode); then the copy compiled into the binary, which is all the
// browser has.
static bool find_source(VM &vm, const std::string &filename, std::string &code) {
  std::ifstream file(filename);
  if (!file.is_open()) file.open("testcases/" + filename);
  if (!file.is_open()) file.open("../testcases/" + filename);
  if (!file.is_open()) file.open("../" + filename);
  if (file.is_open()) {
    std::stringstream buf;
    buf << file.rdbuf();
    code = buf.str();
    return true;
  }
  // An override is registered under its path within lib/ ("vxs/gen.scm"),
  // as the table names it; a bare name is the older spelling.
  size_t lib = filename.rfind("lib/");
  size_t slash = filename.find_last_of('/');
  for (const std::string &name : {lib == std::string::npos ? std::string() : filename.substr(lib + 4),
                                  slash == std::string::npos ? filename : filename.substr(slash + 1)}) {
    auto ov = vm.lib_overrides.find(name);
    if (!name.empty() && ov != vm.lib_overrides.end()) {
      code = ov->second;
      return true;
    }
  }
  const char *embedded = embedded_lib_source(filename);
  if (!embedded) return false;
  code = embedded;
  return true;
}

// --- Libraries (R7RS 5.6) ----------------------------------------------
// See VM::Library for the representation. A library is loaded the first
// time something imports it, from lib/ by its name: (vxs wgsl) is
// lib/vxs/wgsl.sld. Its declarations run in order, its body form by form
// as `load` runs a file, so a macro defined early is there for the forms
// after it.

namespace {

// A form in a library body ended its fiber in error. The error is on the
// fiber already; this unwinds the C++ frames between it and the primitive
// that began the import, which returns and lets the fiber report it.
struct LibraryAbort {};

// While a library's body compiles and runs, free names resolve in it.
struct InLibrary {
  VM &vm;
  VM::Library *saved;
  InLibrary(VM &v, VM::Library *lib) : vm(v), saved(v.current_library) { v.current_library = lib; }
  ~InLibrary() { vm.current_library = saved; }
};

// The directory of the library file being loaded, for include.
std::string loading_dir;

}  // namespace

// "(vxs wgsl)" for (vxs wgsl): R7RS names a library by a list of
// identifiers and exact non-negative integers.
static std::string library_name(VM &vm, Value name, const std::string &who) {
  std::string s = "(";
  Value c = name;
  for (bool first = true; Heap::is_cons(c); c = Heap::cdr(c), first = false) {
    Value part = Heap::car(c);
    if (!first) s += " ";
    if (part.is_symbol()) {
      s += vm.get_symbol_name(part.as_symbol_id());
    } else if (part.is_int() && part.as_int() >= 0) {
      s += std::to_string(part.as_int());
    } else {
      c = Value::boolean_false();
      break;
    }
  }
  if (!c.is_nil() || s == "(")
    vm.raise_contract(who + ": a library name is a list of symbols and exact non-negative integers, got " +
                      vm.format_value(name));
  return s + ")";
}

// lib/vxs/wgsl.sld for (vxs wgsl).
static std::string library_path(VM &vm, Value name) {
  std::string path = "lib";
  for (Value c = name; Heap::is_cons(c); c = Heap::cdr(c)) {
    Value part = Heap::car(c);
    path += "/" + (part.is_symbol() ? vm.get_symbol_name(part.as_symbol_id()) : std::to_string(part.as_int()));
  }
  return path + ".sld";
}

// Compile and run one form of a library body, in the library.
static void library_eval(VM &vm, VM::Library *lib, Value form) {
  InLibrary in(vm, lib);
  Compiler compiler(vm);
  ObjClosure *closure = compiler.compile_top_level(form);
  vm.call_closure(closure, {});
  if (vm.current_fiber && vm.current_fiber->state == Fiber::State::Error) throw LibraryAbort{};
}

// Every form of a source text, at top level, as `load` runs them.
static void run_source(VM &vm, const std::string &code) {
  Reader reader(vm, code);
  while (true) {
    Value form = reader.read_form();
    if (form.is_eof()) break;
    library_eval(vm, nullptr, form);
  }
}

// The library `name` names, loading it if it is not loaded.
static VM::Library &find_library(VM &vm, Value name, const std::string &who) {
  std::string key = library_name(vm, name, who);
  auto it = vm.libraries.find(key);
  if (it == vm.libraries.end()) {
    std::string path = library_path(vm, name);
    std::string code;
    if (!find_source(vm, path, code)) vm.raise_contract(who + ": no library " + key + " (looked for " + path + ")");
    std::string saved = loading_dir;
    loading_dir = path.substr(0, path.find_last_of('/') + 1);
    try {
      run_source(vm, code);
    } catch (...) {
      loading_dir = saved;
      throw;
    }
    loading_dir = saved;
    it = vm.libraries.find(key);
    if (it == vm.libraries.end()) vm.raise_contract(who + ": " + path + " does not define " + key);
  }
  if (it->second->loading)
    vm.raise_contract(who + ": " + key + " is still loading: it imports itself, through what it imports");
  return *it->second;
}

static bool is_symbol_named(VM &vm, Value v, const char *name) {
  return v.is_symbol() && vm.get_symbol_name(v.as_symbol_id()) == name;
}

static std::string spelling_of(VM &vm, Value v, const std::string &who) {
  if (!v.is_symbol()) vm.raise_contract(who + ": expected an identifier, got " + vm.format_value(v));
  return vm.get_symbol_name(v.as_symbol_id());
}

// The names an import set brings in, spelling and key, in order (R7RS
// 5.6.1): a library's exports, narrowed by only and except, renamed by
// prefix and rename, nested as deep as they are written.
using ImportNames = std::vector<std::pair<std::string, std::string>>;

static ImportNames import_set(VM &vm, Value set, const std::string &who) {
  Value head = Heap::is_cons(set) ? Heap::car(set) : Value::boolean_false();
  bool only = is_symbol_named(vm, head, "only"), except = is_symbol_named(vm, head, "except");
  bool prefix = is_symbol_named(vm, head, "prefix"), rename = is_symbol_named(vm, head, "rename");
  if (!(only || except || prefix || rename)) {
    VM::Library &lib = find_library(vm, set, who);
    ImportNames names(lib.exports.begin(), lib.exports.end());
    std::sort(names.begin(), names.end());
    return names;
  }
  Value rest = Heap::cdr(set);
  if (!Heap::is_cons(rest)) vm.raise_contract(who + ": expected an import set in " + vm.format_value(set));
  ImportNames names = import_set(vm, Heap::car(rest), who);
  Value args = Heap::cdr(rest);
  auto find = [&](const std::string &n) {
    auto it = std::find_if(names.begin(), names.end(), [&](const auto &p) { return p.first == n; });
    if (it == names.end()) vm.raise_contract(who + ": " + n + " is not in " + vm.format_value(Heap::car(rest)));
    return it;
  };
  if (only) {
    ImportNames kept;
    for (Value c = args; Heap::is_cons(c); c = Heap::cdr(c)) kept.push_back(*find(spelling_of(vm, Heap::car(c), who)));
    return kept;
  }
  if (except) {
    for (Value c = args; Heap::is_cons(c); c = Heap::cdr(c)) names.erase(find(spelling_of(vm, Heap::car(c), who)));
    return names;
  }
  if (prefix) {
    if (!Heap::is_cons(args)) vm.raise_contract(who + ": prefix takes an identifier");
    std::string p = spelling_of(vm, Heap::car(args), who);
    for (auto &n : names) n.first = p + n.first;
    return names;
  }
  for (Value c = args; Heap::is_cons(c); c = Heap::cdr(c)) {
    Value pair = Heap::car(c);
    if (!Heap::is_cons(pair) || !Heap::is_cons(Heap::cdr(pair)))
      vm.raise_contract(who + ": rename takes (old new) pairs, got " + vm.format_value(pair));
    find(spelling_of(vm, Heap::car(pair), who))->first = spelling_of(vm, Heap::car(Heap::cdr(pair)), who);
  }
  return names;
}

// Bring the names an import set gives into a library's scope, or the top
// level's. R7RS 5.6.1: one name imported with two bindings is an error.
// At top level the later import wins, as a later definition does.
static void import_into(VM &vm, VM::Library &into, Value set, const std::string &who) {
  for (auto &[spelling, key] : import_set(vm, set, who)) {
    auto it = into.scope.find(spelling);
    if (it != into.scope.end() && it->second != key && &into != &vm.top_level)
      vm.raise_contract(who + ": " + spelling + " is imported twice, as " + it->second + " and as " + key);
    into.scope[spelling] = key;
  }
}

static bool library_available(VM &vm, Value name) {
  std::string code;
  return vm.libraries.count(library_name(vm, name, "cond-expand")) || find_source(vm, library_path(vm, name), code);
}

// A cond-expand feature requirement (R7RS 4.2.1).
static bool feature_holds(VM &vm, Value req) {
  static const char *features[] = {"r7rs", "vxs", "ratios", "exact-closed", "else"};
  if (req.is_symbol()) {
    for (const char *f : features) if (is_symbol_named(vm, req, f)) return true;
    return false;
  }
  if (!Heap::is_cons(req)) vm.raise_contract("cond-expand: not a feature requirement: " + vm.format_value(req));
  Value head = Heap::car(req), args = Heap::cdr(req);
  if (is_symbol_named(vm, head, "library")) return library_available(vm, Heap::car(args));
  if (is_symbol_named(vm, head, "not")) return !feature_holds(vm, Heap::car(args));
  bool is_and = is_symbol_named(vm, head, "and");
  if (!is_and && !is_symbol_named(vm, head, "or"))
    vm.raise_contract("cond-expand: not a feature requirement: " + vm.format_value(req));
  for (Value c = args; Heap::is_cons(c); c = Heap::cdr(c))
    if (feature_holds(vm, Heap::car(c)) != is_and) return !is_and;
  return is_and;
}

// Each export as (name inside, name outside), parsed when it is declared,
// so nothing from an included file need stay rooted.
using Exports = std::vector<std::pair<std::string, std::string>>;

static void library_declarations(VM &vm, VM::Library &lib, Value decls, Exports &exports);

// The forms of each file an include names, relative to the library's file.
static void library_include(VM &vm, VM::Library &lib, Value files, bool declarations,
                            Exports &exports) {
  for (Value c = files; Heap::is_cons(c); c = Heap::cdr(c)) {
    if (!Heap::is_string(Heap::car(c))) vm.raise_contract("include: expected a file name, got " + vm.format_value(Heap::car(c)));
    std::string path = loading_dir + std::string(Heap::car(c).as_ptr<ObjString>()->view());
    std::string code;
    if (!find_source(vm, path, code)) vm.raise_contract("include: cannot open " + path);
    Reader reader(vm, code);
    while (true) {
      Value form = reader.read_form();
      if (form.is_eof()) break;
      if (declarations) {
        // Rooted before the cons allocates: that allocation may collect.
        Rooted read(vm.heap, form);
        Rooted held(vm.heap, vm.heap.cons(read, Value::nil()));
        library_declarations(vm, lib, held, exports);
      } else {
        library_eval(vm, &lib, form);
      }
    }
  }
}

static void library_declarations(VM &vm, VM::Library &lib, Value decls, Exports &exports) {
  for (Value c = decls; Heap::is_cons(c); c = Heap::cdr(c)) {
    Value decl = Heap::car(c);
    Value head = Heap::is_cons(decl) ? Heap::car(decl) : Value::boolean_false();
    Value args = Heap::is_cons(decl) ? Heap::cdr(decl) : Value::nil();
    if (is_symbol_named(vm, head, "export")) {
      for (Value e = args; Heap::is_cons(e); e = Heap::cdr(e)) {
        Value spec = Heap::car(e);
        if (Heap::is_cons(spec) && is_symbol_named(vm, Heap::car(spec), "rename") && Heap::is_cons(Heap::cdr(spec)) &&
            Heap::is_cons(Heap::cdr(Heap::cdr(spec))))
          exports.emplace_back(spelling_of(vm, Heap::car(Heap::cdr(spec)), "export"),
                               spelling_of(vm, Heap::car(Heap::cdr(Heap::cdr(spec))), "export"));
        else
          exports.emplace_back(spelling_of(vm, spec, "export"), spelling_of(vm, spec, "export"));
      }
    } else if (is_symbol_named(vm, head, "import")) {
      for (Value s = args; Heap::is_cons(s); s = Heap::cdr(s)) import_into(vm, lib, Heap::car(s), "import");
    } else if (is_symbol_named(vm, head, "begin")) {
      for (Value f = args; Heap::is_cons(f); f = Heap::cdr(f)) library_eval(vm, &lib, Heap::car(f));
    } else if (is_symbol_named(vm, head, "include") || is_symbol_named(vm, head, "include-ci")) {
      library_include(vm, lib, args, false, exports);
    } else if (is_symbol_named(vm, head, "include-library-declarations")) {
      library_include(vm, lib, args, true, exports);
    } else if (is_symbol_named(vm, head, "cond-expand")) {
      for (Value k = args; Heap::is_cons(k); k = Heap::cdr(k)) {
        Value clause = Heap::car(k);
        if (!Heap::is_cons(clause)) vm.raise_contract("cond-expand: not a clause: " + vm.format_value(clause));
        if (feature_holds(vm, Heap::car(clause))) {
          library_declarations(vm, lib, Heap::cdr(clause), exports);
          break;
        }
      }
    } else {
      vm.raise_contract("define-library: " + lib.name + " has a declaration it does not know: " + vm.format_value(decl));
    }
  }
}

// (define-library name declaration ...). Defining a library again
// replaces it: its globals are redefined in place, so what imported it
// sees the new definitions, as a REPL wants.
static void define_library(VM &vm, Value form) {
  Value rest = Heap::cdr(form);
  if (!Heap::is_cons(rest)) vm.raise_contract("define-library: expected (define-library name declaration ...)");
  std::string name = library_name(vm, Heap::car(rest), "define-library");
  auto owned = std::make_unique<VM::Library>();
  owned->name = name;
  VM::Library *lib = owned.get();
  vm.libraries[name] = std::move(owned);
  try {
    Exports exports;
    library_declarations(vm, *lib, Heap::cdr(rest), exports);
    for (const auto &[inside, outside] : exports) {
      auto imported = lib->scope.find(inside);
      std::string key = imported != lib->scope.end() ? imported->second : name + " " + inside;
      if (!vm.globals.count(key) && !vm.macros.count(key))
        vm.raise_contract("define-library: " + name + " exports " + inside + ", which it neither defines nor imports");
      if (!lib->exports.emplace(outside, key).second)
        vm.raise_contract("define-library: " + name + " exports " + outside + " twice");
    }
    lib->loading = false;
  } catch (...) {
    auto it = vm.libraries.find(name);
    if (it != vm.libraries.end() && it->second.get() == lib) vm.libraries.erase(it);
    throw;
  }
}

std::string vxs_qualified_key(VM &vm, Value library, Value name, bool exported) {
  const char *who = exported ? "@" : "@@";
  std::string lib = library_name(vm, library, who);
  std::string spelling = spelling_of(vm, name, who);
  if (!exported) return lib == "(vxs base)" ? spelling : lib + " " + spelling;
  auto it = vm.libraries.find(lib);
  if (it == vm.libraries.end())
    vm.raise_contract(std::string(who) + ": " + lib + " is not loaded; import it first");
  auto e = it->second->exports.find(spelling);
  if (e == it->second->exports.end())
    vm.raise_contract(std::string(who) + ": " + lib + " does not export " + spelling);
  return e->second;
}

// (vxs base): every global and macro that exists once the prelude has run.
static void register_base_library(VM &vm) {
  auto &base = vm.libraries["(vxs base)"];
  if (!base) {
    base = std::make_unique<VM::Library>();
    base->name = "(vxs base)";
    base->loading = false;
  }
  for (const auto &kv : vm.globals) base->exports.emplace(kv.first, kv.first);
  for (const auto &kv : vm.macros) base->exports.emplace(kv.first, kv.first);
}

void VM::extend_base_library() { register_base_library(*this); }

void VM::init_primitives() {
  // 1. Math & Arithmetic
  // +, - and *: all fixnums, the common case, in int64 with every step
  // checked; then fixnums and flonums in double, as before bignums; and
  // with a bignum, a left fold in which the first flonum makes the rest
  // inexact.
  auto subr_add = [](VM &vm, uint32_t argc, Value *args) -> Value {
    // Two fixnums, the common case: the sum of two 48-bit values cannot
    // overflow int64, and vxs_integer boxes it as a bignum if it leaves 2^47.
    if (argc == 2 && args[0].is_int() && args[1].is_int())
      return vxs_integer(vm, args[0].as_int() + args[1].as_int());
    // Two immediates, not both fixnums: a flonum result.
    if (argc == 2 && args[0].is_immediate_number() && args[1].is_immediate_number())
      return Value::from_double(args[0].as_immediate_real() + args[1].as_immediate_real());
    if (argc == 0) return Value::from_int(0);
    return arith_fold(vm, argc, args, ArithOp::Add, "+");
  };
  def_global("+", heap.make_subr("+", subr_add, 0, UINT32_MAX));

  auto subr_sub = [](VM &vm, uint32_t argc, Value *args) -> Value {
    // Two fixnums, the common case: the difference of two 48-bit values cannot
    // overflow int64, and vxs_integer boxes it as a bignum if it leaves 2^47.
    if (argc == 2 && args[0].is_int() && args[1].is_int())
      return vxs_integer(vm, args[0].as_int() - args[1].as_int());
    // Two immediates, not both fixnums: a flonum result.
    if (argc == 2 && args[0].is_immediate_number() && args[1].is_immediate_number())
      return Value::from_double(args[0].as_immediate_real() - args[1].as_immediate_real());
    if (argc == 1) {
      if (vxs_is_exact(args[0])) return exact_negate(vm, args[0]);
      if (args[0].has_machine_tag()) return machine_arith(vm, argc, args, '-', "-");
      if (!args[0].is_double()) return vm.numeric_contract("-", args[0]);
      return Value::from_double(-args[0].as_double());
    }
    return arith_fold(vm, argc, args, ArithOp::Sub, "-");
  };
  def_global("-", heap.make_subr("-", subr_sub, 1, UINT32_MAX));

  auto subr_mul = [](VM &vm, uint32_t argc, Value *args) -> Value {
    // Two fixnums: their product is under 2^94, so int64 can overflow; the
    // checked multiply falls through to the general path when it does.
    if (argc == 2 && args[0].is_int() && args[1].is_int()) {
      int64_t p;
      if (!__builtin_mul_overflow(args[0].as_int(), args[1].as_int(), &p)) return vxs_integer(vm, p);
    } else if (argc == 2 && args[0].is_immediate_number() && args[1].is_immediate_number()) {
      // Two immediates, not both fixnums: a flonum result.
      return Value::from_double(args[0].as_immediate_real() * args[1].as_immediate_real());
    }
    if (argc == 0) return Value::from_int(1);
    return arith_fold(vm, argc, args, ArithOp::Mul, "*");
  };
  def_global("*", heap.make_subr("*", subr_mul, 0, UINT32_MAX));

  // R7RS: exact in, exact out, so (/ 1 3) is 1/3, and it used to be
  // 0.3333333333333333. Any flonum makes the result inexact. Dividing by an
  // exact 0 is an error (R7RS 6.2.6); by 0.0 it is an infinity or a NaN.
  auto subr_div = [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (argc == 2 && args[0].is_double() && args[1].is_double())
      return Value::from_double(args[0].as_double() / args[1].as_double());
    if (any_machine(argc, args) || any_m31(argc, args)) return machine_arith(vm, argc, args, '/', "/");
    for (uint32_t i = 0; i < argc; ++i) {
      if (!vxs_is_number(args[i])) return vm.numeric_contract("/", args[i]);
      if ((i > 0 || argc == 1) && vxs_is_exact(args[i]) && vxs_sign(args[i]) == 0)
        return vm.contract_violation("/", "division by exact zero");
    }
    // (/ x) is (/ 1 x); otherwise a left fold, like - and *.
    Value acc = argc == 1 ? Value::from_int(1) : args[0];
    for (uint32_t i = argc == 1 ? 0 : 1; i < argc; ++i) {
      if (vxs_is_exact(acc) && vxs_is_exact(args[i])) acc = rational_div(vm, acc, args[i]);
      else acc = Value::from_double(vxs_as_num(acc) / vxs_as_num(args[i]));
    }
    return acc;
  };
  def_global("/", heap.make_subr("/", subr_div, 1, UINT32_MAX));

  // remainder/modulo live further down, next to quotient — a pair used to
  // be registered here too (with modulo wrongly aliasing remainder), dead
  // since the later def_global shadowed it.

  // Comparisons — R4RS numeric comparisons are N-ary: (< a1 a2 a3 ...) holds
  // iff every consecutive pair satisfies the relation.
  def_global("=", heap.make_subr("=", [](VM &vm, uint32_t argc, Value *args) -> Value {
    return compare_chain(vm, "=", argc, args, [](int c) { return c == 0; });
  }, 1, UINT32_MAX));
  def_global("<", heap.make_subr("<", [](VM &vm, uint32_t argc, Value *args) -> Value {
    return compare_chain(vm, "<", argc, args, [](int c) { return c < 0; });
  }, 1, UINT32_MAX));
  def_global("<=", heap.make_subr("<=", [](VM &vm, uint32_t argc, Value *args) -> Value {
    return compare_chain(vm, "<=", argc, args, [](int c) { return c <= 0; });
  }, 1, UINT32_MAX));
  def_global(">", heap.make_subr(">", [](VM &vm, uint32_t argc, Value *args) -> Value {
    return compare_chain(vm, ">", argc, args, [](int c) { return c > 0; });
  }, 1, UINT32_MAX));
  def_global(">=", heap.make_subr(">=", [](VM &vm, uint32_t argc, Value *args) -> Value {
    return compare_chain(vm, ">=", argc, args, [](int c) { return c >= 0; });
  }, 1, UINT32_MAX));

  auto subr_not = [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_false());
  };
  def_global("not", heap.make_subr("not", subr_not, 1, 1));

  auto subr_eq = [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0] == args[1]);
  };
  def_global("eq?", heap.make_subr("eq?", subr_eq, 2, 2));
  // eqv? is NOT an alias of eq? — it lives near equal?, with the numeric
  // and char cases R4RS requires. An alias used to be registered here,
  // dead since the real one shadowed it.

  // Math Functions — sin/cos live with the rest of the transcendentals
  // below; a duplicate pair used to be registered here, dead since the
  // later def_global shadowed it.
  auto subr_exp = [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0])) return f32_unary(vm, "exp", args[0], [](double x) { return std::exp(x); });
    return Value::from_double(std::exp(vxs_as_num(args[0])));
  };
  def_global("exp", heap.make_subr("exp", subr_exp, 1, 1));

  // floor/ceiling/round preserve exactness per R4RS (inexact in, inexact
  // out) — matching the existing truncate below, which already got this
  // right. round specifically uses round-half-to-even ("banker's
  // rounding"), same as R4RS through R7RS all specify, and the same
  // convention IEEE 754's default rounding mode uses: std::nearbyint
  // (unlike std::round, which always rounds half away from zero) honors
  // the current rounding mode, which defaults to round-to-nearest-even.
  auto subr_floor = [](VM &vm, uint32_t, Value *args) -> Value {
    if (vxs_is_exact_integer(args[0])) return args[0];
    if (Heap::is_ratio(args[0])) return ratio_round(vm, args[0], Rounding::Floor);
    if (!vxs_is_number(args[0]))
      return f32_unary(vm, "floor", args[0], [](double x) { return std::floor(x); }, true);
    return Value::from_double(std::floor(vxs_as_num(args[0])));
  };
  def_global("floor", heap.make_subr("floor", subr_floor, 1, 1));

  auto subr_ceiling = [](VM &vm, uint32_t, Value *args) -> Value {
    if (vxs_is_exact_integer(args[0])) return args[0];
    if (Heap::is_ratio(args[0])) return ratio_round(vm, args[0], Rounding::Ceiling);
    if (!vxs_is_number(args[0]))
      return f32_unary(vm, "ceiling", args[0], [](double x) { return std::ceil(x); }, true);
    return Value::from_double(std::ceil(vxs_as_num(args[0])));
  };
  def_global("ceiling", heap.make_subr("ceiling", subr_ceiling, 1, 1));

  auto subr_round = [](VM &vm, uint32_t, Value *args) -> Value {
    if (vxs_is_exact_integer(args[0])) return args[0];
    if (Heap::is_ratio(args[0])) return ratio_round(vm, args[0], Rounding::Round);
    if (!vxs_is_number(args[0]))
      return f32_unary(vm, "round", args[0], [](double x) { return std::nearbyint(x); }, true);
    return Value::from_double(std::nearbyint(vxs_as_num(args[0])));
  };
  def_global("round", heap.make_subr("round", subr_round, 1, 1));

  // The exact value of a flonum: (exact 2.5) is 5/2, and (exact 0.1) is
  // 3602879701896397/36028797018963968, the double nearest 1/10. It used
  // to truncate, so (inexact->exact 2.5) was 2: a different number, without
  // a word. An infinity or a NaN has no exact value.
  auto subr_inexact_exact = [](VM &vm, uint32_t, Value *args) -> Value {
    if (vxs_is_exact(args[0])) return args[0];
    // A machine number's exact value: a u32 or an i32 as an exact integer,
    // an f32 as the exact value of the float.
    if (args[0].is_u32()) return Value::from_int(args[0].as_u32());
    if (args[0].is_i32()) return Value::from_int(args[0].as_i32());
    if (args[0].is_m31()) return Value::from_int(args[0].as_m31());  // the representative, in [0, p)
    if (args[0].is_f32()) {
      if (!std::isfinite(args[0].as_f32()))
        return vm.contract_violation("exact", "expected a finite number, got " + vm.format_value(args[0]));
      return vxs_double_to_exact(vm, args[0].as_f32());
    }
    if (!vxs_is_number(args[0])) return vm.numeric_contract("exact", args[0]);
    double d = args[0].as_double();
    if (!std::isfinite(d))
      return vm.contract_violation("exact", "expected a finite number, got " + vm.format_value(args[0]));
    return vxs_double_to_exact(vm, d);
  };
  def_global("inexact->exact", heap.make_subr("inexact->exact", subr_inexact_exact, 1, 1));
  def_global("exact", heap.make_subr("exact", subr_inexact_exact, 1, 1));
  // An f32 is inexact already and stays one; a u32 or an i32 becomes the
  // flonum of its value. (f64 x) is the conversion to a flonum.
  auto subr_exact_inexact = [](VM &vm, uint32_t, Value *args) -> Value {
    if (args[0].is_f32()) return args[0];
    if (args[0].is_u32()) return Value::from_double(args[0].as_u32());
    if (args[0].is_i32()) return Value::from_double(args[0].as_i32());
    if (!vxs_is_number(args[0])) return vm.numeric_contract("inexact", args[0]);
    return Value::from_double(vxs_as_num(args[0]));
  };
  def_global("exact->inexact", heap.make_subr("exact->inexact", subr_exact_inexact, 1, 1));
  def_global("inexact", heap.make_subr("inexact", subr_exact_inexact, 1, 1));

  auto subr_abs = [](VM &vm, uint32_t, Value *args) -> Value {
    // vxs_integer: the magnitude of the most negative fixnum is not one.
    if (args[0].is_int()) return vxs_integer(vm, std::abs(args[0].as_int()));
    if (Heap::is_bignum(args[0]) || Heap::is_ratio(args[0]))
      return vxs_sign(args[0]) < 0 ? exact_negate(vm, args[0]) : args[0];
    // The magnitude of the most negative i32 wraps to itself, as in WGSL.
    if (args[0].is_i32()) return Value::from_i32(args[0].as_i32() < 0 ? static_cast<int32_t>(0u - args[0].machine_bits()) : args[0].as_i32());
    if (!vxs_is_number(args[0]))
      return f32_unary(vm, "abs", args[0], [](double x) { return std::fabs(x); }, true);
    return Value::from_double(std::abs(vxs_as_num(args[0])));
  };
  def_global("abs", heap.make_subr("abs", subr_abs, 1, 1));

  // R7RS: the square root of an exact square is exact, (sqrt 16) is 4 and
  // (sqrt 9/4) is 3/2; any other argument gives a flonum (a NaN for a
  // negative one, since there are no complex numbers).
  auto subr_sqrt = [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0])) return f32_unary(vm, "sqrt", args[0], [](double x) { return std::sqrt(x); });
    if (vxs_is_exact(args[0]) && vxs_sign(args[0]) >= 0) {
      MpTemp nt, dt, rn, rd, sq;
      const mp_int *n, *d;
      vxs_as_ratio(args[0], n, d, nt, dt);
      mp_ok(mp_sqrt(n, &rn.z));
      mp_ok(mp_sqr(&rn.z, &sq.z));
      if (mp_cmp(&sq.z, n) == MP_EQ) {
        mp_ok(mp_sqrt(d, &rd.z));
        mp_ok(mp_sqr(&rd.z, &sq.z));
        if (mp_cmp(&sq.z, d) == MP_EQ) return vxs_make_ratio(vm, &rn.z, &rd.z);
      }
    }
    return Value::from_double(std::sqrt(vxs_as_num(args[0])));
  };
  def_global("sqrt", heap.make_subr("sqrt", subr_sqrt, 1, 1));

  auto subr_random = [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (argc == 0) {
      return Value::from_double(static_cast<double>(std::rand()) / static_cast<double>(RAND_MAX));
    }
    if (!vxs_is_number(args[0])) return vm.numeric_contract("random", args[0]);
    if (args[0].is_int()) {
      int64_t n = args[0].as_int();
      return Value::from_int(n > 0 ? (std::rand() % n) : 0);
    }
    return Value::from_double((static_cast<double>(std::rand()) / static_cast<double>(RAND_MAX)) * vxs_as_num(args[0]));
  };
  def_global("random", heap.make_subr("random", subr_random, 0, 1));

  // R4RS exactness contagion: if any argument is inexact, the result must
  // be inexact too, even when the winning value came from an exact
  // argument — (max 3.9 4) is 4.0, not exact 4.
  auto subr_max = [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (any_machine(argc, args)) {
      uint64_t type;
      if (!machine_type_of(vm, "max", argc, args, type)) return Value::unspecified();
      Value best = args[0];
      for (uint32_t i = 1; i < argc; ++i) {
        const int c = machine_compare(args[i], best);
        if (c != 2 && c > 0) best = args[i];  // a NaN is passed over, as for flonums
      }
      return best;
    }
    for (uint32_t i = 0; i < argc; ++i) {
      if (!vxs_is_number(args[i])) return vm.numeric_contract("max", args[i]);
    }
    Value best = args[0];
    bool inexact = args[0].is_double();
    for (uint32_t i = 1; i < argc; ++i) {
      if (args[i].is_double()) inexact = true;
      int c = num_compare(args[i], best);
      if (c != 2 && c > 0) best = args[i];
    }
    if (inexact && !best.is_double()) return Value::from_double(vxs_as_num(best));
    return best;
  };
  def_global("max", heap.make_subr("max", subr_max, 1, UINT32_MAX));

  auto subr_min = [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (any_machine(argc, args)) {
      uint64_t type;
      if (!machine_type_of(vm, "min", argc, args, type)) return Value::unspecified();
      Value best = args[0];
      for (uint32_t i = 1; i < argc; ++i) {
        const int c = machine_compare(args[i], best);
        if (c != 2 && c < 0) best = args[i];
      }
      return best;
    }
    for (uint32_t i = 0; i < argc; ++i) {
      if (!vxs_is_number(args[i])) return vm.numeric_contract("min", args[i]);
    }
    Value best = args[0];
    bool inexact = args[0].is_double();
    for (uint32_t i = 1; i < argc; ++i) {
      if (args[i].is_double()) inexact = true;
      int c = num_compare(args[i], best);
      if (c != 2 && c < 0) best = args[i];
    }
    if (inexact && !best.is_double()) return Value::from_double(vxs_as_num(best));
    return best;
  };
  def_global("min", heap.make_subr("min", subr_min, 1, UINT32_MAX));

  // gcd and lcm: exact for exact operands, inexact if any operand is.
  auto subr_gcd = [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (argc == 2 && args[0].is_int() && args[1].is_int()) {  // no bignum temporary
      uint64_t a = static_cast<uint64_t>(std::abs(args[0].as_int())), b = static_cast<uint64_t>(std::abs(args[1].as_int()));
      while (b) { uint64_t t = a % b; a = b; b = t; }
      return vxs_integer(vm, static_cast<int64_t>(a));  // gcd(-2^47, 0) is 2^47
    }
    MpTemp g;  // starts at 0, the gcd of nothing
    double gd = 0.0;
    bool exact = true;
    for (uint32_t i = 0; i < argc; ++i) {
      IntOperand x;
      if (!integer_operand(vm, args[i], "gcd", x)) return Value::unspecified();
      exact = exact && x.exact;
      if (exact) {
        MpTemp t;
        mp_ok(mp_gcd(&g.z, vxs_as_mp(args[i], t), &g.z));
      }
      gd = gcd_double(gd, x.d);
    }
    return exact ? vxs_from_mp(vm, &g.z) : Value::from_double(gd);
  };
  def_global("gcd", heap.make_subr("gcd", subr_gcd, 0, UINT32_MAX));

  auto subr_lcm = [](VM &vm, uint32_t argc, Value *args) -> Value {
    MpTemp l;
    mp_set_i64(&l.z, 1);
    double ld = 1.0;
    bool exact = true;
    for (uint32_t i = 0; i < argc; ++i) {
      IntOperand x;
      if (!integer_operand(vm, args[i], "lcm", x)) return Value::unspecified();
      exact = exact && x.exact;
      if (exact) {
        // mp_lcm divides by the gcd, so it refuses two zeros; and once any
        // operand is 0, so is the lcm. (lcm 0 0) used to abort vxs.
        MpTemp t;
        const mp_int *x = vxs_as_mp(args[i], t);
        if (mp_iszero(&l.z) || mp_iszero(x)) mp_zero(&l.z);
        else mp_ok(mp_lcm(&l.z, x, &l.z));  // never negative
      }
      ld = (ld == 0.0 || x.d == 0.0) ? 0.0 : std::fabs(ld / gcd_double(ld, x.d) * x.d);
    }
    return exact ? vxs_from_mp(vm, &l.z) : Value::from_double(ld);
  };
  def_global("lcm", heap.make_subr("lcm", subr_lcm, 0, UINT32_MAX));

  def_global("sin", heap.make_subr("sin", [](VM &vm, uint32_t, Value *args) -> Value { if (!vxs_is_number(args[0])) return f32_unary(vm, "sin", args[0], [](double x) { return std::sin(x); }); return Value::from_double(std::sin(vxs_as_num(args[0]))); }, 1, 1));
  def_global("cos", heap.make_subr("cos", [](VM &vm, uint32_t, Value *args) -> Value { if (!vxs_is_number(args[0])) return f32_unary(vm, "cos", args[0], [](double x) { return std::cos(x); }); return Value::from_double(std::cos(vxs_as_num(args[0]))); }, 1, 1));
  def_global("tan", heap.make_subr("tan", [](VM &vm, uint32_t, Value *args) -> Value { if (!vxs_is_number(args[0])) return f32_unary(vm, "tan", args[0], [](double x) { return std::tan(x); }); return Value::from_double(std::tan(vxs_as_num(args[0]))); }, 1, 1));
  def_global("asin", heap.make_subr("asin", [](VM &vm, uint32_t, Value *args) -> Value { if (!vxs_is_number(args[0])) return f32_unary(vm, "asin", args[0], [](double x) { return std::asin(x); }); return Value::from_double(std::asin(vxs_as_num(args[0]))); }, 1, 1));
  def_global("acos", heap.make_subr("acos", [](VM &vm, uint32_t, Value *args) -> Value { if (!vxs_is_number(args[0])) return f32_unary(vm, "acos", args[0], [](double x) { return std::acos(x); }); return Value::from_double(std::acos(vxs_as_num(args[0]))); }, 1, 1));
  def_global("atan", heap.make_subr("atan", [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (any_machine(argc, args)) {
      uint64_t type;
      if (!machine_type_of(vm, "atan", argc, args, type)) return Value::unspecified();
      if (type != Value::MACHINE_F32) return vm.numeric_contract("atan", args[0]);
      const double y = args[0].as_f32();
      return Value::from_f32(static_cast<float>(argc == 1 ? std::atan(y) : std::atan2(y, args[1].as_f32())));
    }
    for (uint32_t i = 0; i < argc; ++i) {
      if (!vxs_is_number(args[i])) return vm.numeric_contract("atan", args[i]);
    }
    if (argc == 1) return Value::from_double(std::atan(vxs_as_num(args[0])));
    return Value::from_double(std::atan2(vxs_as_num(args[0]), vxs_as_num(args[1])));
  }, 1, 2));
  // It used to be a flonum always, so (expt 2 10) was 1024.0.
  def_global("expt", heap.make_subr("expt", [](VM &vm, uint32_t, Value *args) -> Value {
    // An m31 element to an exact integer power: by squaring, the exponent
    // reduced mod p - 1 (Fermat), a negative one through the inverse.
    if (args[0].is_m31() && vxs_is_exact_integer(args[1])) {
      const uint32_t a = args[0].as_m31();
      const int sign = vxs_sign(args[1]);
      if (a == 0) {
        if (sign < 0) return vm.contract_violation("expt", "0 in m31 to a negative power");
        return Value::from_m31(sign == 0 ? 1 : 0);
      }
      MpTemp t, pm1, e;
      mp_set_u32(&pm1.z, kM31 - 1);
      mp_ok(mp_mod(vxs_as_mp(args[1], t), &pm1.z, &e.z));  // in [0, p-1): a^(p-1) = 1
      return Value::from_m31(m31_pow(a, mp_get_u32(&e.z)));
    }
    if (args[0].is_m31() || args[1].is_m31())
      return vm.contract_violation("expt", "an m31 element takes an exact integer power, got " +
                                               vm.format_value(args[0]) + " and " + vm.format_value(args[1]));
    // Two f32s: pow in f64, rounded. Machine integers have no expt.
    if (any_machine(2, args)) {
      uint64_t type;
      if (!machine_type_of(vm, "expt", 2, args, type)) return Value::unspecified();
      if (type != Value::MACHINE_F32) return vm.numeric_contract("expt", args[0]);
      return Value::from_f32(static_cast<float>(std::pow(static_cast<double>(args[0].as_f32()),
                                                          static_cast<double>(args[1].as_f32()))));
    }
    if (!vxs_is_number(args[0])) return vm.numeric_contract("expt", args[0]);
    if (!vxs_is_number(args[1])) return vm.numeric_contract("expt", args[1]);
    // R7RS: an exact base to an exact integer power is exact: (expt 2 10)
    // is 1024, (expt 2 -2) is 1/4, (expt 2/3 2) is 4/9.
    if (vxs_is_exact(args[0]) && vxs_is_exact_integer(args[1])) {
      const int esign = vxs_sign(args[1]);
      // Fixnums to a non-negative power, by squaring in int64, while
      // nothing overflows.
      if (args[0].is_int() && args[1].is_int() && esign >= 0) {
        int64_t base = args[0].as_int(), e = args[1].as_int(), acc = 1;
        bool ok = true;
        while (ok && e > 0) {
          if (e & 1) ok = !__builtin_mul_overflow(acc, base, &acc);
          e >>= 1;
          if (ok && e > 0) ok = !__builtin_mul_overflow(base, base, &base);
        }
        if (ok) return vxs_integer(vm, acc);
      }
      MpTemp nt, dt, rn, rd;
      const mp_int *n, *d;
      vxs_as_ratio(args[0], n, d, nt, dt);
      // 0, 1 and -1 to any power, however large, without computing it.
      if (mp_cmp_d(d, 1) == MP_EQ && mp_count_bits(n) <= 1) {
        if (mp_iszero(n)) {
          if (esign < 0) return vm.contract_violation("expt", "0 to a negative power");
          return Value::from_int(esign == 0 ? 1 : 0);
        }
        if (!mp_isneg(n)) return Value::from_int(1);
        bool odd = args[1].is_int() ? (args[1].as_int() & 1) : mp_isodd(vxs_mp(args[1]));
        return Value::from_int(odd ? -1 : 1);
      }
      const double magnitude = args[1].is_int() ? std::fabs(static_cast<double>(args[1].as_int())) : HUGE_VAL;
      if (static_cast<double>(mp_count_bits(n) + mp_count_bits(d)) * magnitude >
          static_cast<double>(kMaxBignumBits))
        return vm.contract_violation("expt", "the result would pass 2^27 bits, which vxs refuses: " +
                                     vm.format_value(args[0]) + " to the power " + vm.format_value(args[1]));
      const int e = static_cast<int>(magnitude);
      mp_ok(mp_expt_n(n, e, &rn.z));
      mp_ok(mp_expt_n(d, e, &rd.z));
      // A negative power is the reciprocal; vxs_make_ratio moves the sign.
      return esign < 0 ? vxs_make_ratio(vm, &rd.z, &rn.z) : vxs_make_ratio(vm, &rn.z, &rd.z);
    }
    return Value::from_double(std::pow(vxs_as_num(args[0]), vxs_as_num(args[1])));
  }, 2, 2));
  // The log of a bignum past the double range is still finite.
  def_global("log", heap.make_subr("log", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0])) return f32_unary(vm, "log", args[0], [](double x) { return std::log(x); });
    if (vxs_is_exact(args[0]) && vxs_sign(args[0]) > 0 && !args[0].is_int()) {
      // A bignum, or a ratio as log num - log den: (log 1/2^2000) is
      // finite, where its double is 0.
      MpTemp nt, dt;
      const mp_int *n, *d;
      vxs_as_ratio(args[0], n, d, nt, dt);
      return Value::from_double(mp_log(n) - mp_log(d));
    }
    return Value::from_double(std::log(vxs_as_num(args[0])));
  }, 1, 1));
  // log(1+x) and exp(x)-1 without the cancellation near zero: (log1p (- p)) is log(1-p) for a tiny p.
  def_global("log1p", heap.make_subr("log1p", [](VM &vm, uint32_t, Value *args) -> Value { if (!vxs_is_number(args[0])) return f32_unary(vm, "log1p", args[0], [](double x) { return std::log1p(x); }); return Value::from_double(std::log1p(vxs_as_num(args[0]))); }, 1, 1));
  def_global("expm1", heap.make_subr("expm1", [](VM &vm, uint32_t, Value *args) -> Value { if (!vxs_is_number(args[0])) return f32_unary(vm, "expm1", args[0], [](double x) { return std::expm1(x); }); return Value::from_double(std::expm1(vxs_as_num(args[0]))); }, 1, 1));

  // Cons / List
  auto subr_cons = [](VM &vm, uint32_t, Value *args) -> Value {
    return vm.heap.cons(args[0], args[1]);
  };
  def_global("cons", heap.make_subr("cons", subr_cons, 2, 2));

  auto subr_car = [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_cons(args[0])) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] car: contract violation, expected pair, got " + vm.format_value(args[0]);
      }
      return Value::unspecified();
    }
    return Heap::car(args[0]);
  };
  def_global("car", heap.make_subr("car", subr_car, 1, 1));

  auto subr_cdr = [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_cons(args[0])) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] cdr: contract violation, expected pair, got " + vm.format_value(args[0]);
      }
      return Value::unspecified();
    }
    return Heap::cdr(args[0]);
  };
  def_global("cdr", heap.make_subr("cdr", subr_cdr, 1, 1));

  auto subr_set_car = [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_cons(args[0])) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] set-car!: contract violation, expected pair, got " + vm.format_value(args[0]);
      }
      return Value::unspecified();
    }
    Heap::set_car(args[0], args[1]);
    return Value::unspecified();
  };
  def_global("set-car!", heap.make_subr("set-car!", subr_set_car, 2, 2));

  auto subr_set_cdr = [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_cons(args[0])) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] set-cdr!: contract violation, expected pair, got " + vm.format_value(args[0]);
      }
      return Value::unspecified();
    }
    Heap::set_cdr(args[0], args[1]);
    return Value::unspecified();
  };
  def_global("set-cdr!", heap.make_subr("set-cdr!", subr_set_cdr, 2, 2));

// The compound accessors used to return nil when a step hit a non-pair,
// which is wrong twice over: R7RS defines (cadr x) as (car (cdr x)), so
// (cadr '(1)) is (car '()) and must fail — and car itself DOES fail here,
// so the two disagreed. A short list silently yielded () and the mistake
// surfaced somewhere else entirely.
//
// Fails the way car does (fiber error state, not raise_contract), because
// a contract violation is a violation whichever procedure notices it. See
// MANUAL section 6 on the two mechanisms and which way they converge.
#define CXR_STEP(name, v) \
  if (!Heap::is_cons(v)) { \
    if (vm.current_fiber) { \
      vm.current_fiber->state = Fiber::State::Error; \
      vm.current_fiber->error_message = \
          "[VM Error] " #name ": contract violation, expected a pair at every " \
          "step, got " + vm.format_value(v); \
    } \
    return Value::unspecified(); \
  }

#define DEF_CXR2(name, op1, op2) \
  def_global(#name, heap.make_subr(#name, [](VM &vm, uint32_t, Value *args) -> Value { \
    Value v = args[0]; \
    CXR_STEP(name, v) \
    v = Heap::op2(v); \
    CXR_STEP(name, v) \
    return Heap::op1(v); \
  }, 1, 1));

#define DEF_CXR3(name, op1, op2, op3) \
  def_global(#name, heap.make_subr(#name, [](VM &vm, uint32_t, Value *args) -> Value { \
    Value v = args[0]; \
    CXR_STEP(name, v) \
    v = Heap::op3(v); \
    CXR_STEP(name, v) \
    v = Heap::op2(v); \
    CXR_STEP(name, v) \
    return Heap::op1(v); \
  }, 1, 1));

#define DEF_CXR4(name, op1, op2, op3, op4) \
  def_global(#name, heap.make_subr(#name, [](VM &vm, uint32_t, Value *args) -> Value { \
    Value v = args[0]; \
    CXR_STEP(name, v) \
    v = Heap::op4(v); \
    CXR_STEP(name, v) \
    v = Heap::op3(v); \
    CXR_STEP(name, v) \
    v = Heap::op2(v); \
    CXR_STEP(name, v) \
    return Heap::op1(v); \
  }, 1, 1));

  DEF_CXR2(caar, car, car)
  DEF_CXR2(cadr, car, cdr)
  DEF_CXR2(cdar, cdr, car)
  DEF_CXR2(cddr, cdr, cdr)

  DEF_CXR3(caaar, car, car, car)
  DEF_CXR3(caadr, car, car, cdr)
  DEF_CXR3(cadar, car, cdr, car)
  DEF_CXR3(caddr, car, cdr, cdr)
  DEF_CXR3(cdaar, cdr, car, car)
  DEF_CXR3(cdadr, cdr, car, cdr)
  DEF_CXR3(cddar, cdr, cdr, car)
  DEF_CXR3(cdddr, cdr, cdr, cdr)

  DEF_CXR4(caaaar, car, car, car, car)
  DEF_CXR4(caaadr, car, car, car, cdr)
  DEF_CXR4(caadar, car, car, cdr, car)
  DEF_CXR4(caaddr, car, car, cdr, cdr)
  DEF_CXR4(cadaar, car, cdr, car, car)
  DEF_CXR4(cadadr, car, cdr, car, cdr)
  DEF_CXR4(caddar, car, cdr, cdr, car)
  DEF_CXR4(cadddr, car, cdr, cdr, cdr)
  DEF_CXR4(cdaaar, cdr, car, car, car)
  DEF_CXR4(cdaadr, cdr, car, car, cdr)
  DEF_CXR4(cdadar, cdr, car, cdr, car)
  DEF_CXR4(cdaddr, cdr, car, cdr, cdr)
  DEF_CXR4(cddaar, cdr, cdr, car, car)
  DEF_CXR4(cddadr, cdr, cdr, car, cdr)
  DEF_CXR4(cdddar, cdr, cdr, cdr, car)
  DEF_CXR4(cddddr, cdr, cdr, cdr, cdr)

#undef DEF_CXR2
#undef DEF_CXR3
#undef DEF_CXR4

  auto subr_list = [](VM &vm, uint32_t argc, Value *args) -> Value {
    Value res = Value::nil();
    vm.push_temp_root(&res);
    for (int i = static_cast<int>(argc) - 1; i >= 0; --i) {
      res = vm.heap.cons(args[i], res);
    }
    vm.pop_temp_root();
    return res;
  };
  def_global("list", heap.make_subr("list", subr_list, 0, UINT32_MAX));

  auto subr_length = [](VM &, uint32_t, Value *args) -> Value {
    int64_t len = 0;
    Value cur = args[0];
    while (Heap::is_cons(cur)) {
      ++len;
      cur = Heap::cdr(cur);
    }
    return Value::from_int(len);
  };
  def_global("length", heap.make_subr("length", subr_length, 1, 1));

  auto subr_reverse = [](VM &vm, uint32_t, Value *args) -> Value {
    Value cur = args[0];
    Value res = Value::nil();
    vm.push_temp_root(&res);
    while (Heap::is_cons(cur)) {
      res = vm.heap.cons(Heap::car(cur), res);
      cur = Heap::cdr(cur);
    }
    vm.pop_temp_root();
    return res;
  };
  def_global("reverse", heap.make_subr("reverse", subr_reverse, 1, 1));

  auto subr_append = [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (argc == 0) return Value::nil();
    if (argc == 1) return args[0];
    std::vector<Value> all_items;
    for (uint32_t i = 0; i < argc - 1; ++i) {
      Value cur = args[i];
      while (Heap::is_cons(cur)) {
        all_items.push_back(Heap::car(cur));
        cur = Heap::cdr(cur);
      }
    }
    Value res = args[argc - 1];
    vm.push_temp_root(&res);
    for (auto it = all_items.rbegin(); it != all_items.rend(); ++it) {
      res = vm.heap.cons(*it, res);
    }
    vm.pop_temp_root();
    return res;
  };
  def_global("append", heap.make_subr("append", subr_append, 0, UINT32_MAX));

  // High-order procedures
  auto subr_apply = [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (argc < 2) return Value::unspecified();
    Value fn = args[0];
    std::vector<Value> flat_args;
    for (uint32_t i = 1; i < argc - 1; ++i) {
      flat_args.push_back(args[i]);
    }
    Value lst = args[argc - 1];
    while (Heap::is_cons(lst)) {
      flat_args.push_back(Heap::car(lst));
      lst = Heap::cdr(lst);
    }
    return vm.call_value(fn, static_cast<uint32_t>(flat_args.size()), flat_args.data());
  };
  def_global("apply", heap.make_subr("apply", subr_apply, 2, UINT32_MAX));

  auto subr_values = [](VM &vm, uint32_t argc, Value *args) -> Value {
    // A single value is returned bare, not wrapped — see
    // Heap::make_multivalue's comment. Ordinary code calling an ordinary
    // procedure (which implicitly "returns one value") never needs to
    // know values exists at all.
    if (argc == 1) return args[0];
    return vm.heap.make_multivalue(std::vector<Value>(args, args + argc));
  };
  def_global("values", heap.make_subr("values", subr_values, 0, UINT32_MAX));

  auto subr_call_with_values = [](VM &vm, uint32_t, Value *args) -> Value {
    Value producer = args[0];
    Value consumer = args[1];
    Value result = Value::unspecified();
    vm.push_temp_root(&result);
    result = vm.call_value(producer, 0, nullptr);
    std::vector<Value> consumer_args;
    if (Heap::is_multivalue(result)) {
      ObjVector *ov = result.as_ptr<ObjVector>();
      consumer_args.assign(ov->data, ov->data + ov->size);
    } else {
      consumer_args.push_back(result);
    }
    vm.pop_temp_root();
    if (Heap::is_subr(consumer)) {
      ObjSubr *subr = consumer.as_ptr<ObjSubr>();
      uint32_t n = static_cast<uint32_t>(consumer_args.size());
      if (n < subr->min_args || n > subr->max_args) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message =
            "[VM Error] call-with-values: consumer expected a different number of values, got " + std::to_string(n);
        return Value::unspecified();
      }
      return vm.call_subr(subr, n, consumer_args.data());
    }
    return vm.call_value(consumer, static_cast<uint32_t>(consumer_args.size()), consumer_args.data());
  };
  def_global("call-with-values", heap.make_subr("call-with-values", subr_call_with_values, 2, 2));

  auto subr_map = [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (argc < 2) return Value::nil();
    Value fn = args[0];
    // Builds the result in reverse call-order by consing onto `res`
    // immediately after each call, rather than collecting raw call outputs
    // into a std::vector first — an output value is a fresh allocation
    // reachable from nothing else, so parking several of them in an
    // unrooted C++ container while further calls run (and might GC) would
    // leave the earlier ones to be collected out from under it. `res`
    // itself stays protected via push_temp_root the whole time, and
    // mark_roots re-reads it fresh on every collection, so it always sees
    // wherever the chain-in-progress currently is.
    if (argc == 2) {
      Value cur = args[1];
      Rooted res(vm.heap);
      // `out` IS ROOTED, and the cons below is why. A subr returns a bare
      // Value: unlike a closure's result, which the callee leaves in a
      // fiber stack slot that mark_fiber reaches, nothing refers to it but
      // this local -- and heap.cons allocates, so the collection it may
      // trigger takes the very value it was called to store. The result
      // then has the right LENGTH and elements that are not pairs.
      Rooted out(vm.heap);
      while (Heap::is_cons(cur)) {
        Value elem = Heap::car(cur);
        out = Value::nil();
        out = vm.call_value(fn, 1, &elem);
        res = vm.heap.cons(out, res);
        cur = Heap::cdr(cur);
      }

      // `res` STAYS ROOTED across the reversal. Dropping it here and
      // rooting only `forward` was a use-after-free: the reversal itself
      // allocates, that cons can collect, and the reversed-so-far chain in
      // `res` is reachable from nothing else — so the walk read freed
      // memory. Found by ASan on vx-test.scm, which allocates hard enough
      // to land a collection inside this loop.
      Rooted forward(vm.heap);
      while (Heap::is_cons(res)) {
        forward = vm.heap.cons(Heap::car(res), forward);
        res = Heap::cdr(res);
      }
      return forward;
    }
    // N-ary map: (map proc list1 list2 ...)
    std::vector<Value> lists(args + 1, args + argc);
    Value res = Value::nil();
    vm.push_temp_root(&res);
    while (true) {
      for (Value l : lists) {
        if (!Heap::is_cons(l)) goto done_map;
      }
      std::vector<Value> step_args;
      step_args.reserve(lists.size());
      for (size_t i = 0; i < lists.size(); ++i) {
        step_args.push_back(Heap::car(lists[i]));
        lists[i] = Heap::cdr(lists[i]);
      }
      // Rooted for the same reason as the two-argument path above.
      Value out = Value::nil();
      vm.push_temp_root(&out);
      out = vm.call_value(fn, static_cast<uint32_t>(step_args.size()), step_args.data());
      res = vm.heap.cons(out, res);
      vm.pop_temp_root();   // out
    }
  done_map:
    // Same rooting fix as the 2-argument path above: `res` must survive
    // the reversal, which allocates.
    Value forward = Value::nil();
    vm.push_temp_root(&forward);
    while (Heap::is_cons(res)) {
      forward = vm.heap.cons(Heap::car(res), forward);
      res = Heap::cdr(res);
    }
    vm.pop_temp_root();   // forward
    vm.pop_temp_root();   // res
    return forward;
  };
  def_global("map", heap.make_subr("map", subr_map, 2, UINT32_MAX));

  auto subr_for_each = [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (argc < 2) return Value::unspecified();
    Value fn = args[0];
    if (argc == 2) {
      Value cur = args[1];
      while (Heap::is_cons(cur)) {
        Value elem = Heap::car(cur);
        vm.call_value(fn, 1, &elem);
        cur = Heap::cdr(cur);
      }
      // A proper list's walk always ends at nil; anything else (a vector,
      // an improper/dotted tail, ...) means the argument was never a list
      // to begin with, rather than "an empty one" — for-each only walks
      // lists (see vector-for-each/string-for-each for the vector/string
      // equivalents), so make that loud instead of quietly doing nothing.
      if (!cur.is_nil()) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] for-each: not a proper list, got " + vm.format_value(args[1]);
      }
      return Value::unspecified();
    }
    // N-ary for-each
    std::vector<Value> lists(args + 1, args + argc);
    while (true) {
      bool any_ended = false;
      for (Value l : lists) {
        if (!Heap::is_cons(l)) {
          any_ended = true;
          if (!l.is_nil()) {
            vm.current_fiber->state = Fiber::State::Error;
            vm.current_fiber->error_message = "[VM Error] for-each: not a proper list, got " + vm.format_value(l);
          }
        }
      }
      if (any_ended) return Value::unspecified();
      std::vector<Value> step_args;
      step_args.reserve(lists.size());
      for (size_t i = 0; i < lists.size(); ++i) {
        step_args.push_back(Heap::car(lists[i]));
        lists[i] = Heap::cdr(lists[i]);
      }
      vm.call_value(fn, static_cast<uint32_t>(step_args.size()), step_args.data());
    }
    return Value::unspecified();
  };
  def_global("for-each", heap.make_subr("for-each", subr_for_each, 2, UINT32_MAX));

  def_global("list-ref", heap.make_subr("list-ref", [](VM &vm, uint32_t, Value *args) -> Value {
    Value cur = args[0];
    double kd;
    if (!vxs_count_arg(vm, args[1], "list-ref", kd)) return Value::unspecified();
    int64_t k = static_cast<int64_t>(kd);
    while (k > 0 && Heap::is_cons(cur)) {
      cur = Heap::cdr(cur);
      --k;
    }
    if (k == 0 && Heap::is_cons(cur)) return Heap::car(cur);
    if (vm.current_fiber) {
      vm.current_fiber->state = Fiber::State::Error;
      vm.current_fiber->error_message = "[VM Error] list-ref: index out of bounds";
    }
    return Value::unspecified();
  }, 2, 2));

  def_global("list-tail", heap.make_subr("list-tail", [](VM &vm, uint32_t, Value *args) -> Value {
    Value cur = args[0];
    double kd;
    if (!vxs_count_arg(vm, args[1], "list-tail", kd)) return Value::unspecified();
    int64_t k = static_cast<int64_t>(kd);
    while (k > 0 && Heap::is_cons(cur)) {
      cur = Heap::cdr(cur);
      --k;
    }
    return cur;
  }, 2, 2));

  def_global("read", heap.make_subr("read", [](VM &vm, uint32_t argc, Value *args) -> Value {
    return read_datum(vm, argc, args, /*program=*/false);
  }, 0, 1));

  // (read-constant [port]) reads a datum as program text reads a literal
  // constant: its strings are immutable. A host answer read this way goes
  // into a map as a key without a copy. `read` keeps R7RS's mutable strings.
  def_global("read-constant", heap.make_subr("read-constant", [](VM &vm, uint32_t argc, Value *args) -> Value {
    return read_datum(vm, argc, args, /*program=*/true);
  }, 0, 1));

  auto subr_filter = [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (argc != 2) return Value::nil();
    Value fn = args[0];
    Value cur = args[1];
    std::vector<Value> results;
    while (Heap::is_cons(cur)) {
      Value elem = Heap::car(cur);
      Value match = Value::boolean_false();
      match = vm.call_value(fn, 1, &elem);
      if (match.is_bool() ? match.as_bool() : !match.is_nil()) {
        results.push_back(elem);
      }
      cur = Heap::cdr(cur);
    }
    Value res = Value::nil();
    vm.push_temp_root(&res);
    for (auto it = results.rbegin(); it != results.rend(); ++it) {
      res = vm.heap.cons(*it, res);
    }
    vm.pop_temp_root();
    return res;
  };
  def_global("filter", heap.make_subr("filter", subr_filter, 2, 2));

  auto subr_null_p = [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_nil());
  };
  def_global("null?", heap.make_subr("null?", subr_null_p, 1, 1));

  auto subr_pair_p = [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(Heap::is_cons(args[0]));
  };
  def_global("pair?", heap.make_subr("pair?", subr_pair_p, 1, 1));

  def_global("boolean?", heap.make_subr("boolean?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_bool());
  }, 1, 1));

  // The machine numbers are numbers, and real, and say what they are: a
  // u32 or an i32 is an exact integer, an f32 inexact. They still don't
  // mix with the tower: exact? says what a number is, not what it adds to.
  def_global("number?", heap.make_subr("number?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(vxs_is_number(args[0]) || args[0].is_machine());
  }, 1, 1));

  def_global("complex?", heap.make_subr("complex?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(vxs_is_number(args[0]) || args[0].is_machine());
  }, 1, 1));

  def_global("rational?", heap.make_subr("rational?", [](VM &, uint32_t, Value *args) -> Value {
    // R7RS: an infinity or a NaN is real but not rational.
    if (args[0].is_double()) return Value::from_bool(std::isfinite(args[0].as_double()));
    if (args[0].is_f32()) return Value::from_bool(std::isfinite(args[0].as_f32()));
    return Value::from_bool(vxs_is_exact(args[0]) || args[0].is_machine());
  }, 1, 1));

  def_global("real?", heap.make_subr("real?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(vxs_is_number(args[0]) || args[0].is_machine());
  }, 1, 1));

  def_global("integer?", heap.make_subr("integer?", [](VM &, uint32_t, Value *args) -> Value {
    if (vxs_is_exact_integer(args[0]) || args[0].is_u32() || args[0].is_i32()) return Value::boolean_true();
    if (args[0].is_double() || args[0].is_f32()) {
      double d = args[0].is_double() ? args[0].as_double() : args[0].as_f32();
      return Value::from_bool(!std::isnan(d) && !std::isinf(d) && std::floor(d) == d);
    }
    return Value::boolean_false();
  }, 1, 1));

  def_global("exact?", heap.make_subr("exact?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(vxs_is_exact(args[0]) || args[0].is_u32() || args[0].is_i32());
  }, 1, 1));

  def_global("inexact?", heap.make_subr("inexact?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_double() || args[0].is_f32());
  }, 1, 1));

  // R7RS: a fixnum or a bignum; a ratio is exact but not an integer. So is
  // a u32 or an i32, by the same definition.
  def_global("exact-integer?", heap.make_subr("exact-integer?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(vxs_is_exact_integer(args[0]) || args[0].is_u32() || args[0].is_i32());
  }, 1, 1));

  def_global("u32?", heap.make_subr("u32?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_u32());
  }, 1, 1));
  def_global("i32?", heap.make_subr("i32?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_i32());
  }, 1, 1));
  def_global("f32?", heap.make_subr("f32?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_f32());
  }, 1, 1));
  def_global("m31?", heap.make_subr("m31?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_m31());
  }, 1, 1));

  // (m31 x): the class of x in the field of order p = 2^31 - 1. An element
  // is a class, so any member names it: (m31 -1) is p - 1, and a ratio n/d
  // is n times the inverse of d, if p does not divide d.
  def_global("m31", heap.make_subr("m31", [](VM &vm, uint32_t, Value *args) -> Value {
    uint32_t r;
    std::string why;
    if (!m31_of(args[0], r, why)) {
      if (!vxs_is_number(args[0]) && !args[0].is_machine()) return vm.numeric_contract("m31", args[0]);
      return vm.contract_violation("m31", vm.format_value(args[0]) + ": " + why);
    }
    return Value::from_m31(r);
  }, 1, 1));

  // Conversions into the machine types. (u32 x) and (i32 x) take any real
  // whose value, truncated toward zero as WGSL's u32(x) does, is in the
  // type's range, and refuse the rest: a GPU saturates, and the host
  // flags what the device would hide. (u32-wrap n) and (i32-wrap n) take
  // an integer's low 32 bits instead, the two's complement view, as a hash
  // or an RNG wants. (f32 x) rounds any real to the nearest f32.
  def_global("u32", heap.make_subr("u32", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0]) && !args[0].is_machine()) return vm.numeric_contract("u32", args[0]);
    int64_t v;
    if (!machine_int_of(args[0], false, true, v))
      return vm.contract_violation("u32", vm.format_value(args[0]) + " is outside the u32 range; (u32-wrap n) takes the low 32 bits of an integer");
    return Value::from_u32(static_cast<uint32_t>(v));
  }, 1, 1));
  def_global("i32", heap.make_subr("i32", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0]) && !args[0].is_machine()) return vm.numeric_contract("i32", args[0]);
    int64_t v;
    if (!machine_int_of(args[0], true, true, v))
      return vm.contract_violation("i32", vm.format_value(args[0]) + " is outside the i32 range; (i32-wrap n) takes the low 32 bits of an integer");
    return Value::from_i32(static_cast<int32_t>(v));
  }, 1, 1));
  def_global("f32", heap.make_subr("f32", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0]) && !args[0].is_machine()) return vm.numeric_contract("f32", args[0]);
    return Value::from_f32(f32_of(args[0]));
  }, 1, 1));
  // (f64 x): any real as a flonum. Widening an f32, a u32 or an i32 is
  // exact; an exact number rounds to the nearest double.
  def_global("f64", heap.make_subr("f64", [](VM &vm, uint32_t, Value *args) -> Value {
    if (args[0].is_f32()) return Value::from_double(args[0].as_f32());
    if (args[0].is_u32()) return Value::from_double(args[0].as_u32());
    if (args[0].is_i32()) return Value::from_double(args[0].as_i32());
    if (!vxs_is_number(args[0])) return vm.numeric_contract("f64", args[0]);
    return Value::from_double(vxs_as_num(args[0]));
  }, 1, 1));
  def_global("u32-wrap", heap.make_subr("u32-wrap", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_exact_integer(args[0]) && !args[0].is_u32() && !args[0].is_i32())
      return vm.contract_violation("u32-wrap", "expected an integer, got " + vm.format_value(args[0]));
    return Value::from_u32(to_u32(args[0]));
  }, 1, 1));
  def_global("i32-wrap", heap.make_subr("i32-wrap", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_exact_integer(args[0]) && !args[0].is_u32() && !args[0].is_i32())
      return vm.contract_violation("i32-wrap", "expected an integer, got " + vm.format_value(args[0]));
    return Value::from_i32(static_cast<int32_t>(to_u32(args[0])));
  }, 1, 1));

  // R7RS: s and k - s^2, for s the largest integer whose square is at
  // most k.
  def_global("exact-integer-sqrt", heap.make_subr("exact-integer-sqrt", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_exact_integer(args[0]) || vxs_sign(args[0]) < 0)
      return vm.contract_violation("exact-integer-sqrt",
                                   "expected a non-negative exact integer, got " + vm.format_value(args[0]));
    MpTemp t, s, rest;
    const mp_int *k = vxs_as_mp(args[0], t);
    mp_ok(mp_sqrt(k, &s.z));
    mp_ok(mp_sqr(&s.z, &rest.z));
    mp_ok(mp_sub(k, &rest.z, &rest.z));
    Value root = vxs_from_mp(vm, &s.z);
    vm.push_temp_root(&root);
    Value remainder = vxs_from_mp(vm, &rest.z);
    vm.push_temp_root(&remainder);
    Value out = vm.heap.make_multivalue(std::vector<Value>{root, remainder});
    vm.pop_temp_root();
    vm.pop_temp_root();
    return out;
  }, 1, 1));

  // SRFI 151: the bits of n in two's complement, less the sign bit: 0 for
  // 0 and -1, 3 for 7 and for -8, 4 for 8.
  def_global("integer-length", heap.make_subr("integer-length", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_exact_integer(args[0]))
      return vm.contract_violation("integer-length", "expected an exact integer, got " + vm.format_value(args[0]));
    if (args[0].is_int()) {
      const int64_t n = args[0].as_int();
      const uint64_t m = n < 0 ? ~static_cast<uint64_t>(n) : static_cast<uint64_t>(n);
      return Value::from_int(m == 0 ? 0 : 64 - __builtin_clzll(m));
    }
    const mp_int *z = vxs_mp(args[0]);
    if (!mp_isneg(z)) return Value::from_int(mp_count_bits(z));
    MpTemp t;  // -n - 1, the complement
    mp_ok(mp_neg(z, &t.z));
    mp_ok(mp_sub_d(&t.z, 1, &t.z));
    return Value::from_int(mp_count_bits(&t.z));
  }, 1, 1));

  // R7RS: the simplest rational within y of x, (rationalize 3/10 1/10) is
  // 1/3, inexact if either argument is: (rationalize .3 1/10) is
  // 0.3333333333333333. Simplest is the smallest denominator; between
  // numbers of either sign it is 0.
  def_global("rationalize", heap.make_subr("rationalize", [](VM &vm, uint32_t, Value *args) -> Value {
    for (int i = 0; i < 2; ++i)
      if (!vxs_is_number(args[i])) return vm.numeric_contract("rationalize", args[i]);
    const bool inexact = args[0].is_double() || args[1].is_double();
    if (inexact) {
      const double x = vxs_as_num(args[0]), y = std::fabs(vxs_as_num(args[1]));
      if (std::isnan(x) || std::isnan(y) || (std::isinf(x) && std::isinf(y)))
        return Value::from_double(std::numeric_limits<double>::quiet_NaN());
      if (std::isinf(x)) return Value::from_double(x);  // within any finite y, only x
      if (std::isinf(y)) return Value::from_double(0.0);  // every number, so 0
    }
    MpTemp xn, xd, yn, yd, lo, hi, t, den, den2, rn, rd;
    rational_parts(args[0], &xn.z, &xd.z);
    rational_parts(args[1], &yn.z, &yd.z);
    mp_ok(mp_abs(&yn.z, &yn.z));
    // x - y and x + y over the common denominator xd yd.
    mp_ok(mp_mul(&xn.z, &yd.z, &lo.z));
    mp_ok(mp_mul(&yn.z, &xd.z, &t.z));
    mp_ok(mp_add(&lo.z, &t.z, &hi.z));
    mp_ok(mp_sub(&lo.z, &t.z, &lo.z));
    mp_ok(mp_mul(&xd.z, &yd.z, &den.z));
    mp_ok(mp_copy(&den.z, &den2.z));
    if (mp_isneg(&lo.z) == mp_isneg(&hi.z) && !mp_iszero(&lo.z) && !mp_iszero(&hi.z)) {
      const bool neg = mp_isneg(&hi.z);
      if (neg) {  // the mirror image: simplest in [-hi, -lo], negated
        mp_ok(mp_neg(&hi.z, &t.z));
        mp_ok(mp_neg(&lo.z, &hi.z));
        mp_exch(&t.z, &lo.z);
      }
      simplest_rational(&lo.z, &den.z, &hi.z, &den2.z, &rn.z, &rd.z);
      if (neg) mp_ok(mp_neg(&rn.z, &rn.z));
    } else {
      mp_zero(&rn.z);
      mp_set_u32(&rd.z, 1);
    }
    if (inexact) return Value::from_double(vxs_ratio_to_double(&rn.z, &rd.z));
    return vxs_make_ratio(vm, &rn.z, &rd.z);
  }, 2, 2));

  // R7RS: of a number in lowest terms, the denominator positive; of a
  // flonum, of its exact value, made inexact: (numerator 0.5) is 1.0.
  def_global("numerator", heap.make_subr("numerator", [](VM &vm, uint32_t, Value *args) -> Value {
    Value v = args[0];
    if (vxs_is_exact_integer(v)) return v;
    if (Heap::is_ratio(v)) {
      MpTemp n;
      mp_ok(mp_copy(&v.as_ptr<ObjRatio>()->num, &n.z));
      return vxs_from_mp(vm, &n.z);
    }
    if (!v.is_double() || !std::isfinite(v.as_double()))
      return vm.contract_violation("numerator", "expected a rational number, got " + vm.format_value(v));
    Value e = vxs_double_to_exact(vm, v.as_double());
    if (!Heap::is_ratio(e)) return v;
    return Value::from_double(vxs_bignum_to_double(&e.as_ptr<ObjRatio>()->num));
  }, 1, 1));
  def_global("denominator", heap.make_subr("denominator", [](VM &vm, uint32_t, Value *args) -> Value {
    Value v = args[0];
    if (vxs_is_exact_integer(v)) return Value::from_int(1);
    if (Heap::is_ratio(v)) {
      MpTemp d;
      mp_ok(mp_copy(&v.as_ptr<ObjRatio>()->den, &d.z));
      return vxs_from_mp(vm, &d.z);
    }
    if (!v.is_double() || !std::isfinite(v.as_double()))
      return vm.contract_violation("denominator", "expected a rational number, got " + vm.format_value(v));
    Value e = vxs_double_to_exact(vm, v.as_double());
    if (!Heap::is_ratio(e)) return Value::from_double(1.0);
    return Value::from_double(vxs_bignum_to_double(&e.as_ptr<ObjRatio>()->den));
  }, 1, 1));

  def_global("nan?", heap.make_subr("nan?", [](VM &, uint32_t, Value *args) -> Value {
    if (args[0].is_f32()) return Value::from_bool(std::isnan(args[0].as_f32()));
    return Value::from_bool(args[0].is_double() && std::isnan(args[0].as_double()));
  }, 1, 1));

  def_global("infinite?", heap.make_subr("infinite?", [](VM &, uint32_t, Value *args) -> Value {
    if (args[0].is_f32()) return Value::from_bool(std::isinf(args[0].as_f32()));
    return Value::from_bool(args[0].is_double() && std::isinf(args[0].as_double()));
  }, 1, 1));

  def_global("finite?", heap.make_subr("finite?", [](VM &, uint32_t, Value *args) -> Value {
    if (vxs_is_exact(args[0]) || args[0].is_u32() || args[0].is_i32()) return Value::boolean_true();
    if (args[0].is_f32()) return Value::from_bool(std::isfinite(args[0].as_f32()));
    return Value::from_bool(args[0].is_double() && std::isfinite(args[0].as_double()));
  }, 1, 1));

  def_global("square", heap.make_subr("square", [](VM &vm, uint32_t, Value *args) -> Value {
    if (args[0].has_machine_tag()) {
      Value both[2] = {args[0], args[0]};
      return machine_arith(vm, 2, both, '*', "square");
    }
    if (!vxs_is_number(args[0])) return vm.numeric_contract("square", args[0]);
    // exact_arith checks the int64 product, which a 48-bit fixnum squared
    // can pass, and goes to a bignum if it does.
    if (vxs_is_exact_integer(args[0])) return exact_arith(vm, args[0], args[0], ArithOp::Mul);
    if (Heap::is_ratio(args[0])) return rational_arith(vm, args[0], args[0], ArithOp::Mul);
    double d = vxs_as_num(args[0]);
    return Value::from_double(d * d);
  }, 1, 1));

  def_global("string?", heap.make_subr("string?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(Heap::is_string(args[0]));
  }, 1, 1));

  def_global("char?", heap.make_subr("char?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char());
  }, 1, 1));

  def_global("symbol?", heap.make_subr("symbol?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_symbol());
  }, 1, 1));

  def_global("vector?", heap.make_subr("vector?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(Heap::is_vector(args[0]));
  }, 1, 1));

  def_global("keyword?", heap.make_subr("keyword?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_keyword());
  }, 1, 1));

  def_global("map?", heap.make_subr("map?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(Heap::is_map(args[0]));
  }, 1, 1));

  def_global("list?", heap.make_subr("list?", [](VM &, uint32_t, Value *args) -> Value {
    Value slow = args[0];
    Value fast = args[0];
    while (Heap::is_cons(fast)) {
      fast = Heap::cdr(fast);
      if (fast.is_nil()) return Value::boolean_true();
      if (!Heap::is_cons(fast)) return Value::boolean_false();
      fast = Heap::cdr(fast);
      slow = Heap::cdr(slow);
      if (fast.raw == slow.raw) return Value::boolean_false(); // cycle
    }
    return Value::from_bool(fast.is_nil());
  }, 1, 1));

  def_global("char=?", heap.make_subr("char=?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && args[1].is_char() && args[0].as_char() == args[1].as_char());
  }, 2, 2));

  def_global("char<?", heap.make_subr("char<?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && args[1].is_char() && args[0].as_char() < args[1].as_char());
  }, 2, 2));

  def_global("char<=?", heap.make_subr("char<=?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && args[1].is_char() && args[0].as_char() <= args[1].as_char());
  }, 2, 2));

  def_global("char>?", heap.make_subr("char>?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && args[1].is_char() && args[0].as_char() > args[1].as_char());
  }, 2, 2));

  def_global("char>=?", heap.make_subr("char>=?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && args[1].is_char() && args[0].as_char() >= args[1].as_char());
  }, 2, 2));

  def_global("char-ci=?", heap.make_subr("char-ci=?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && args[1].is_char() && std::tolower(static_cast<unsigned char>(args[0].as_char())) == std::tolower(static_cast<unsigned char>(args[1].as_char())));
  }, 2, 2));

  def_global("char-ci<?", heap.make_subr("char-ci<?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && args[1].is_char() && std::tolower(static_cast<unsigned char>(args[0].as_char())) < std::tolower(static_cast<unsigned char>(args[1].as_char())));
  }, 2, 2));

  def_global("char-ci<=?", heap.make_subr("char-ci<=?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && args[1].is_char() && std::tolower(static_cast<unsigned char>(args[0].as_char())) <= std::tolower(static_cast<unsigned char>(args[1].as_char())));
  }, 2, 2));

  def_global("char-ci>?", heap.make_subr("char-ci>?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && args[1].is_char() && std::tolower(static_cast<unsigned char>(args[0].as_char())) > std::tolower(static_cast<unsigned char>(args[1].as_char())));
  }, 2, 2));

  def_global("char-ci>=?", heap.make_subr("char-ci>=?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && args[1].is_char() && std::tolower(static_cast<unsigned char>(args[0].as_char())) >= std::tolower(static_cast<unsigned char>(args[1].as_char())));
  }, 2, 2));

  def_global("char-alphabetic?", heap.make_subr("char-alphabetic?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && std::isalpha(static_cast<unsigned char>(args[0].as_char())));
  }, 1, 1));

  def_global("char-numeric?", heap.make_subr("char-numeric?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && std::isdigit(static_cast<unsigned char>(args[0].as_char())));
  }, 1, 1));

  def_global("char-whitespace?", heap.make_subr("char-whitespace?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && std::isspace(static_cast<unsigned char>(args[0].as_char())));
  }, 1, 1));

  def_global("char-upper-case?", heap.make_subr("char-upper-case?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && std::isupper(static_cast<unsigned char>(args[0].as_char())));
  }, 1, 1));

  def_global("char-lower-case?", heap.make_subr("char-lower-case?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_char() && std::islower(static_cast<unsigned char>(args[0].as_char())));
  }, 1, 1));

  def_global("char-upcase", heap.make_subr("char-upcase", [](VM &, uint32_t, Value *args) -> Value {
    if (!args[0].is_char()) return args[0];
    return Value::from_char(static_cast<char>(std::toupper(static_cast<unsigned char>(args[0].as_char()))));
  }, 1, 1));

  def_global("char-downcase", heap.make_subr("char-downcase", [](VM &, uint32_t, Value *args) -> Value {
    if (!args[0].is_char()) return args[0];
    return Value::from_char(static_cast<char>(std::tolower(static_cast<unsigned char>(args[0].as_char()))));
  }, 1, 1));

  def_global("char->integer", heap.make_subr("char->integer", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_int(static_cast<uint8_t>(args[0].as_char()));
  }, 1, 1));

  def_global("integer->char", heap.make_subr("integer->char", [](VM &vm, uint32_t, Value *args) -> Value {
    double n;
    if (!vxs_count_arg(vm, args[0], "integer->char", n)) return Value::unspecified();
    if (n > 255.0) {
      vxs_fail(vm, "integer->char: characters are 8-bit here, got " + vm.format_value(args[0]));
      return Value::unspecified();
    }
    return Value::from_char(static_cast<char>(static_cast<uint8_t>(n)));
  }, 1, 1));

  def_global("string=?", heap.make_subr("string=?", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0]) || !Heap::is_string(args[1])) return Value::boolean_false();
    return Value::from_bool(args[0].as_ptr<ObjString>()->view() == args[1].as_ptr<ObjString>()->view());
  }, 2, 2));

  def_global("string<?", heap.make_subr("string<?", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0]) || !Heap::is_string(args[1])) return Value::boolean_false();
    return Value::from_bool(args[0].as_ptr<ObjString>()->view() < args[1].as_ptr<ObjString>()->view());
  }, 2, 2));

  def_global("string<=?", heap.make_subr("string<=?", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0]) || !Heap::is_string(args[1])) return Value::boolean_false();
    return Value::from_bool(args[0].as_ptr<ObjString>()->view() <= args[1].as_ptr<ObjString>()->view());
  }, 2, 2));

  def_global("string>?", heap.make_subr("string>?", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0]) || !Heap::is_string(args[1])) return Value::boolean_false();
    return Value::from_bool(args[0].as_ptr<ObjString>()->view() > args[1].as_ptr<ObjString>()->view());
  }, 2, 2));

  def_global("string>=?", heap.make_subr("string>=?", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0]) || !Heap::is_string(args[1])) return Value::boolean_false();
    return Value::from_bool(args[0].as_ptr<ObjString>()->view() >= args[1].as_ptr<ObjString>()->view());
  }, 2, 2));

  def_global("string-ci=?", heap.make_subr("string-ci=?", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0]) || !Heap::is_string(args[1])) return Value::boolean_false();
    return Value::from_bool(ci_compare(args[0].as_ptr<ObjString>()->view(), args[1].as_ptr<ObjString>()->view()) == 0);
  }, 2, 2));

  def_global("string-ci<?", heap.make_subr("string-ci<?", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0]) || !Heap::is_string(args[1])) return Value::boolean_false();
    return Value::from_bool(ci_compare(args[0].as_ptr<ObjString>()->view(), args[1].as_ptr<ObjString>()->view()) < 0);
  }, 2, 2));

  def_global("string-ci<=?", heap.make_subr("string-ci<=?", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0]) || !Heap::is_string(args[1])) return Value::boolean_false();
    return Value::from_bool(ci_compare(args[0].as_ptr<ObjString>()->view(), args[1].as_ptr<ObjString>()->view()) <= 0);
  }, 2, 2));

  def_global("string-ci>?", heap.make_subr("string-ci>?", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0]) || !Heap::is_string(args[1])) return Value::boolean_false();
    return Value::from_bool(ci_compare(args[0].as_ptr<ObjString>()->view(), args[1].as_ptr<ObjString>()->view()) > 0);
  }, 2, 2));

  def_global("string-ci>=?", heap.make_subr("string-ci>=?", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0]) || !Heap::is_string(args[1])) return Value::boolean_false();
    return Value::from_bool(ci_compare(args[0].as_ptr<ObjString>()->view(), args[1].as_ptr<ObjString>()->view()) >= 0);
  }, 2, 2));

  // Display / Output — all take an optional trailing port argument,
  // defaulting to the VM's current output port (ordinarily stdout,
  // unless within-output-to-file has temporarily rebound it).
  def_global("display", heap.make_subr("display", [](VM &vm, uint32_t argc, Value *args) -> Value {
    vm.display_value(args[0], *resolve_out(vm, argc, args, 1));
    return Value::unspecified();
  }, 1, 2));

  def_global("newline", heap.make_subr("newline", [](VM &vm, uint32_t argc, Value *args) -> Value {
    *resolve_out(vm, argc, args, 0) << std::endl;
    return Value::unspecified();
  }, 0, 1));

  def_global("write-char", heap.make_subr("write-char", [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (args[0].is_char()) {
      resolve_out(vm, argc, args, 1)->put(args[0].as_char());
    }
    return Value::unspecified();
  }, 1, 2));

  def_global("write", heap.make_subr("write", [](VM &vm, uint32_t argc, Value *args) -> Value {
    *resolve_out(vm, argc, args, 1) << vm.format_value(args[0]);
    return Value::unspecified();
  }, 1, 2));

  // format — four directives and no more:
  //   ~a  display (human-readable, strings unquoted)
  //   ~s  write   (machine-readable, strings quoted)
  //   ~%  newline
  //   ~~  a literal tilde
  //
  // Deliberately NOT Common Lisp's FORMAT. That is a genuinely powerful
  // mini-language — ~{~a~^, ~} to emit a comma-separated argument list is
  // exactly what code generation wants — and also a famously write-only
  // one, with iteration, conditionals and argument-jumping. The iteration
  // directive is the thin end of that wedge; a `join` procedure written in
  // Scheme reads better than a directive nobody can remember.
  //
  // Destination follows the usual convention: a leading port writes there
  // and returns unspecified, otherwise the result is returned as a string.
  def_global("format", heap.make_subr("format", [](VM &vm, uint32_t argc, Value *args) -> Value {
    uint32_t i = 0;
    ObjPort *dest = nullptr;
    if (argc > 0 && Heap::is_port(args[0])) {
      dest = args[0].as_ptr<ObjPort>();
      i = 1;
    }
    if (i >= argc || !Heap::is_string(args[i])) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message =
            "[VM Error] format: expected a format string";
      }
      return Value::unspecified();
    }
    std::string_view fmt = args[i].as_ptr<ObjString>()->view();
    uint32_t next_arg = i + 1;
    std::ostringstream buf;
    for (size_t k = 0; k < fmt.size(); ++k) {
      if (fmt[k] != '~' || k + 1 == fmt.size()) { buf << fmt[k]; continue; }
      char d = fmt[++k];
      switch (d) {
        case 'a': case 'A':
          if (next_arg < argc) vm.display_value(args[next_arg++], buf);
          break;
        case 's': case 'S':
          if (next_arg < argc) buf << vm.format_value(args[next_arg++]);
          break;
        case '%': case 'n': buf << '\n'; break;
        case '~': buf << '~'; break;
        default:
          // Unknown directive: emit it verbatim rather than guessing.
          buf << '~' << d;
          break;
      }
    }
    if (dest) {
      if (dest->out) *dest->out << buf.str();
      return Value::unspecified();
    }
    return vm.heap.make_string(buf.str());
  }, 1, UINT32_MAX));

  // %set-current-output-port! — internal-only (reserved-name convention,
  // see %bracket-vector/%brace-map), not exported as a general Scheme
  // mutator. make-parameter and parameterize are the R7RS-shaped way to
  // rebind dynamic state, and parameterize calls this for the port
  // parameters; so does the with-output-to-file bootstrap, wrapped in
  // unwind-protect for the restore-on-every-exit guarantee that used to
  // live in ScopedOutPortRebind/ScopedPortCloser (removed — cleanup is
  // now a language feature, not a C++ RAII pattern reinvented per call
  // site).
  def_global("%set-current-output-port!", heap.make_subr("%set-current-output-port!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (Heap::is_port(args[0])) vm.set_out_port(args[0]);
    return Value::unspecified();
  }, 1, 1));
  def_global("%set-current-input-port!", heap.make_subr("%set-current-input-port!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (Heap::is_port(args[0])) vm.set_in_port(args[0]);
    return Value::unspecified();
  }, 1, 1));

  // The parameter bindings in force, and their replacement: the two
  // primitives under make-parameter and parameterize (lib/prelude.scm).
  // Per fiber, as the ports are; see Fiber::params.
  def_global("%parameter-bindings", heap.make_subr("%parameter-bindings", [](VM &vm, uint32_t, Value *) -> Value {
    return vm.effective_params();
  }, 0, 0));
  def_global("%set-parameter-bindings!", heap.make_subr("%set-parameter-bindings!", [](VM &vm, uint32_t, Value *args) -> Value {
    vm.set_params(args[0]);
    return Value::unspecified();
  }, 1, 1));

  def_global("open-input-file", heap.make_subr("open-input-file", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0])) return Value::boolean_false();
    auto ifs = open_input_with_fallback(std::string(args[0].as_ptr<ObjString>()->view()));
    if (!ifs) return Value::boolean_false();
    return vm.heap.make_input_file_port(std::move(ifs));
  }, 1, 1));

  def_global("open-output-file", heap.make_subr("open-output-file", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0])) return Value::boolean_false();
    auto ofs = std::make_unique<std::ofstream>(std::string(args[0].as_ptr<ObjString>()->view()));
    if (!ofs->is_open()) return Value::boolean_false();
    return vm.heap.make_output_file_port(std::move(ofs));
  }, 1, 1));

  // --- Bytes and views -----------------------------------------------
  // Untyped storage plus typed views. See the ObjBytes/ObjView comments for
  // why the element type lives on the view rather than the buffer.
  def_global("make-bytes", heap.make_subr("make-bytes", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!args[0].is_int() || args[0].as_int() < 0 || args[0].as_int() > UINT32_MAX) {
      vm.raise_contract("make-bytes: expected a non-negative length, got " +
                        vm.format_value(args[0]));
    }
    return vm.heap.make_bytes(static_cast<size_t>(args[0].as_int()));
  }, 1, 1));

  //--- records ------------------------------------------------------------
  // The primitives define-record-type expands into. Deliberately %-named
  // (the reserved-name convention): nothing outside the prelude macro
  // should be reaching for a field by index, because the whole point of a
  // nominal type is that its layout is not part of its interface.

  // (%record tag name field ...) — tag is a fresh object per record TYPE.
  def_global("%record", heap.make_subr("%record", [](VM &vm, uint32_t argc, Value *args) -> Value {
    Value rv = vm.heap.make_record(args[0], args[1]);
    auto *rec = rv.as_ptr<ObjRecord>();
    // The fields are still on the caller's stack and therefore rooted,
    // and a std::vector grows outside the collected heap, so nothing here
    // can be collected out from under us.
    rec->fields.reserve(argc - 2);
    for (uint32_t i = 2; i < argc; ++i) rec->fields.push_back(args[i]);
    // allocate() charged an empty record; charge the fields too, as the
    // sweep counts them (obj_allocated_size), so collections come on time.
    vm.heap.note_extra_bytes(rec->fields.capacity() * sizeof(Value));
    return rv;
  }, 2, UINT32_MAX));

  // (%make-record-type name apply write): a record type's descriptor, a
  // record of the VM's record_type_tag. apply and write are procedures
  // (a closure or a primitive) or #f.
  record_type_tag = heap.cons(Value::from_symbol_id(intern("record-type")), Value::nil());
  def_global("%make-record-type", heap.make_subr("%make-record-type", [](VM &vm, uint32_t, Value *args) -> Value {
    for (int i : {1, 2})
      if (!args[i].is_false() && !Heap::is_closure(args[i]) && !Heap::is_subr(args[i]))
        return vm.contract_violation("define-record-type",
                                     std::string(i == 1 ? ":apply" : ":write") +
                                         " takes a procedure, got " + vm.format_value(args[i]));
    Value d = vm.heap.make_record(vm.record_type_tag, Value::from_symbol_id(vm.intern("record-type")));
    auto *rec = d.as_ptr<ObjRecord>();
    rec->fields = {args[0], args[1], args[2]};
    vm.heap.note_extra_bytes(rec->fields.capacity() * sizeof(Value));
    return d;
  }, 3, 3));

  // --- The dispatch support Emmy's generic arithmetic is built on ----------
  //
  // (make-generic-operator name fast fallback): a procedure that calls fast
  // when every argument is a built-in number (of the tower, a machine
  // number or an m31 element) and fallback otherwise, each with the same
  // arguments. fast may be #f, and is meant to be a primitive: then g:+ of
  // numbers costs about what + does, while anything else reaches Scheme
  // with a proper call, so tail calls and yields work across it.
  {
    Value d = heap.make_record(record_type_tag, Value::from_symbol_id(intern("record-type")));
    generic_operator_type = d;   // rooted from here on
    auto *rec = d.as_ptr<ObjRecord>();
    rec->fields = {Value::from_symbol_id(intern("generic-operator")), Value::boolean_false(),
                   Value::boolean_false()};
  }
  def_global("make-generic-operator", heap.make_subr("make-generic-operator", [](VM &vm, uint32_t, Value *args) -> Value {
    auto procedure = [](Value p) { return Heap::is_closure(p) || Heap::is_subr(p); };
    if (!args[0].is_symbol())
      return vm.contract_violation("make-generic-operator", "its name is a symbol, got " + vm.format_value(args[0]));
    if (!args[1].is_false() && !procedure(args[1]))
      return vm.contract_violation("make-generic-operator",
                                   "fast is a procedure or #f, got " + vm.format_value(args[1]));
    if (!procedure(args[2]))
      return vm.contract_violation("make-generic-operator",
                                   "fallback is a procedure, got " + vm.format_value(args[2]));
    Value g = vm.heap.make_record(vm.generic_operator_type, Value::from_symbol_id(vm.intern("generic-operator")));
    auto *rec = g.as_ptr<ObjRecord>();
    rec->fields = {args[0], args[1], args[2]};
    vm.heap.note_extra_bytes(rec->fields.capacity() * sizeof(Value));
    return g;
  }, 3, 3));
  def_global("generic-operator?", heap.make_subr("generic-operator?", [](VM &vm, uint32_t, Value *args) -> Value {
    return Value::from_bool(vm.is_generic_operator(args[0]));
  }, 1, 1));
  def_global("generic-operator-name", heap.make_subr("generic-operator-name", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vm.is_generic_operator(args[0]))
      return vm.contract_violation("generic-operator-name", "expected a generic operator, got " + vm.format_value(args[0]));
    return args[0].as_ptr<ObjRecord>()->fields[GENERIC_NAME];
  }, 1, 1));

  // (kind-of x): what x is, in one step, for dispatch. A record's kind is
  // its record type; anything else's is a symbol naming its built-in kind.
  // The numbers name their representation's meaning, not its storage: a
  // fixnum and a bignum are both exact-integer.
  def_global("kind-of", heap.make_subr("kind-of", [](VM &vm, uint32_t, Value *args) -> Value {
    const Value x = args[0];
    auto k = [&vm](const char *name) { return Value::from_symbol_id(vm.intern(name)); };
    if (vxs_is_exact_integer(x)) return k("exact-integer");
    if (x.is_double()) return k("flonum");
    if (x.is_m31()) return k("m31");
    if (x.is_u32()) return k("u32");
    if (x.is_i32()) return k("i32");
    if (x.is_f32()) return k("f32");
    if (x.is_bool()) return k("boolean");
    if (x.is_char()) return k("char");
    if (x.is_nil()) return k("null");
    if (x.is_keyword()) return k("keyword");
    if (x.is_symbol()) return k("symbol");
    if (x.is_eof()) return k("eof-object");
    if (x.is_unspecified()) return k("unspecified");
    if (!x.is_ptr()) return k("unknown");
    switch (x.as_ptr<Obj>()->type) {
      case ObjType::Record: return x.as_ptr<ObjRecord>()->tag;
      case ObjType::Ratio: return k("ratio");
      case ObjType::Cons: return k("pair");
      case ObjType::Vector: return k("vector");
      case ObjType::String: return k("string");
      case ObjType::Symbol: return k("symbol");
      case ObjType::Map: return k("map");
      case ObjType::Closure: case ObjType::Subr: return k("procedure");
      case ObjType::Bytes: return k("bytes");
      case ObjType::View: return k("view");
      case ObjType::Port: return k("port");
      case ObjType::Future: return k("future");
      case ObjType::Generator: return k("generator");
      default: return k("unknown");
    }
  }, 1, 1));

  // (procedure-arity f): (min . max), the counts of arguments f takes, max
  // #f when there is no upper bound. For an applicable record, its :apply
  // procedure's less the record itself; for a generic operator, its fast
  // procedure's if it has one, else its fallback's. A procedure written
  // with a rest argument (case-lambda's, a parameter) says (n . #f), which
  // is what it accepts, not what it means.
  def_global("procedure-arity", heap.make_subr("procedure-arity", [](VM &vm, uint32_t, Value *args) -> Value {
    Value f = args[0];
    uint32_t lo = 0, hi = UINT32_MAX;
    uint32_t less = 0;
    for (int depth = 0; depth < 2; ++depth) {
      if (vm.is_generic_operator(f)) {
        const ObjRecord *g = f.as_ptr<ObjRecord>();
        f = g->fields[GENERIC_FAST].is_false() ? g->fields[GENERIC_FALLBACK] : g->fields[GENERIC_FAST];
      } else if (vm.is_applicable_record(f)) {
        f = vm.record_type_slot(f, RECORD_TYPE_APPLY);
        less = 1;
      } else {
        break;
      }
    }
    if (Heap::is_closure(f)) {
      const ObjClosure *c = f.as_ptr<ObjClosure>();
      lo = c->arity;
      hi = c->is_variadic ? UINT32_MAX : c->arity;
    } else if (Heap::is_subr(f)) {
      const ObjSubr *s = f.as_ptr<ObjSubr>();
      lo = s->min_args;
      hi = s->max_args;
    } else if (f.is_keyword() || Heap::is_map(f) || Heap::is_vector(f)) {
      lo = 1;
      hi = 2;
    } else {
      return vm.contract_violation("procedure-arity", "expected a procedure, got " + vm.format_value(args[0]));
    }
    if (less > lo) return vm.contract_violation("procedure-arity", "its :apply procedure takes no record");
    lo -= less;
    if (hi != UINT32_MAX) hi -= less;
    Value max = hi == UINT32_MAX ? Value::boolean_false() : Value::from_int(hi);
    return vm.heap.cons(Value::from_int(lo), max);
  }, 1, 1));

  def_global("record?", heap.make_subr("record?", [](VM &, uint32_t, Value *args) -> Value {
    return Heap::is_record(args[0]) ? Value::boolean_true() : Value::boolean_false();
  }, 1, 1));

  // Identity, not shape: a record of a DIFFERENT type with the same field
  // count is refused, which is the whole difference between a nominal
  // type and a tagged vector.
  def_global("%record-is?", heap.make_subr("%record-is?", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_record(args[0])) return Value::boolean_false();
    return args[0].as_ptr<ObjRecord>()->tag == args[1] ? Value::boolean_true()
                                                       : Value::boolean_false();
  }, 2, 2));

  def_global("%record-ref", heap.make_subr("%record-ref", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_record(args[0])) vm.raise_contract("%record-ref: not a record");
    auto *rec = args[0].as_ptr<ObjRecord>();
    double i_d = vxs_count_or_raise(vm, args[1], "%record-ref");
    long i = static_cast<long>(i_d);
    if (i < 0 || static_cast<size_t>(i) >= rec->fields.size()) {
      vm.raise_contract("%record-ref: field index out of range");
    }
    return rec->fields[static_cast<size_t>(i)];
  }, 2, 2));

  def_global("%record-set!", heap.make_subr("%record-set!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_record(args[0])) vm.raise_contract("%record-set!: not a record");
    auto *rec = args[0].as_ptr<ObjRecord>();
    double i_d = vxs_count_or_raise(vm, args[1], "%record-set!");
    long i = static_cast<long>(i_d);
    if (i < 0 || static_cast<size_t>(i) >= rec->fields.size()) {
      vm.raise_contract("%record-set!: field index out of range");
    }
    rec->fields[static_cast<size_t>(i)] = args[2];
    return Value::unspecified();
  }, 3, 3));

  // (rng-fill-uniform! rng view start count low high)
  // (rng-fill-flip!    rng view start count p)
  //
  // One uniform per element, transformed exactly as random_uniform and
  // flip do on the device. rng-fill-unit! is the raw generator operation
  // and stays (0,1); these are the DISTRIBUTION operations and take the
  // same parameters their scalar samplers do.
  def_global("rng-fill-uniform!", heap.make_subr("rng-fill-uniform!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_bytes(args[0])) vm.raise_contract("rng-fill-uniform!: expected an rng");
    if (!Heap::is_view(args[1]))  vm.raise_contract("rng-fill-uniform!: expected a view");
    auto *b = args[0].as_ptr<ObjBytes>();
    if (b->data.size() != 13 * 4) vm.raise_contract("rng-fill-uniform!: not an rng state buffer");
    ObjView *view = args[1].as_ptr<ObjView>();
    double start_d = vxs_count_or_raise(vm, args[2], "rng-fill-uniform!");
    long start = static_cast<long>(start_d);
    double count_d = vxs_count_or_raise(vm, args[3], "rng-fill-uniform!");
    long count = static_cast<long>(count_d);
    if (start < 0 || count < 0 || start + count > static_cast<long>(view->count)) {
      vm.raise_contract("rng-fill-uniform!: range out of bounds for this view");
    }
    Operand low, high;
    if (!vxs_operand(vm, args[4], "rng-fill-uniform!", "low",  start, count, low) ||
        !vxs_operand(vm, args[5], "rng-fill-uniform!", "high", start, count, high)) {
      return Value::unspecified();
    }
    uint32_t *w = reinterpret_cast<uint32_t *>(b->data.data());
    uint8_t *base = view->bytes.as_ptr<ObjBytes>()->data.data() + view->offset;
    for (long i = 0; i < count; ++i) {
      double m = static_cast<double>(vxs_rng_u32(w) >> 9);
      double a = m / 8388608.0;
      if (a < 5.9604645e-8) a = 5.9604645e-8;
      size_t j = static_cast<size_t>(start + i);
      double lo = low.at(j), hi = high.at(j);
      double u = (hi - lo) * a + lo;
      if (u < lo) u = lo;                 // random_uniform's max(low, u)
      uint8_t *p = base + static_cast<size_t>(start + i) * view->stride;
      switch (view->elem) {
        case ElemType::F32: { float x = static_cast<float>(u); std::memcpy(p, &x, 4); break; }
        case ElemType::F64: { std::memcpy(p, &u, 8); break; }
        default: vm.raise_contract("rng-fill-uniform!: needs an :f32 or :f64 view");
      }
    }
    return Value::unspecified();
  }, 6, 6));

  // Written as 1.0 / 0.0 rather than booleans, because the buffer is
  // numeric and logpdf-sum-flip reads it back the same way. A view holds
  // numbers; a Scheme boolean has nowhere to live in one.
  def_global("rng-fill-flip!", heap.make_subr("rng-fill-flip!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_bytes(args[0])) vm.raise_contract("rng-fill-flip!: expected an rng");
    if (!Heap::is_view(args[1]))  vm.raise_contract("rng-fill-flip!: expected a view");
    auto *b = args[0].as_ptr<ObjBytes>();
    if (b->data.size() != 13 * 4) vm.raise_contract("rng-fill-flip!: not an rng state buffer");
    ObjView *view = args[1].as_ptr<ObjView>();
    double start_d = vxs_count_or_raise(vm, args[2], "rng-fill-flip!");
    long start = static_cast<long>(start_d);
    double count_d = vxs_count_or_raise(vm, args[3], "rng-fill-flip!");
    long count = static_cast<long>(count_d);
    if (start < 0 || count < 0 || start + count > static_cast<long>(view->count)) {
      vm.raise_contract("rng-fill-flip!: range out of bounds for this view");
    }
    Operand prob;
    if (!vxs_operand(vm, args[4], "rng-fill-flip!", "p", start, count, prob)) {
      return Value::unspecified();
    }
    uint32_t *w = reinterpret_cast<uint32_t *>(b->data.data());
    uint8_t *base = view->bytes.as_ptr<ObjBytes>()->data.data() + view->offset;
    for (long i = 0; i < count; ++i) {
      double m = static_cast<double>(vxs_rng_u32(w) >> 9);
      double a = m / 8388608.0;
      if (a < 5.9604645e-8) a = 5.9604645e-8;
      // flip is random_uniform(0,1) < prob, and random_uniform(0,1) is
      // max(0, a) which is a. Same one draw, same comparison.
      double v = (a < prob.at(static_cast<size_t>(start + i))) ? 1.0 : 0.0;
      uint8_t *p = base + static_cast<size_t>(start + i) * view->stride;
      switch (view->elem) {
        case ElemType::F32: { float x = static_cast<float>(v); std::memcpy(p, &x, 4); break; }
        case ElemType::F64: { std::memcpy(p, &v, 8); break; }
        default: vm.raise_contract("rng-fill-flip!: needs an :f32 or :f64 view");
      }
    }
    return Value::unspecified();
  }, 5, 5));

  // (lgamma x) — log of the absolute value of the gamma function.
  //
  // std::lgamma rather than a hand-rolled Lanczos: it is more accurate and
  // it is already there. NOTE for whenever the device needs one — WGSL has
  // no lgamma, so a shader version will have to be an approximation, and
  // it must be checked against THIS rather than the other way round. The
  // host is the oracle everywhere else here; no reason to invert that for
  // the one function where the device has to approximate.
  def_global("lgamma", heap.make_subr("lgamma", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0])) vm.raise_contract("lgamma: contract violation, expected a number, got " + vm.format_value(args[0]) + vm.machine_advice(args[0]));
    return Value::from_double(std::lgamma(vxs_as_num(args[0])));
  }, 1, 1));

  //--- buffer reductions ---------------------------------------------------
  // The shape inference actually has: M candidates, each scored against N
  // observations. That is M sums over N, NOT an M-by-N matrix — the matrix
  // is reduced along N immediately, so materialising it would cost 40MB at
  // M=1000, N=10000 and evict the cache for nothing. The outer dimension
  // stays an ordinary Scheme loop; only the inner one comes down here.

  // (logpdf-sum-normal view start count loc scale) -> scalar
  def_global("logpdf-sum-normal", heap.make_subr("logpdf-sum-normal", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_view(args[0])) vm.raise_contract("logpdf-sum-normal: expected a view");
    ObjView *v = args[0].as_ptr<ObjView>();
    double start_d = vxs_count_or_raise(vm, args[1], "logpdf-sum-normal");
    long start = static_cast<long>(start_d);
    double count_d = vxs_count_or_raise(vm, args[2], "logpdf-sum-normal");
    long count = static_cast<long>(count_d);
    if (start < 0 || count < 0 || start + count > static_cast<long>(v->count)) {
      vm.raise_contract("logpdf-sum-normal: range out of bounds for this view");
    }
    // loc and scale may each be a number or a COLUMN. A fitted curve makes
    // loc differ per element while scale stays fixed, so requiring them to
    // agree either way would cost a Scheme loop or a column of identical
    // numbers.
    Operand loc, scale;
    if (!vxs_operand(vm, args[3], "logpdf-sum-normal", "loc",   start, count, loc)) {
      return Value::unspecified();
    }
    if (!vxs_operand(vm, args[4], "logpdf-sum-normal", "scale", start, count, scale)) {
      return Value::unspecified();
    }
    // log(scale) still hoists when scale is a constant, which is the
    // common case; a per-element scale pays a log each, as it must.
    const bool k_fixed = (scale.view == nullptr);
    const double k_const = k_fixed ? 0.9189385175704956 + std::log(scale.scalar) : 0.0;
    double sum = 0.0;
    for (long i = 0; i < count; ++i) {
      size_t j = static_cast<size_t>(start + i);
      double sc = scale.at(j);
      double f = (vxs_view_load(v, j) - loc.at(j)) / sc;
      sum += -0.5 * f * f - (k_fixed ? k_const : 0.9189385175704956 + std::log(sc));
    }
    return Value::from_double(sum);
  }, 5, 5));

  // (logpdf-sum-uniform view start count low high) -> scalar
  //
  // Anything outside the support makes the whole sum -inf, and a REAL
  // -inf is returned. The first version of this returned -1e30 on the
  // theory that an infinity propagates as NaN — which was wrong three
  // ways. The scalar logpdf-uniform already returns -inf (it is log(0)),
  // so a fast path returning anything else disagrees with the function it
  // accelerates; lib/stat.wgsl returns -inf too, so it broke the
  // host/device correspondence; and -inf behaves correctly wherever a
  // log-weight is actually used — (+ -inf x) is -inf and (exp -inf) is 0,
  // so an impossible candidate gets exactly zero probability.
  //
  // Where the two differ, -inf minus -inf is NaN and that is the HONEST
  // answer: the ratio of two impossibilities is undefined, while -1e30
  // would have quietly reported them as equally likely.
  def_global("logpdf-sum-uniform", heap.make_subr("logpdf-sum-uniform", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_view(args[0])) vm.raise_contract("logpdf-sum-uniform: expected a view");
    ObjView *v = args[0].as_ptr<ObjView>();
    double start_d = vxs_count_or_raise(vm, args[1], "logpdf-sum-uniform");
    long start = static_cast<long>(start_d);
    double count_d = vxs_count_or_raise(vm, args[2], "logpdf-sum-uniform");
    long count = static_cast<long>(count_d);
    if (start < 0 || count < 0 || start + count > static_cast<long>(v->count)) {
      vm.raise_contract("logpdf-sum-uniform: range out of bounds for this view");
    }
    Operand low, high;
    if (!vxs_operand(vm, args[3], "logpdf-sum-uniform", "low",  start, count, low) ||
        !vxs_operand(vm, args[4], "logpdf-sum-uniform", "high", start, count, high)) {
      return Value::unspecified();
    }
    double sum = 0.0;
    for (long i = 0; i < count; ++i) {
      size_t j = static_cast<size_t>(start + i);
      double x = vxs_view_load(v, j), lo = low.at(j), hi = high.at(j);
      if (x < lo || x > hi) {
        return Value::from_double(-std::numeric_limits<double>::infinity());
      }
      sum += -std::log(hi - lo);
    }
    return Value::from_double(sum);
  }, 5, 5));

  // (logpdf-sum-flip view start count p) -> scalar
  // Values are read as 1.0 for true and anything else for false, matching
  // how a filled buffer of flips is written.
  def_global("logpdf-sum-flip", heap.make_subr("logpdf-sum-flip", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_view(args[0])) vm.raise_contract("logpdf-sum-flip: expected a view");
    ObjView *v = args[0].as_ptr<ObjView>();
    double start_d = vxs_count_or_raise(vm, args[1], "logpdf-sum-flip");
    long start = static_cast<long>(start_d);
    double count_d = vxs_count_or_raise(vm, args[2], "logpdf-sum-flip");
    long count = static_cast<long>(count_d);
    double p = vxs_real_or_raise(vm, args[3], "logpdf-sum-flip");
    if (start < 0 || count < 0 || start + count > static_cast<long>(v->count)) {
      vm.raise_contract("logpdf-sum-flip: range out of bounds for this view");
    }
    // Counting first and taking two logs at the end, rather than a log per
    // element: the sum is n1*log(p) + n0*log1p(-p) exactly.
    long ones = 0;
    for (long i = 0; i < count; ++i) {
      if (vxs_view_load(v, static_cast<size_t>(start + i)) == 1.0) ++ones;
    }
    long zeros = count - ones;
    double sum = 0.0;
    if (ones  > 0) sum += static_cast<double>(ones)  * std::log(p);
    if (zeros > 0) sum += static_cast<double>(zeros) * std::log1p(-p);
    return Value::from_double(sum);
  }, 4, 4));

  // (logpdf-sum-exponential view start count lambda) -> scalar
  // NAME: the last word is the DISTRIBUTION, as in logpdf-sum-normal —
  // not an instruction to exponentiate. "exponential" being both a
  // distribution and an operation is an unfortunate collision the family
  // pattern has to carry.
  def_global("logpdf-sum-exponential", heap.make_subr("logpdf-sum-exponential", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_view(args[0])) vm.raise_contract("logpdf-sum-exponential: expected a view");
    ObjView *v = args[0].as_ptr<ObjView>();
    double start_d = vxs_count_or_raise(vm, args[1], "logpdf-sum-exponential");
    long start = static_cast<long>(start_d);
    double count_d = vxs_count_or_raise(vm, args[2], "logpdf-sum-exponential");
    long count = static_cast<long>(count_d);
    double lambda = vxs_real_or_raise(vm, args[3], "logpdf-sum-exponential");
    if (start < 0 || count < 0 || start + count > static_cast<long>(v->count)) {
      vm.raise_contract("logpdf-sum-exponential: range out of bounds for this view");
    }
    const double loglam = std::log(lambda);
    double sum = 0.0;
    for (long i = 0; i < count; ++i) {
      double x = vxs_view_load(v, static_cast<size_t>(start + i));
      if (x < 0.0) return Value::from_double(-std::numeric_limits<double>::infinity());
      sum += loglam - lambda * x;
    }
    return Value::from_double(sum);
  }, 4, 4));

  // (logpdf-sum-gamma view start count alpha lambda) -> scalar
  // lambda is the RATE, matching random-gamma, which multiplies a
  // Gamma(alpha, theta=1) draw by 1/lambda.
  def_global("logpdf-sum-gamma", heap.make_subr("logpdf-sum-gamma", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_view(args[0])) vm.raise_contract("logpdf-sum-gamma: expected a view");
    ObjView *v = args[0].as_ptr<ObjView>();
    double start_d = vxs_count_or_raise(vm, args[1], "logpdf-sum-gamma");
    long start = static_cast<long>(start_d);
    double count_d = vxs_count_or_raise(vm, args[2], "logpdf-sum-gamma");
    long count = static_cast<long>(count_d);
    double alpha = vxs_real_or_raise(vm, args[3], "logpdf-sum-gamma");
    double lambda = vxs_real_or_raise(vm, args[4], "logpdf-sum-gamma");
    if (start < 0 || count < 0 || start + count > static_cast<long>(v->count)) {
      vm.raise_contract("logpdf-sum-gamma: range out of bounds for this view");
    }
    // alpha*log(lambda) - lgamma(alpha) is constant across the buffer, so
    // it is computed once and multiplied in — the arrangement the scalar
    // version cannot make.
    const double k = alpha * std::log(lambda) - std::lgamma(alpha);
    double sum = static_cast<double>(count) * k;
    for (long i = 0; i < count; ++i) {
      double x = vxs_view_load(v, static_cast<size_t>(start + i));
      if (x <= 0.0) return Value::from_double(-std::numeric_limits<double>::infinity());
      sum += (alpha - 1.0) * std::log(x) - lambda * x;
    }
    return Value::from_double(sum);
  }, 5, 5));

  // (logpdf-sum-beta view start count alpha beta) -> scalar
  // lbeta = lgamma(a) + lgamma(b) - lgamma(a+b) is constant across the
  // buffer, so it is computed once — the arrangement the scalar version
  // cannot make.
  def_global("logpdf-sum-beta", heap.make_subr("logpdf-sum-beta", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_view(args[0])) vm.raise_contract("logpdf-sum-beta: expected a view");
    ObjView *v = args[0].as_ptr<ObjView>();
    double start_d = vxs_count_or_raise(vm, args[1], "logpdf-sum-beta");
    long start = static_cast<long>(start_d);
    double count_d = vxs_count_or_raise(vm, args[2], "logpdf-sum-beta");
    long count = static_cast<long>(count_d);
    double a = vxs_real_or_raise(vm, args[3], "logpdf-sum-beta");
    double b = vxs_real_or_raise(vm, args[4], "logpdf-sum-beta");
    if (start < 0 || count < 0 || start + count > static_cast<long>(v->count)) {
      vm.raise_contract("logpdf-sum-beta: range out of bounds for this view");
    }
    const double lb = std::lgamma(a) + std::lgamma(b) - std::lgamma(a + b);
    double sum = -static_cast<double>(count) * lb;
    for (long i = 0; i < count; ++i) {
      double x = vxs_view_load(v, static_cast<size_t>(start + i));
      if (x <= 0.0 || x >= 1.0) {
        return Value::from_double(-std::numeric_limits<double>::infinity());
      }
      sum += (a - 1.0) * std::log(x) + (b - 1.0) * std::log1p(-x);
    }
    return Value::from_double(sum);
  }, 5, 5));

  // (logsumexp view start count) -> log(sum(exp(x_i)))
  //
  // Native for CORRECTNESS rather than speed — the counts here are small.
  // The naive form overflows for anything above ~709 and underflows to
  // zero below ~-745, and log-weights routinely live out there. Shifting
  // by the maximum first is exact and cannot overflow, and it is precisely
  // the step someone rewriting this from the formula leaves out.
  def_global("logsumexp", heap.make_subr("logsumexp", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_view(args[0])) vm.raise_contract("logsumexp: expected a view");
    ObjView *v = args[0].as_ptr<ObjView>();
    double start_d = vxs_count_or_raise(vm, args[1], "logsumexp");
    long start = static_cast<long>(start_d);
    double count_d = vxs_count_or_raise(vm, args[2], "logsumexp");
    long count = static_cast<long>(count_d);
    if (start < 0 || count < 0 || start + count > static_cast<long>(v->count)) {
      vm.raise_contract("logsumexp: range out of bounds for this view");
    }
    // The sum of nothing is zero, whose log is -inf — the identity that
    // makes logsumexp over an empty range compose with a non-empty one.
    if (count == 0) return Value::from_double(-std::numeric_limits<double>::infinity());
    double mx = vxs_view_load(v, static_cast<size_t>(start));
    for (long i = 1; i < count; ++i) {
      double x = vxs_view_load(v, static_cast<size_t>(start + i));
      if (x > mx) mx = x;
    }
    double acc = 0.0;
    for (long i = 0; i < count; ++i) {
      acc += std::exp(vxs_view_load(v, static_cast<size_t>(start + i)) - mx);
    }
    return Value::from_double(mx + std::log(acc));
  }, 3, 3));

  //--- erfc and friends ---------------------------------------------------
  // See vxs_erfc above for why these are native. lib/vxs/dist.scm keeps a
  // Scheme transcription beside the WGSL as the readable reference; layer
  // 22 asserts the two agree.

  def_global("erfc", heap.make_subr("erfc", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0])) vm.raise_contract("erfc: contract violation, expected a number, got " + vm.format_value(args[0]) + vm.machine_advice(args[0]));
    return Value::from_double(vxs_erfc(vxs_as_num(args[0])));
  }, 1, 1));

  def_global("inv-erfc", heap.make_subr("inv-erfc", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0])) vm.raise_contract("inv-erfc: contract violation, expected a number, got " + vm.format_value(args[0]) + vm.machine_advice(args[0]));
    return Value::from_double(vxs_inv_erfc(vxs_as_num(args[0])));
  }, 1, 1));

  def_global("inv-erf", heap.make_subr("inv-erf", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0])) vm.raise_contract("inv-erf: contract violation, expected a number, got " + vm.format_value(args[0]) + vm.machine_advice(args[0]));
    return Value::from_double(vxs_inv_erf(vxs_as_num(args[0])));
  }, 1, 1));

  // Bulk normals, the whole loop native. Consumes exactly one uniform per
  // draw and transforms it exactly as random_normal does on the device:
  //   u = max(-1, 2a - 1)        random_uniform(-1, 1)
  //   n = loc + scale * sqrt(2) * inv_erf(u)
  // Deviating from that order would break the correspondence this file
  // exists to preserve, however tempting a cheaper transform looks.
  def_global("rng-fill-normal!", heap.make_subr("rng-fill-normal!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_bytes(args[0])) vm.raise_contract("rng-fill-normal!: expected an rng");
    if (!Heap::is_view(args[1]))  vm.raise_contract("rng-fill-normal!: expected a view");
    auto *b = args[0].as_ptr<ObjBytes>();
    if (b->data.size() != 13 * 4) vm.raise_contract("rng-fill-normal!: not an rng state buffer");
    ObjView *view = args[1].as_ptr<ObjView>();
    // start and count only — loc and scale may each be a view, and are
    // checked by vxs_operand below.
    if (!vxs_is_number(args[2]) || !vxs_is_number(args[3])) {
      vm.raise_contract("rng-fill-normal!: expected (rng view start count loc scale)");
    }
    double start_d = vxs_count_or_raise(vm, args[2], "rng-fill-normal!");
    long start = static_cast<long>(start_d);
    double count_d = vxs_count_or_raise(vm, args[3], "rng-fill-normal!");
    long count = static_cast<long>(count_d);
    if (start < 0 || count < 0 ||
        static_cast<long>(start + count) > static_cast<long>(view->count)) {
      vm.raise_contract("rng-fill-normal!: range out of bounds for this view");
    }
    // loc and scale may each be a column, so a model can draw n points
    // around a fitted curve in one call rather than n.
    Operand loc, scale;
    if (!vxs_operand(vm, args[4], "rng-fill-normal!", "loc",   start, count, loc) ||
        !vxs_operand(vm, args[5], "rng-fill-normal!", "scale", start, count, scale)) {
      return Value::unspecified();
    }
    uint32_t *w = reinterpret_cast<uint32_t *>(b->data.data());
    uint8_t *base = view->bytes.as_ptr<ObjBytes>()->data.data() + view->offset;
    static const double kSqrt2 = 1.4142135623730951;
    for (long i = 0; i < count; ++i) {
      double m = static_cast<double>(vxs_rng_u32(w) >> 9);
      double a = m / 8388608.0;
      if (a < 5.9604645e-8) a = 5.9604645e-8;
      double u = 2.0 * a - 1.0;
      if (u < -1.0) u = -1.0;
      size_t j = static_cast<size_t>(start + i);
      double n = loc.at(j) + scale.at(j) * kSqrt2 * vxs_inv_erf(u);
      uint8_t *p = base + static_cast<size_t>(start + i) * view->stride;
      switch (view->elem) {
        case ElemType::F32: { float x = static_cast<float>(n); std::memcpy(p, &x, 4); break; }
        case ElemType::F64: { std::memcpy(p, &n, 8); break; }
        default: vm.raise_contract("rng-fill-normal!: needs an :f32 or :f64 view");
      }
    }
    return Value::unspecified();
  }, 6, 6));

  //--- Threefry-4x32-13, natively -----------------------------------------
  // The same generator as lib/vxs/threefry.scm and lib/rng.wgsl, in C++ because
  // it is the one piece of the sampling path that is hot. Measured before
  // this existed: 100,000 uniforms took 0.181s through the Scheme version,
  // and only a quarter of that was subr dispatch — the rest was the round
  // loop's quotient/modulo/vector-ref in bytecode. Moving the CORE down
  // removes all of it while leaving every distribution in Scheme, next to
  // lib/stat.wgsl where the correspondence is readable.
  //
  // State is an ordinary sealed bytes buffer of 13 u32 words:
  //   [0..3] counter   [4..7] key   [8..11] block   [12] words available
  // Deliberately not a new heap type: nothing here needs tracing, a bytes
  // object is already sealed against moving, and the layout is inspectable
  // from Scheme through a :u32 view when something looks wrong.

  def_global("rng-make", heap.make_subr("rng-make", [](VM &vm, uint32_t, Value *args) -> Value {
    for (int i = 0; i < 3; ++i) {
      if (!vxs_is_number(args[i])) {
        vm.raise_contract("rng-make: expected three integers (ptnum seed stream)");
      }
    }
    Value bv = vm.heap.make_bytes(13 * 4);
    auto *b = bv.as_ptr<ObjBytes>();
    uint32_t *w = reinterpret_cast<uint32_t *>(b->data.data());
    // Matches rng_init in lib/rng.wgsl exactly: ptnum separates points,
    // stream separates independent uses within one point, seed separates
    // runs. Getting this wrong is silent — the draws stay well-formed and
    // simply stop matching the device.
    // Each must be a whole number in [0, 2^32): casting a negative or
    // larger double to uint32_t is undefined, and 2.5 is not a stream.
    uint32_t ptnum  = static_cast<uint32_t>(vxs_count_or_raise(vm, args[0], "rng-make"));
    uint32_t seed   = static_cast<uint32_t>(vxs_count_or_raise(vm, args[1], "rng-make"));
    uint32_t stream = static_cast<uint32_t>(vxs_count_or_raise(vm, args[2], "rng-make"));
    w[0] = ptnum; w[1] = 0u; w[2] = stream; w[3] = 0u;   // counter
    w[4] = seed;  w[5] = 0u; w[6] = 0u;     w[7] = 0u;   // key
    w[8] = w[9] = w[10] = w[11] = 0u;                    // block
    w[12] = 0u;                                          // none available
    return bv;
  }, 3, 3));

  // (rng-split! r) -> a new generator, keyed on four words drawn from r.
  //
  // This is what jax.random.split does, and for the same reason: split IS
  // Threefry — the parent's output words become the child's key. So the
  // two ways of getting independent randomness here, coordinates and
  // splitting, are one primitive with two ergonomics rather than rival
  // designs.
  //
  // What splitting buys over threading one generator down: a child is
  // insulated from its siblings' DRAW COUNTS. Change how many values one
  // sub-computation consumes and the others do not move. It does not
  // insulate a child from its siblings' EXISTENCE — the child's key still
  // depends on how many splits came before it — which is the difference
  // between this and hashing an address, and the reason addressing is
  // strictly stronger if it is ever wanted.
  //
  // Consumes exactly one block, so the parent's counter advances by one
  // and the child gets a full four-word key that rng-make cannot express
  // (rng-make takes a single u32 and pads).
  def_global("rng-split!", heap.make_subr("rng-split!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_bytes(args[0])) vm.raise_contract("rng-split!: expected an rng");
    auto *b = args[0].as_ptr<ObjBytes>();
    if (b->data.size() != 13 * 4) vm.raise_contract("rng-split!: not an rng state buffer");
    uint32_t *w = reinterpret_cast<uint32_t *>(b->data.data());
    // Drawn BEFORE allocating: make_bytes can collect, and while args[0]
    // stays rooted on the caller's stack, keeping the draws in locals
    // means the order of these two steps cannot matter.
    uint32_t k0 = vxs_rng_u32(w);
    uint32_t k1 = vxs_rng_u32(w);
    uint32_t k2 = vxs_rng_u32(w);
    uint32_t k3 = vxs_rng_u32(w);
    Value nv = vm.heap.make_bytes(13 * 4);
    uint32_t *n = reinterpret_cast<uint32_t *>(nv.as_ptr<ObjBytes>()->data.data());
    n[0] = n[1] = n[2] = n[3] = 0u;              // counter starts at the origin
    n[4] = k0; n[5] = k1; n[6] = k2; n[7] = k3;  // key: the parent's four words
    n[8] = n[9] = n[10] = n[11] = 0u;
    n[12] = 0u;
    return nv;
  }, 1, 1));

  def_global("rng-u32!", heap.make_subr("rng-u32!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_bytes(args[0])) vm.raise_contract("rng-u32!: expected an rng");
    auto *b = args[0].as_ptr<ObjBytes>();
    if (b->data.size() != 13 * 4) vm.raise_contract("rng-u32!: not an rng state buffer");
    uint32_t *w = reinterpret_cast<uint32_t *>(b->data.data());
    return Value::from_int(vxs_rng_u32(w));  // exact, as lib/vxs/threefry.scm's are
  }, 1, 1));

  // A double in (0,1), built the way rng_unit does on the device: the top
  // 23 bits pasted under a fixed exponent, which is arithmetically
  // m / 2^23 and exact in both f32 and f64 — so this is one of the few
  // values that IS bit-identical across host and device.
  //
  // The clamp is load bearing, not defensive. The construction yields
  // exactly 0.0 for the 512 smallest words out of 2^32, and a zero here
  // becomes random_uniform(-1,1) = -1, inv_erf(-1) = inv_erfc(2), log(0),
  // and finally a NaN out of random_normal — an element poisoned with no
  // diagnostic. See the note in lib/rng.wgsl.
  def_global("rng-unit!", heap.make_subr("rng-unit!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_bytes(args[0])) vm.raise_contract("rng-unit!: expected an rng");
    auto *b = args[0].as_ptr<ObjBytes>();
    if (b->data.size() != 13 * 4) vm.raise_contract("rng-unit!: not an rng state buffer");
    uint32_t *w = reinterpret_cast<uint32_t *>(b->data.data());
    double m = static_cast<double>(vxs_rng_u32(w) >> 9);
    double u = m / 8388608.0;                 // 2^23, exact
    return Value::from_double(u < 5.9604645e-8 ? 5.9604645e-8 : u);
  }, 1, 1));

  // Fill a :f32 view with `count` uniforms starting at `start`. The whole
  // point of having the core native: no per-draw dispatch, no per-draw
  // allocation, and the block's four words all used rather than three
  // thrown away.
  def_global("rng-fill-unit!", heap.make_subr("rng-fill-unit!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_bytes(args[0])) vm.raise_contract("rng-fill-unit!: expected an rng");
    if (!Heap::is_view(args[1])) vm.raise_contract("rng-fill-unit!: expected a view");
    auto *b = args[0].as_ptr<ObjBytes>();
    if (b->data.size() != 13 * 4) vm.raise_contract("rng-fill-unit!: not an rng state buffer");
    ObjView *view = args[1].as_ptr<ObjView>();
    if (!vxs_is_number(args[2]) || !vxs_is_number(args[3])) {
      vm.raise_contract("rng-fill-unit!: expected (rng view start count)");
    }
    double start_d = vxs_count_or_raise(vm, args[2], "rng-fill-unit!");
    long start = static_cast<long>(start_d);
    double count_d = vxs_count_or_raise(vm, args[3], "rng-fill-unit!");
    long count = static_cast<long>(count_d);
    if (start < 0 || count < 0 ||
        static_cast<long>(start + count) > static_cast<long>(view->count)) {
      vm.raise_contract("rng-fill-unit!: range out of bounds for this view");
    }
    uint32_t *w = reinterpret_cast<uint32_t *>(b->data.data());
    uint8_t *base = view->bytes.as_ptr<ObjBytes>()->data.data() + view->offset;
    for (long i = 0; i < count; ++i) {
      double m = static_cast<double>(vxs_rng_u32(w) >> 9);
      double u = m / 8388608.0;
      if (u < 5.9604645e-8) u = 5.9604645e-8;
      uint8_t *p = base + static_cast<size_t>(start + i) * view->stride;
      switch (view->elem) {
        case ElemType::F32: { float x = static_cast<float>(u); std::memcpy(p, &x, 4); break; }
        case ElemType::F64: { std::memcpy(p, &u, 8); break; }
        default:
          vm.raise_contract("rng-fill-unit!: needs an :f32 or :f64 view");
      }
    }
    return Value::unspecified();
  }, 4, 4));

  // (rng-categorical! rng view start count) -> an index in [start, start+count)
  //
  // Draws one index with probability proportional to the weight stored
  // there. The weights are LINEAR and need not be normalised — the total
  // is computed here — which is what lets a caller pass the same buffer it
  // is about to use for anything else, and skips a normalising pass that
  // exists only to satisfy the sampler.
  //
  // Native because the Scheme version of this is a walk over the running
  // sum, and the loop is the whole operation: written out it is a dozen
  // lines of accumulator threading at every call site that resamples, and
  // every one of those is a place to get the boundary wrong.
  //
  // COST, and the shape of it matters more than the constant: this is one
  // scan per call, so drawing n indices is O(n*count). That is free when n
  // is small against count — 40 picks from 5000 weights is 0.2ms — and it
  // is quadratic when they are equal, which is exactly the SMC resampling
  // step: 5000 from 5000 measured 26ms, 20000 from 20000 measured 389ms.
  // So this is the right primitive for choosing a FEW particles and the
  // wrong one for resampling a whole population. That case wants a fill
  // variant walking sorted uniforms in one O(count + n) pass, which is
  // also where stratified and systematic resampling would live; not built
  // here because nothing calls it yet, and a guess at its signature would
  // be worse than its absence.
  //
  // The scan is inclusive-from-below and the result is clamped to the last
  // index with weight: with floating-point addition the running sum can
  // finish a hair under `total`, so a u drawn just below 1 can walk off
  // the end. Returning the last positive index there is correct — that is
  // the bucket the mass belongs to — where falling off would be an
  // out-of-range index handed back as if it were a sample.
  def_global("rng-categorical!", heap.make_subr("rng-categorical!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_bytes(args[0])) vm.raise_contract("rng-categorical!: expected an rng");
    if (!Heap::is_view(args[1])) vm.raise_contract("rng-categorical!: expected a view");
    auto *b = args[0].as_ptr<ObjBytes>();
    if (b->data.size() != 13 * 4) vm.raise_contract("rng-categorical!: not an rng state buffer");
    ObjView *view = args[1].as_ptr<ObjView>();
    if (!vxs_is_number(args[2]) || !vxs_is_number(args[3])) {
      vm.raise_contract("rng-categorical!: expected (rng view start count)");
    }
    double start_d = vxs_count_or_raise(vm, args[2], "rng-categorical!");
    long start = static_cast<long>(start_d);
    double count_d = vxs_count_or_raise(vm, args[3], "rng-categorical!");
    long count = static_cast<long>(count_d);
    if (start < 0 || count <= 0 ||
        static_cast<long>(start + count) > static_cast<long>(view->count)) {
      vm.raise_contract("rng-categorical!: range out of bounds for this view");
    }

    double total = 0.0;
    long last = -1;
    for (long i = 0; i < count; ++i) {
      double w = vxs_view_load(view, static_cast<size_t>(start + i));
      // A negative weight is a caller error, not a small probability: it
      // makes the total disagree with the scan and silently biases every
      // draw that follows. Said here rather than discovered as a skewed
      // histogram.
      if (!(w >= 0.0)) {
        vm.raise_contract("rng-categorical!: weights must be non-negative and not NaN");
      }
      total += w;
      if (w > 0.0) last = i;
    }
    if (last < 0) vm.raise_contract("rng-categorical!: every weight is zero");

    uint32_t *w32 = reinterpret_cast<uint32_t *>(b->data.data());
    double m = static_cast<double>(vxs_rng_u32(w32) >> 9);
    double u = (m / 8388608.0) * total;

    double acc = 0.0;
    for (long i = 0; i < count; ++i) {
      acc += vxs_view_load(view, static_cast<size_t>(start + i));
      // An INTEGER, not a double: this is an index and its whole purpose is
      // to be handed straight to view-ref, which refuses a float. Returning
      // 2848.0 where 2848 was meant is a contract error one call later,
      // pointing at the innocent reader rather than at this line.
      if (u < acc) return Value::from_int(static_cast<int64_t>(start + i));
    }
    return Value::from_int(static_cast<int64_t>(start + last));
  }, 4, 4));

  // (eval-budget-ms)     -> the wall-clock budget for one evaluation, in ms
  // (eval-budget-ms! n)  -> set it, and restart the running clock; returns
  //                         the PREVIOUS value
  //
  // The browser gives a top-level evaluation a fixed slice so a runaway
  // program cannot freeze the tab. That is right for a typo and wrong for
  // a deliberately expensive computation, and the program is the only
  // thing that knows which it is — so it can say:
  //
  //   (let ((was (eval-budget-ms)))
  //     (dynamic-wind (lambda () (eval-budget-ms! 8000))
  //                   (lambda () ...the expensive part...)
  //                   (lambda () (eval-budget-ms! was))))
  //
  // The setter restarts the clock from NOW rather than restoring an
  // absolute instant, and that is the only sane reading: by the time the
  // after-thunk runs the original deadline has usually passed, so handing
  // it back would time the program out during its own cleanup. What is
  // restored is the POLICY — the next evaluation gets its normal slice.
  //
  // Inert on a native run, which has no deadline to begin with; the
  // override replaces a deadline and never creates one, so a portable
  // program cannot acquire a timeout by asking for a longer one.
  // (rng-fill-categorical! rng out start count weights)
  //
  // Fill out[start, start+count) with `count` indices into `weights`,
  // chosen with probability proportional to weight. The whole weights view
  // is the population; slice it with (bytes-view b :f64 offset) to select
  // over part of one. Weights are linear and need not be normalised.
  //
  // ONE PASS, and that is the entire reason this exists next to
  // rng-categorical!. Picking n indices one at a time rescans the weights
  // n times, which is quadratic when n approaches the population size —
  // the case that matters, since resampling a particle set draws exactly
  // as many as it has. Measured at 20000 from 20000: 389ms one at a time,
  // 0.25ms here.
  //
  // STRATIFIED, NOT INDEPENDENT, which is the honest name for what makes
  // the single pass possible. The n pointers are spaced evenly at
  // (delta + m*total/n) mod total for one shared uniform delta, so they
  // arrive in order (bar one wrap) and a single walk of the running sum
  // serves all of them. That is circular systematic resampling: the picks
  // are negatively correlated, which is why it is the standard choice here
  // — strictly lower variance than drawing independently, and a population
  // resampled this way cannot come back wildly over- or
  // under-representing a particle by luck. When genuine independence is
  // wanted, call rng-categorical! in a loop and pay for it.
  //
  // THE ROTATION IS NOT COSMETIC. Anchoring the first pointer at zero —
  // pointers at (m + u)/n, which is the textbook form — is a whole pass
  // cheaper to write and quietly wrong for any caller that reads one
  // entry: slot m is then trapped in the m'th 1/n of the weight, so out[0]
  // can only ever name a particle from the first stratum. Measured over
  // ten equal buckets with n = 4, out[0] landed on index 0, 1 or 2 in
  // 4000 trials out of 4000 and never once on any of the other seven.
  // Aggregate counts are unbiased either way, which is all a resampling
  // step needs and is exactly why the fault can sit unnoticed; it is a
  // caller taking a subset — or one that sorted the population by weight
  // first — who gets a stratum where they asked for a sample.
  //
  // Consumes exactly one block of randomness however large n is, so a
  // caller's stream advances by one whether it drew forty indices or forty
  // thousand.
  def_global("rng-fill-categorical!", heap.make_subr("rng-fill-categorical!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_bytes(args[0])) vm.raise_contract("rng-fill-categorical!: expected an rng");
    if (!Heap::is_view(args[1])) vm.raise_contract("rng-fill-categorical!: expected an output view");
    if (!Heap::is_view(args[4])) vm.raise_contract("rng-fill-categorical!: expected a weights view");
    auto *b = args[0].as_ptr<ObjBytes>();
    if (b->data.size() != 13 * 4) vm.raise_contract("rng-fill-categorical!: not an rng state buffer");
    ObjView *out = args[1].as_ptr<ObjView>();
    ObjView *wv  = args[4].as_ptr<ObjView>();
    if (!vxs_is_number(args[2]) || !vxs_is_number(args[3])) {
      vm.raise_contract("rng-fill-categorical!: expected (rng out start count weights)");
    }
    double start_d = vxs_count_or_raise(vm, args[2], "rng-fill-categorical!");
    long start = static_cast<long>(start_d);
    double n_d = vxs_count_or_raise(vm, args[3], "rng-fill-categorical!");
    long n = static_cast<long>(n_d);
    if (start < 0 || n <= 0 || start + n > static_cast<long>(out->count)) {
      vm.raise_contract("rng-fill-categorical!: range out of bounds for the output view");
    }
    // An integer view, because these are indices and the only thing anyone
    // does with them is hand them to view-ref, which refuses a float. A
    // :f64 buffer here would work and then fail one call later.
    if (out->elem != ElemType::I32 && out->elem != ElemType::U32) {
      vm.raise_contract("rng-fill-categorical!: the output needs an :i32 or :u32 view");
    }
    long count = static_cast<long>(wv->count);
    if (count <= 0) vm.raise_contract("rng-fill-categorical!: the weights view is empty");

    double total = 0.0;
    long last = -1;
    for (long i = 0; i < count; ++i) {
      double w = vxs_view_load(wv, static_cast<size_t>(i));
      if (!(w >= 0.0)) {
        vm.raise_contract("rng-fill-categorical!: weights must be non-negative and not NaN");
      }
      total += w;
      if (w > 0.0) last = i;
    }
    if (last < 0) vm.raise_contract("rng-fill-categorical!: every weight is zero");

    uint32_t *w32 = reinterpret_cast<uint32_t *>(b->data.data());
    double u = static_cast<double>(vxs_rng_u32(w32) >> 9) / 8388608.0;

    // The offset is over the WHOLE total, not over one step, and that is
    // the difference between a correct primitive and a subtly wrong one.
    // See the note above: anchoring the pointers at zero locks output slot
    // m inside the m'th 1/n of the weight, so out[0] can only ever name a
    // particle from the first stratum. Rotating by a full-range delta
    // makes every slot's marginal proportional to weight again while the
    // spacing — and so the variance reduction — is untouched.
    double step = total / static_cast<double>(n);
    double delta = u * total;

    long j = 0;
    double acc = vxs_view_load(wv, 0);
    bool wrapped = false;
    uint8_t *obase = out->bytes.as_ptr<ObjBytes>()->data.data() + out->offset;
    for (long m = 0; m < n; ++m) {
      // Computed from m rather than accumulated, so n additions of step
      // cannot drift the last pointer off the end.
      double target = delta + static_cast<double>(m) * step;
      if (target >= total) {
        // At most one wrap: delta < total and (n-1)*step < total, so
        // target < 2*total throughout. Past the wrap the pointers climb
        // again from the low end, so the cursor restarts once and the scan
        // stays one pass over the weights plus one.
        target -= total;
        if (!wrapped) {
          wrapped = true;
          j = 0;
          acc = vxs_view_load(wv, 0);
        }
      }
      // Bounded by `last`, never by count-1: a trailing run of zero
      // weights is reachable by floating-point drift in the running sum,
      // and stopping there would report an impossible particle as chosen.
      while (target > acc && j < last) {
        ++j;
        acc += vxs_view_load(wv, static_cast<size_t>(j));
      }
      uint8_t *p = obase + static_cast<size_t>(start + m) * out->stride;
      if (out->elem == ElemType::I32) {
        int32_t x = static_cast<int32_t>(j);
        std::memcpy(p, &x, 4);
      } else {
        uint32_t x = static_cast<uint32_t>(j);
        std::memcpy(p, &x, 4);
      }
    }
    return Value::unspecified();
  }, 5, 5));

  def_global("eval-budget-ms", heap.make_subr("eval-budget-ms", [](VM &vm, uint32_t, Value *) -> Value {
    return Value::from_double(vm.eval_budget_ms);
  }, 0, 0));

  def_global("eval-budget-ms!", heap.make_subr("eval-budget-ms!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0])) vm.raise_contract("eval-budget-ms!: expected a number of milliseconds");
    double ms = vxs_real_or_raise(vm, args[0], "eval-budget-ms!");
    if (!(ms > 0.0)) vm.raise_contract("eval-budget-ms!: the budget must be positive");
    double was = vm.eval_budget_ms;
    vm.eval_budget_ms = ms;
    vm.deadline_override = std::chrono::steady_clock::now() +
                           std::chrono::milliseconds(static_cast<long long>(ms));
    return Value::from_double(was);
  }, 1, 1));

  def_global("open-byte-sink", heap.make_subr("open-byte-sink", [](VM &vm, uint32_t, Value *) -> Value {
    return vm.heap.make_byte_sink();
  }, 0, 0));

  def_global("bytes?", heap.make_subr("bytes?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(Heap::is_bytes(args[0]));
  }, 1, 1));

  def_global("bytes-length", heap.make_subr("bytes-length", [](VM &vm, uint32_t, Value *args) -> Value {
    ObjBytes *b = vm.require_bytes(args[0], "bytes-length");
    if (!b) return Value::unspecified();
    return Value::from_int(static_cast<int64_t>(b->data.size()));
  }, 1, 1));

  def_global("bytes-residency", heap.make_subr("bytes-residency", [](VM &vm, uint32_t, Value *args) -> Value {
    ObjBytes *b = vm.require_bytes(args[0], "bytes-residency");
    if (!b) return Value::unspecified();
    return Value::from_keyword_id(vm.intern(
        b->residency == ObjBytes::Residency::Building ? "building" : "sealed"));
  }, 1, 1));

  // Appending is legal ONLY while building. Once sealed, a buffer's address
  // is something a view — and eventually a GPU bind group — depends on, and
  // growing would reallocate underneath them. Making that an error turns a
  // silent-corruption bug into a message.
  def_global("bytes-append!", heap.make_subr("bytes-append!", [](VM &vm, uint32_t argc, Value *args) -> Value {
    ObjBytes *b = vm.require_bytes(args[0], "bytes-append!");
    if (!b) return Value::unspecified();
    if (b->residency != ObjBytes::Residency::Building) {
      vm.raise_contract("bytes-append!: buffer is sealed — appending would "
                        "reallocate it out from under every view bound to it");
    }
    for (uint32_t i = 1; i < argc; ++i) {
      if (Heap::is_string(args[i])) {
        std::string_view sv = args[i].as_ptr<ObjString>()->view();
        b->data.insert(b->data.end(), sv.begin(), sv.end());
      } else if (args[i].is_int()) {
        b->data.push_back(static_cast<uint8_t>(args[i].as_int() & 0xFF));
      } else if (Heap::is_bytes(args[i])) {
        const auto &src = args[i].as_ptr<ObjBytes>()->data;
        b->data.insert(b->data.end(), src.begin(), src.end());
      } else {
        // Used to be skipped without a word, so 3.0 or 'x appended nothing.
        vm.raise_contract("bytes-append!: expected a string, an exact integer or bytes, got " +
                          vm.format_value(args[i]));
      }
    }
    return Value::from_int(static_cast<int64_t>(b->data.size()));
  }, 1, UINT32_MAX));

  def_global("bytes-seal!", heap.make_subr("bytes-seal!", [](VM &vm, uint32_t, Value *args) -> Value {
    ObjBytes *b = vm.require_bytes(args[0], "bytes-seal!");
    if (!b) return Value::unspecified();
    b->residency = ObjBytes::Residency::Sealed;
    return args[0];
  }, 1, 1));

  def_global("bytes->string", heap.make_subr("bytes->string", [](VM &vm, uint32_t, Value *args) -> Value {
    ObjBytes *b = vm.require_bytes(args[0], "bytes->string");
    if (!b) return Value::unspecified();
    return vm.heap.make_string(
        std::string(reinterpret_cast<const char *>(b->data.data()), b->data.size()));
  }, 1, 1));

  // (bytes-view buffer type [offset stride]) — how to read these bytes.
  // Two views of different types may overlay the same buffer, which is what
  // makes an array-of-structs layout expressible without copying:
  //   (bytes-view b 'f32 0  32)   ; @P.x, every 32 bytes
  //   (bytes-view b 'f32 12 32)   ; @w,   same buffer, different offset
  def_global("bytes-view", heap.make_subr("bytes-view", [](VM &vm, uint32_t argc, Value *args) -> Value {
    ObjBytes *b = vm.require_bytes(args[0], "bytes-view");
    if (!b) return Value::unspecified();
    // Element types are KEYWORDS (:f32, :u32, ...) rather than quoted
    // symbols: they are tags from a closed set, never names you would
    // bind, so the quote in 'f32 would exist only to defend against a
    // variable capture that cannot happen. Self-evaluating reads better
    // in a DSL you type constantly, and matches how keywords already work
    // here as map keys and accessors.
    if (!args[1].is_keyword()) {
      vm.raise_contract("bytes-view: expected an element type keyword "
                        "(:u8, :i32, :u32, :f32, :f64), got " + vm.format_value(args[1]));
    }
    std::string t = vm.get_symbol_name(args[1].as_keyword_id());
    ElemType elem;
    if (t == "u8") elem = ElemType::U8;
    else if (t == "i32") elem = ElemType::I32;
    else if (t == "u32") elem = ElemType::U32;
    else if (t == "f32") elem = ElemType::F32;
    else if (t == "f64") elem = ElemType::F64;
    else {
      vm.raise_contract("bytes-view: unknown element type :" + t +
                        " (expected :u8, :i32, :u32, :f32 or :f64)");
    }
    uint32_t esz = elem_size(elem);
    // An offset or stride that was not a fixnum used to be replaced by the
    // default without a word, so a view meant to start at byte 4.0 started
    // at 0.
    uint32_t offset = 0, stride = esz;
    double d;
    if (argc > 2) {
      d = vxs_count_or_raise(vm, args[2], "bytes-view");
      offset = static_cast<uint32_t>(d);
    }
    if (argc > 3) {
      d = vxs_count_or_raise(vm, args[3], "bytes-view");
      stride = static_cast<uint32_t>(d);
    }
    if (stride < esz) stride = esz;
    size_t total = b->data.size();
    // How many whole elements fit, given where we start and how far apart
    // they are. Computed once here so ref/set! need only compare an index.
    uint32_t count = 0;
    if (total > offset) {
      size_t span = total - offset;
      if (span >= esz) count = static_cast<uint32_t>((span - esz) / stride + 1);
    }
    return vm.heap.make_view(args[0], offset, stride, count, elem);
  }, 2, 4));

  def_global("view?", heap.make_subr("view?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(Heap::is_view(args[0]));
  }, 1, 1));

  def_global("view-length", heap.make_subr("view-length", [](VM &vm, uint32_t, Value *args) -> Value {
    ObjView *v = vm.require_view(args[0], "view-length");
    if (!v) return Value::unspecified();
    return Value::from_int(static_cast<int64_t>(v->count));
  }, 1, 1));

  def_global("view-type", heap.make_subr("view-type", [](VM &vm, uint32_t, Value *args) -> Value {
    ObjView *v = vm.require_view(args[0], "view-type");
    if (!v) return Value::unspecified();
    const char *n = "u8";
    switch (v->elem) {
      case ElemType::U8:  n = "u8";  break;
      case ElemType::I32: n = "i32"; break;
      case ElemType::U32: n = "u32"; break;
      case ElemType::F32: n = "f32"; break;
      case ElemType::F64: n = "f64"; break;
    }
    return Value::from_keyword_id(vm.intern(n));
  }, 1, 1));

  def_global("view-bytes", heap.make_subr("view-bytes", [](VM &vm, uint32_t, Value *args) -> Value {
    ObjView *v = vm.require_view(args[0], "view-bytes");
    if (!v) return Value::unspecified();
    return v->bytes;
  }, 1, 1));

  def_global("view-ref", heap.make_subr("view-ref", [](VM &vm, uint32_t, Value *args) -> Value {
    ObjView *v = vm.require_view(args[0], "view-ref");
    if (!v) return Value::unspecified();
    if (!args[1].is_int() || args[1].as_int() < 0 ||
        static_cast<uint32_t>(args[1].as_int()) >= v->count) {
      vm.raise_contract(std::string("view-ref: index out of range (view holds ") +
                        std::to_string(v->count) + " elements), got " +
                        vm.format_value(args[1]));
    }
    const uint8_t *p = v->bytes.as_ptr<ObjBytes>()->data.data() +
                       v->offset + static_cast<size_t>(args[1].as_int()) * v->stride;
    switch (v->elem) {
      case ElemType::U8:  return Value::from_int(*p);
      case ElemType::I32: { int32_t x;  std::memcpy(&x, p, 4); return Value::from_int(x); }
      case ElemType::U32: { uint32_t x; std::memcpy(&x, p, 4); return Value::from_int(x); }
      case ElemType::F32: { float x;    std::memcpy(&x, p, 4); return Value::from_double(x); }
      case ElemType::F64: { double x;   std::memcpy(&x, p, 8); return Value::from_double(x); }
    }
    return Value::unspecified();
  }, 2, 2));

  def_global("view-set!", heap.make_subr("view-set!", [](VM &vm, uint32_t, Value *args) -> Value {
    ObjView *v = vm.require_view(args[0], "view-set!");
    if (!v) return Value::unspecified();
    if (!args[1].is_int() || args[1].as_int() < 0 ||
        static_cast<uint32_t>(args[1].as_int()) >= v->count) {
      vm.raise_contract(std::string("view-set!: index out of range (view holds ") +
                        std::to_string(v->count) + " elements), got " +
                        vm.format_value(args[1]));
    }
    // The payload uses raise_contract like this subr's other contracts —
    // one mechanism per subr; the family converges downward together (§6).
    //
    // Storing narrows to the element type: any number rounds to the
    // nearest f32 or f64, and an integer element takes an integer in its
    // range, which it used to truncate and wrap (a cast of an out-of-range
    // double is undefined behaviour besides). A machine number stores as
    // its value, so 1.5f into an :f32 view is exact.
    const Value x = args[2];
    if (!vxs_is_number(x) && !x.is_machine()) {
      vm.raise_contract("view-set!: contract violation, expected a number, got " +
                        vm.format_value(x));
    }
    uint8_t *p = v->bytes.as_ptr<ObjBytes>()->data.data() +
                 v->offset + static_cast<size_t>(args[1].as_int()) * v->stride;
    auto integer = [&](bool is_signed, int64_t lo, int64_t hi, const char *type) {
      int64_t n;
      if (!machine_int_of(x, is_signed, false, n) || n < lo || n > hi)
        vm.raise_contract(std::string("view-set!: contract violation, a ") + type +
                          " view holds integers in [" + std::to_string(lo) + ", " + std::to_string(hi) +
                          "], got " + vm.format_value(x));
      return n;
    };
    switch (v->elem) {
      case ElemType::U8:  *p = static_cast<uint8_t>(integer(false, 0, 255, ":u8")); break;
      case ElemType::I32: { int32_t n  = static_cast<int32_t>(integer(true, INT32_MIN, INT32_MAX, ":i32")); std::memcpy(p, &n, 4); break; }
      case ElemType::U32: { uint32_t n = static_cast<uint32_t>(integer(false, 0, UINT32_MAX, ":u32")); std::memcpy(p, &n, 4); break; }
      case ElemType::F32: { float f    = f32_of(x); std::memcpy(p, &f, 4); break; }
      case ElemType::F64: {
        double d = x.is_f32() ? x.as_f32() : x.is_u32() ? x.as_u32() : x.is_i32() ? x.as_i32() : vxs_as_num(x);
        std::memcpy(p, &d, 8);
        break;
      }
    }
    return Value::unspecified();
  }, 3, 3));

  // --- Handles to host-side objects ---------------------------------
  // A handle names something the VM cannot hold: a GPUDevice, a buffer, a
  // pipeline. Ownership is explicit because nothing else can be — the
  // collector will never call destroy(), and a finalizer would run at an
  // unpredictable time, which for a GPU resource is the same as not
  // running. See handle-release! for what that costs and buys.
  def_global("handle?", heap.make_subr("handle?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(Heap::is_handle(args[0]));
  }, 1, 1));

  def_global("handle-kind", heap.make_subr("handle-kind", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_handle(args[0])) return Value::boolean_false();
    return Value::from_keyword_id(args[0].as_ptr<ObjHandle>()->kind);
  }, 1, 1));

  def_global("handle-released?", heap.make_subr("handle-released?", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_handle(args[0])) return Value::boolean_false();
    return Value::from_bool(args[0].as_ptr<ObjHandle>()->released);
  }, 1, 1));

  // Releasing marks the OBJECT, not the reference, which is exactly why a
  // handle is a heap object: every alias sees the release, so
  //   (let ((b buf)) (handle-release! buf) (use b))
  // fails loudly instead of using a destroyed GPU resource. Idempotent —
  // releasing twice is fine, since cleanup paths overlap in practice.
  def_global("handle-release!", heap.make_subr("handle-release!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_handle(args[0])) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message =
            "[VM Error] handle-release!: contract violation, expected a handle, got " +
            vm.format_value(args[0]);
      }
      return Value::unspecified();
    }
    ObjHandle *h = args[0].as_ptr<ObjHandle>();
    if (h->released) return Value::boolean_false();   // already gone
    h->released = true;
    vm.release_host_handle(h->id);
    return Value::boolean_true();
  }, 1, 1));

  // --- String ports (R7RS / SRFI-6) ---------------------------------
  // The idiomatic Scheme answer to "build a string incrementally", and
  // the right backing for generating source text: one growable buffer,
  // linear appends, and every existing writer works on it because it is
  // just a port.
  def_global("open-output-string", heap.make_subr("open-output-string", [](VM &vm, uint32_t, Value *) -> Value {
    return vm.heap.make_output_string_port();
  }, 0, 0));

  def_global("get-output-string", heap.make_subr("get-output-string", [](VM &vm, uint32_t, Value *args) -> Value {
    ObjPort *p = Heap::is_port(args[0]) ? args[0].as_ptr<ObjPort>() : nullptr;
    if (!p || !p->oss) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message =
            "[VM Error] get-output-string: contract violation, expected a string "
            "output port, got " + vm.format_value(args[0]);
      }
      return Value::unspecified();
    }
    return vm.heap.make_string(p->oss->str());
  }, 1, 1));

  def_global("open-input-string", heap.make_subr("open-input-string", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0])) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message =
            "[VM Error] open-input-string: contract violation, expected string, got " +
            vm.format_value(args[0]);
      }
      return Value::unspecified();
    }
    return vm.heap.make_input_string_port(std::string(args[0].as_ptr<ObjString>()->view()));
  }, 1, 1));

  // with-output-to-file, with-output-to-string, call-with-input-file,
  // call-with-output-file and call-with-output-string are defined in
  // lib/prelude.scm, which runs at the END of this function. They were
  // Scheme snippets embedded here; the prelude is the same idea with one
  // home, and running last means they can rely on every primitive rather
  // than only the ones defined above their old position.

  def_global("read-char", heap.make_subr("read-char", [](VM &vm, uint32_t argc, Value *args) -> Value {
    std::istream *is = resolve_in(vm, argc, args, 0);
    int c = is->get();
    if (c == EOF) return Value::eof_obj();
    return Value::from_char(static_cast<char>(c));
  }, 0, 1));

  // R7RS: the next line, without its line ending ("\n" or "\r\n"), or
  // the eof object if the port has nothing left.
  def_global("read-line", heap.make_subr("read-line", [](VM &vm, uint32_t argc, Value *args) -> Value {
    std::istream *is = resolve_in(vm, argc, args, 0);
    if (is->peek() == std::char_traits<char>::eof()) return Value::eof_obj();
    std::string line;
    std::getline(*is, line);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return vm.heap.make_string(line);
  }, 0, 1));

  def_global("peek-char", heap.make_subr("peek-char", [](VM &vm, uint32_t argc, Value *args) -> Value {
    std::istream *is = resolve_in(vm, argc, args, 0);
    int c = is->peek();
    if (c == EOF) return Value::eof_obj();
    return Value::from_char(static_cast<char>(c));
  }, 0, 1));

  def_global("eof-object?", heap.make_subr("eof-object?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_eof());
  }, 1, 1));

  // R7RS: true for any port, in either direction. The two directional
  // predicates below existed without it, so asking "is this a port at all"
  // meant writing (or (input-port? x) (output-port? x)).
  def_global("port?", heap.make_subr("port?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(Heap::is_port(args[0]));
  }, 1, 1));

  def_global("input-port?", heap.make_subr("input-port?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(Heap::is_port(args[0]) && args[0].as_ptr<ObjPort>()->is_input);
  }, 1, 1));

  def_global("output-port?", heap.make_subr("output-port?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(Heap::is_port(args[0]) && !args[0].as_ptr<ObjPort>()->is_input);
  }, 1, 1));

  def_global("current-input-port", heap.make_subr("current-input-port", [](VM &vm, uint32_t, Value *) -> Value {
    return vm.effective_in_port();
  }, 0, 0));

  def_global("current-output-port", heap.make_subr("current-output-port", [](VM &vm, uint32_t, Value *) -> Value {
    return vm.effective_out_port();
  }, 0, 0));

  def_global("close-input-port", heap.make_subr("close-input-port", [](VM &, uint32_t, Value *args) -> Value {
    if (Heap::is_port(args[0]) && args[0].as_ptr<ObjPort>()->is_input) {
      args[0].as_ptr<ObjPort>()->close_port();
    }
    return Value::unspecified();
  }, 1, 1));
  def_global("close-input-file", heap.make_subr("close-input-file", [](VM &, uint32_t, Value *args) -> Value {
    if (Heap::is_port(args[0]) && args[0].as_ptr<ObjPort>()->is_input) {
      args[0].as_ptr<ObjPort>()->close_port();
    }
    return Value::unspecified();
  }, 1, 1));
  def_global("close-output-port", heap.make_subr("close-output-port", [](VM &, uint32_t, Value *args) -> Value {
    if (Heap::is_port(args[0]) && !args[0].as_ptr<ObjPort>()->is_input) {
      args[0].as_ptr<ObjPort>()->close_port();
    }
    return Value::unspecified();
  }, 1, 1));

  // (embedded-source "name") -> string or #f
  //
  // The text of a file compiled into the binary by embed_libs.sh, looked up
  // by basename. Exists for the .wgsl libraries: `load` evaluates Scheme
  // and a shader is not Scheme, but it still wants to be a versioned file
  // on disk rather than an escaped string literal inside one. Honours the
  // same runtime overrides `load` does, so watch mode hot-reloads a shader
  // library exactly as it does a Scheme one.
  def_global("embedded-source", heap.make_subr("embedded-source", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0])) {
      vm.raise_contract("embedded-source: expected a name string, got " +
                        vm.format_value(args[0]));
    }
    std::string path(args[0].as_ptr<ObjString>()->view());
    size_t slash = path.find_last_of('/');
    std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    auto ov = vm.lib_overrides.find(base);
    if (ov != vm.lib_overrides.end()) return vm.heap.make_string(ov->second);
    const char *src = embedded_lib_source(base);
    if (!src) return Value::boolean_false();
    return vm.heap.make_string(src);
  }, 1, 1));

  // Push buffered output through without closing. Matters for ports whose
  // backing stream batches — the browser's sink ports buffer a line at a
  // time — where a `display` with no trailing newline would otherwise sit
  // unseen. A no-op on ports that don't buffer, so it is always safe.
  def_global("flush-output-port", heap.make_subr("flush-output-port", [](VM &vm, uint32_t argc, Value *args) -> Value {
    std::ostream *os = resolve_out(vm, argc, args, 0);
    if (os) os->flush();
    return Value::unspecified();
  }, 0, 1));

  // Property list table: (put sym prop val)
  def_global("put", heap.make_subr("put", [](VM &vm, uint32_t, Value *args) -> Value {
    std::string s1 = vm.format_value(args[0]);
    std::string s2 = vm.format_value(args[1]);
    vm.property_table[{s1, s2}] = args[2];
    return Value::boolean_true();
  }, 3, 3));

  // Bitwise arithmetic
  auto subr_logand = [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (any_machine(argc, args)) return machine_bitwise(vm, argc, args, '&', "bitwise-and");
    bool small = true;
    for (uint32_t i = 0; i < argc; ++i) {
      IntOperand x;
      if (!integer_operand(vm, args[i], "bitwise-and", x)) return Value::unspecified();
      if (x.big || std::fabs(x.d) > 9007199254740992.0) small = false;
    }
    if (small) {  // every operand within 2^53: int64 holds it exactly
      int64_t res = -1;
      for (uint32_t i = 0; i < argc; ++i) res &= args[i].as_int();
      return vxs_integer(vm, res);
    }
    MpTemp acc;
    mp_set_i64(&acc.z, -1);
    for (uint32_t i = 0; i < argc; ++i) {
      MpTemp t;
      mp_ok(mp_and(&acc.z, operand_mp(args[i], t), &acc.z));
    }
    return vxs_from_mp(vm, &acc.z);
  };
  def_global("logand", heap.make_subr("logand", subr_logand, 0, UINT32_MAX));
  def_global("bitwise-and", heap.make_subr("bitwise-and", subr_logand, 0, UINT32_MAX));

  auto subr_logior = [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (any_machine(argc, args)) return machine_bitwise(vm, argc, args, '|', "bitwise-ior");
    bool small = true;
    for (uint32_t i = 0; i < argc; ++i) {
      IntOperand x;
      if (!integer_operand(vm, args[i], "bitwise-ior", x)) return Value::unspecified();
      if (x.big || std::fabs(x.d) > 9007199254740992.0) small = false;
    }
    if (small) {  // every operand within 2^53: int64 holds it exactly
      int64_t res = 0;
      for (uint32_t i = 0; i < argc; ++i) res |= args[i].as_int();
      return vxs_integer(vm, res);
    }
    MpTemp acc;
    mp_set_i64(&acc.z, 0);
    for (uint32_t i = 0; i < argc; ++i) {
      MpTemp t;
      mp_ok(mp_or(&acc.z, operand_mp(args[i], t), &acc.z));
    }
    return vxs_from_mp(vm, &acc.z);
  };
  def_global("logior", heap.make_subr("logior", subr_logior, 0, UINT32_MAX));
  def_global("bitwise-ior", heap.make_subr("bitwise-ior", subr_logior, 0, UINT32_MAX));

  auto subr_logxor = [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (any_machine(argc, args)) return machine_bitwise(vm, argc, args, '^', "bitwise-xor");
    bool small = true;
    for (uint32_t i = 0; i < argc; ++i) {
      IntOperand x;
      if (!integer_operand(vm, args[i], "bitwise-xor", x)) return Value::unspecified();
      if (x.big || std::fabs(x.d) > 9007199254740992.0) small = false;
    }
    if (small) {  // every operand within 2^53: int64 holds it exactly
      int64_t res = 0;
      for (uint32_t i = 0; i < argc; ++i) res ^= args[i].as_int();
      return vxs_integer(vm, res);
    }
    MpTemp acc;
    mp_set_i64(&acc.z, 0);
    for (uint32_t i = 0; i < argc; ++i) {
      MpTemp t;
      mp_ok(mp_xor(&acc.z, operand_mp(args[i], t), &acc.z));
    }
    return vxs_from_mp(vm, &acc.z);
  };
  def_global("logxor", heap.make_subr("logxor", subr_logxor, 0, UINT32_MAX));
  def_global("bitwise-xor", heap.make_subr("bitwise-xor", subr_logxor, 0, UINT32_MAX));

  auto subr_lognot = [](VM &vm, uint32_t, Value *args) -> Value {
    if (args[0].is_machine()) return machine_bitwise(vm, 1, args, '~', "bitwise-not");
    IntOperand x;
    if (!integer_operand(vm, args[0], "bitwise-not", x)) return Value::unspecified();
    if (!x.big && std::fabs(x.d) <= 9007199254740992.0) return vxs_integer(vm, ~args[0].as_int());
    MpTemp t, r;
    mp_ok(mp_complement(operand_mp(args[0], t), &r.z));  // -x - 1
    return vxs_from_mp(vm, &r.z);
  };
  def_global("lognot", heap.make_subr("lognot", subr_lognot, 1, 1));
  def_global("bitwise-not", heap.make_subr("bitwise-not", subr_lognot, 1, 1));
  // The family reads and/xor/not/ior; `or` is the name everyone reaches
  // for first. Alias, not a new operation.
  def_global("bitwise-or", heap.make_subr("bitwise-or", subr_logior, 0, UINT32_MAX));

  // --- unsigned 32-bit arithmetic ------------------------------------
  // The bitwise-* family above is two's complement on integers of any
  // width (SRFI 151), so it does not wrap at 32 bits. Until fixnums were
  // 48-bit it did: (bitwise-xor 2147483648 1) came back as -2147483647 and
  // (arithmetic-shift 1 31) wrapped negative. That is defensible for
  // two's-complement integers and useless for anything that must match a
  // published bit-exact specification: a counter-based RNG, a hash, a
  // checksum.
  //
  // These take any number (negative fixnums are read as two's
  // complement, flonums are wrapped into range) and return an exact
  // unsigned result, so composing them round-trips. They are the host's
  // spelling of WGSL's wrapping u32 operations on exact integers, which is
  // what a :u32 view reads as; they take u32 and i32 values too. u32 is
  // also a type of its own (7u, (u32 x)), whose + - * wrap.

  def_global("u32+", heap.make_subr("u32+", [](VM &vm, uint32_t argc, Value *args) -> Value {
    uint32_t r = 0;
    for (uint32_t i = 0; i < argc; ++i) {
      if (!vxs_is_number(args[i]) && !args[i].is_machine()) return vm.numeric_contract("u32+", args[i]);
      r += to_u32(args[i]);   // wraps, as intended
    }
    return from_u32(r);
  }, 0, UINT32_MAX));

  def_global("u32*", heap.make_subr("u32*", [](VM &vm, uint32_t argc, Value *args) -> Value {
    uint32_t r = 1;
    for (uint32_t i = 0; i < argc; ++i) {
      if (!vxs_is_number(args[i]) && !args[i].is_machine()) return vm.numeric_contract("u32*", args[i]);
      r *= to_u32(args[i]);
    }
    return from_u32(r);
  }, 0, UINT32_MAX));

  def_global("u32-xor", heap.make_subr("u32-xor", [](VM &vm, uint32_t argc, Value *args) -> Value {
    uint32_t r = 0;
    for (uint32_t i = 0; i < argc; ++i) {
      if (!vxs_is_number(args[i]) && !args[i].is_machine()) return vm.numeric_contract("u32-xor", args[i]);
      r ^= to_u32(args[i]);
    }
    return from_u32(r);
  }, 0, UINT32_MAX));

  def_global("u32-and", heap.make_subr("u32-and", [](VM &vm, uint32_t argc, Value *args) -> Value {
    uint32_t r = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < argc; ++i) {
      if (!vxs_is_number(args[i]) && !args[i].is_machine()) return vm.numeric_contract("u32-and", args[i]);
      r &= to_u32(args[i]);
    }
    return from_u32(r);
  }, 0, UINT32_MAX));

  def_global("u32-or", heap.make_subr("u32-or", [](VM &vm, uint32_t argc, Value *args) -> Value {
    uint32_t r = 0;
    for (uint32_t i = 0; i < argc; ++i) {
      if (!vxs_is_number(args[i]) && !args[i].is_machine()) return vm.numeric_contract("u32-or", args[i]);
      r |= to_u32(args[i]);
    }
    return from_u32(r);
  }, 0, UINT32_MAX));

  def_global("u32-not", heap.make_subr("u32-not", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0]) && !args[0].is_machine()) return vm.numeric_contract("u32-not", args[0]);
    return from_u32(~to_u32(args[0]));
  }, 1, 1));

  // Shifts are LOGICAL: no sign to extend, and a shift of 32 or more is
  // zero rather than undefined (C++ would leave that up to the hardware).
  def_global("u32-shl", heap.make_subr("u32-shl", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0]) && !args[0].is_machine()) return vm.numeric_contract("u32-shl", args[0]);
    if (!vxs_is_number(args[1]) && !args[1].is_machine()) return vm.numeric_contract("u32-shl", args[1]);
    uint32_t n = to_u32(args[1]);
    return from_u32(n >= 32 ? 0u : (to_u32(args[0]) << n));
  }, 2, 2));

  def_global("u32-shr", heap.make_subr("u32-shr", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0]) && !args[0].is_machine()) return vm.numeric_contract("u32-shr", args[0]);
    if (!vxs_is_number(args[1]) && !args[1].is_machine()) return vm.numeric_contract("u32-shr", args[1]);
    uint32_t n = to_u32(args[1]);
    return from_u32(n >= 32 ? 0u : (to_u32(args[0]) >> n));
  }, 2, 2));

  // Rotate left. The one operation Threefry is built out of, and the one
  // C++ makes easy to write wrongly: x << 32 is undefined behaviour, so
  // the n % 32 == 0 case must be handled rather than assumed.
  def_global("u32-rotl", heap.make_subr("u32-rotl", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!vxs_is_number(args[0]) && !args[0].is_machine()) return vm.numeric_contract("u32-rotl", args[0]);
    if (!vxs_is_number(args[1]) && !args[1].is_machine()) return vm.numeric_contract("u32-rotl", args[1]);
    uint32_t x = to_u32(args[0]);
    uint32_t n = to_u32(args[1]) & 31u;
    return from_u32(n == 0 ? x : ((x << n) | (x >> (32 - n))));
  }, 2, 2));

  // (arithmetic-shift n count): n * 2^count, rounded toward negative
  // infinity. It used to truncate to 32 bits, so (ash 1 40) was 0, and it
  // shifted by the raw count, which is undefined behaviour from 64 on.
  auto subr_ash = [](VM &vm, uint32_t, Value *args) -> Value {
    if (any_machine(2, args)) return machine_shift(vm, args[0], args[1]);
    IntOperand n, count;
    if (!integer_operand(vm, args[0], "arithmetic-shift", n) ||
        !integer_operand(vm, args[1], "arithmetic-shift", count))
      return Value::unspecified();
    if (count.big || std::fabs(count.d) > static_cast<double>(kMaxBignumBits)) {
      // A shift that large leaves 0 or -1 to the right, and refuses to the left.
      if (count.d < 0) return Value::from_int(num_compare(args[0], Value::from_int(0)) < 0 ? -1 : 0);
      if (num_compare(args[0], Value::from_int(0)) == 0) return Value::from_int(0);
      return vm.contract_violation("arithmetic-shift", "the result would pass 2^27 bits, which vxs refuses");
    }
    const int64_t c = count.exact ? count.i : static_cast<int64_t>(count.d);
    if (!n.big && std::fabs(n.d) <= 9007199254740992.0) {
      const int64_t v = args[0].as_int();
      if (v == 0) return Value::from_int(0);
      if (c <= 0) return Value::from_int(c <= -63 ? (v < 0 ? -1 : 0) : v >> -c);  // C++20: floor
      if (c < 63 && ((v << c) >> c) == v) return vxs_integer(vm, v << c);
    }
    MpTemp t, r;
    const mp_int *x = operand_mp(args[0], t);
    if (c >= 0) {
      if (mp_count_bits(x) + c > kMaxBignumBits)
        return vm.contract_violation("arithmetic-shift", "the result would pass 2^27 bits, which vxs refuses");
      mp_ok(mp_mul_2d(x, static_cast<int>(c), &r.z));
    } else {
      mp_ok(mp_signed_rsh(x, static_cast<int>(-c), &r.z));
    }
    return vxs_from_mp(vm, &r.z);
  };
  def_global("ash", heap.make_subr("ash", subr_ash, 2, 2));
  def_global("arithmetic-shift", heap.make_subr("arithmetic-shift", subr_ash, 2, 2));

  // Equivalence predicate eqv?
  auto subr_eqv = [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(values_eqv(args[0], args[1]));
  };
  def_global("eqv?", heap.make_subr("eqv?", subr_eqv, 2, 2));

  // Concurrency
  auto subr_active_count = [](VM &vm, uint32_t, Value *) -> Value {
    return Value::from_int(static_cast<int64_t>(vm.active_fibers.size()));
  };
  def_global("active-fibers-count", heap.make_subr("active-fibers-count", subr_active_count, 0, 0));

  // (run-fibers [max-rounds]) — pump the scheduler until every active
  // fiber completes, or for at most max-rounds full rounds. Each round
  // steps each fiber to its own (yield)/completion/error — never an
  // arbitrary instruction boundary, which is the atomicity Scheme code
  // gets to rely on (the yield points are the lock boundaries; there are
  // no locks because none are needed). The optional argument counts
  // ROUNDS — a unit a Scheme program can reason about — not instructions,
  // which it never could. Unbounded by default: a fiber that never
  // yields is the program's bug, same as any other infinite loop.
  auto subr_run_fibers = [](VM &vm, uint32_t argc, Value *args) -> Value {
    size_t max_rounds = VM::UNBOUNDED;
    if (argc > 0) {
      double r;
      if (!vxs_count_arg(vm, args[0], "run-fibers", r)) return Value::unspecified();
      max_rounds = static_cast<size_t>(r);
    }
    for (size_t round = 0; !vm.active_fibers.empty() && round < max_rounds; ++round) {
      vm.step_all_active_fibers();
    }
    return Value::from_int(static_cast<int64_t>(vm.active_fibers.size()));
  };
  def_global("run-fibers", heap.make_subr("run-fibers", subr_run_fibers, 0, 1));

  // ---------------------------------------------------------------------------
  // Modern Collections: Vectors
  // ---------------------------------------------------------------------------
  auto subr_vector = [](VM &vm, uint32_t argc, Value *args) -> Value {
    Value vec = vm.heap.make_vector(argc);
    ObjVector *ov = vec.as_ptr<ObjVector>();
    for (uint32_t i = 0; i < argc; ++i) ov->set(i, args[i]);
    return vec;
  };
  def_global("vector", heap.make_subr("vector", subr_vector, 0, UINT32_MAX));
  // Reserved name the reader desugars [...] to (vx_reader.h) — kept distinct
  // from "vector" itself so quote/quasiquote/do/let's bracket-form detection
  // (see quote_materialize etc. in vx_compiler.h) can't be confused by a
  // user's own quoted list that happens to start with the symbol `vector`.
  def_global("%bracket-vector", heap.make_subr("%bracket-vector", subr_vector, 0, UINT32_MAX));

  auto subr_make_vector = [](VM &vm, uint32_t argc, Value *args) -> Value {
    // The cast to uint32_t is why this needs a guard: (make-vector -1)
    // became a request for 4294967295 elements, which does not fail — it
    // hangs, allocating until the process dies. make-bytes already checked
    // this; make-vector did not.
    if (!args[0].is_int() || args[0].as_int() < 0 || args[0].as_int() > UINT32_MAX) {
      vm.raise_contract("make-vector: expected a non-negative length, got " +
                        vm.format_value(args[0]));
    }
    uint32_t size = static_cast<uint32_t>(args[0].as_int());
    Value fill = argc > 1 ? args[1] : Value::unspecified();
    return vm.heap.make_vector(size, fill);
  };
  def_global("make-vector", heap.make_subr("make-vector", subr_make_vector, 1, 2));

  auto subr_vector_ref = [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_vector(args[0])) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] vector-ref: expected vector, got " + vm.format_value(args[0]);
      }
      return Value::unspecified();
    }
    ObjVector *ov = args[0].as_ptr<ObjVector>();
    double ixd;
    if (!vxs_index_arg(vm, args[1], "vector-ref", ixd)) return Value::unspecified();
    if (ixd < 0.0 || ixd >= static_cast<double>(ov->size)) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] vector-ref: index " + vm.format_value(args[1]) + " out of bounds";
      }
      return Value::unspecified();
    }
    return ov->get(static_cast<uint32_t>(ixd));
  };
  def_global("vector-ref", heap.make_subr("vector-ref", subr_vector_ref, 2, 2));

  auto subr_vector_set = [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_vector(args[0])) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] vector-set!: expected vector, got " + vm.format_value(args[0]);
      }
      return Value::unspecified();
    }
    ObjVector *ov = args[0].as_ptr<ObjVector>();
    double ixd;
    if (!vxs_index_arg(vm, args[1], "vector-set!", ixd)) return Value::unspecified();
    if (ixd < 0.0 || ixd >= static_cast<double>(ov->size)) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] vector-set!: index " + vm.format_value(args[1]) + " out of bounds";
      }
      return Value::unspecified();
    }
    ov->set(static_cast<uint32_t>(ixd), args[2]);
    return Value::unspecified();
  };
  def_global("vector-set!", heap.make_subr("vector-set!", subr_vector_set, 3, 3));

  def_global("vector-length", heap.make_subr("vector-length", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_vector(args[0])) return Value::from_int(0);
    return Value::from_int(static_cast<int64_t>(args[0].as_ptr<ObjVector>()->size));
  }, 1, 1));

  def_global("list->vector", heap.make_subr("list->vector", [](VM &vm, uint32_t, Value *args) -> Value {
    std::vector<Value> elems;
    Value cur = args[0];
    while (Heap::is_cons(cur)) {
      elems.push_back(Heap::car(cur));
      cur = Heap::cdr(cur);
    }
    ObjVector *vec = vm.heap.allocate<ObjVector>(static_cast<uint32_t>(elems.size()));
    for (size_t i = 0; i < elems.size(); ++i) vec->set(i, elems[i]);
    return Value::from_ptr(vec);
  }, 1, 1));

  def_global("vector->list", heap.make_subr("vector->list", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_vector(args[0])) return Value::nil();
    ObjVector *vec = args[0].as_ptr<ObjVector>();
    Value res = Value::nil();
    vm.push_temp_root(&res);
    for (int i = static_cast<int>(vec->size) - 1; i >= 0; --i) {
      res = vm.heap.cons(vec->get(i), res);
    }
    vm.pop_temp_root();
    return res;
  }, 1, 1));

  def_global("string->list", heap.make_subr("string->list", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0])) return Value::nil();
    std::string_view sv = args[0].as_ptr<ObjString>()->view();
    Value res = Value::nil();
    vm.push_temp_root(&res);
    for (int i = static_cast<int>(sv.size()) - 1; i >= 0; --i) {
      res = vm.heap.cons(Value::from_char(sv[i]), res);
    }
    vm.pop_temp_root();
    return res;
  }, 1, 1));

  def_global("void", heap.make_subr("void", [](VM &, uint32_t, Value *) -> Value {
    return Value::unspecified();
  }, 0, UINT32_MAX));

  def_global("unspecified", heap.make_subr("unspecified", [](VM &, uint32_t, Value *) -> Value {
    return Value::unspecified();
  }, 0, 0));

  // ---------------------------------------------------------------------------
  // Modern Collections: Associative Maps
  // ---------------------------------------------------------------------------
  // An ObjMap is an insertion-ordered association vector, which builds a
  // hash index once it is large (see ObjMap). The constructors are the
  // {k v ...} literal and make-map, below.
  //
  // The {k v ...} literal desugars to this reserved name — see the
  // %bracket-vector comment above. The reader
  // refuses an odd count; this check covers a direct call, which used to
  // drop the unpaired key silently.
  def_global("%brace-map", heap.make_subr("%brace-map", [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (argc % 2 != 0) {
      vm.raise_contract("{...}: a map needs an even number of forms, key then value; the last key has no value");
    }
    std::vector<std::pair<Value, Value>> kvs;
    for (uint32_t i = 0; i < argc; i += 2) {
      kvs.push_back({args[i], args[i + 1]});
    }
    return vm.heap.make_map(std::move(kvs));
  }, 0, UINT32_MAX));

  // (make-map) is {}; (make-map equal?) is an empty map whose keys compare
  // by equal?, SRFI 125's (make-hash-table equal?): see AN EQUAL? MAP at
  // ObjMap. Every map-* procedure works on either. equal? is the one rule
  // offered beside the default, because it is the one asked for, by memo
  // tables keyed on expressions; another would come with its own hash.
  def_global("make-map", heap.make_subr("make-map", [](VM &vm, uint32_t argc, Value *args) -> Value {
    const bool by_equal = argc == 1;
    if (by_equal && !(Heap::is_subr(args[0]) && args[0].as_ptr<ObjSubr>()->fn == subr_equal))
      vm.raise_contract("make-map: the key rule is equal?, or none for the default rule; got " +
                        vm.format_value(args[0]));
    Value m = vm.heap.make_map();
    m.as_ptr<ObjMap>()->by_equal = by_equal;
    return m;
  }, 0, 1));

  auto subr_map_ref = [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (!Heap::is_map(args[0])) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] map-ref: expected map, got " + vm.format_value(args[0]);
      }
      return Value::unspecified();
    }
    ObjMap *m = args[0].as_ptr<ObjMap>();
    Value def_val = argc > 2 ? args[2] : map_missing();
    return m->get(args[1], def_val);
  };
  def_global("map-ref", heap.make_subr("map-ref", subr_map_ref, 2, 3));

  auto subr_map_set = [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_map(args[0])) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] map-set!: expected map, got " + vm.format_value(args[0]);
      }
      return Value::unspecified();
    }
    ObjMap *m = args[0].as_ptr<ObjMap>();
    // A new mutable string key goes in as an immutable copy (see ObjMap);
    // a new value for a key that is there already copies nothing.
    int64_t i = m->find(args[1]);
    if (i < 0 && Heap::is_string(args[1]) && !Heap::is_immutable(args[1])) {
      Rooted key(vm.heap, vm.heap.map_key(args[1]));
      m->put(i, key, args[2]);
    } else {
      m->put(i, args[1], args[2]);
    }
    return args[0];
  };
  def_global("map-set!", heap.make_subr("map-set!", subr_map_set, 3, 3));

  // (map-copy m) — a SHALLOW copy, the same contract vector-copy and
  // string-copy have. The spine is fresh, so adding or removing a key does
  // not touch the original; the values are shared.
  //
  // Scheme's convention is that aggregates are mutable and you copy
  // explicitly, which is why every other aggregate here already has a
  // -copy. Without it, sieving a map out of something and editing it
  // silently edits what you sieved it from.
  //
  // ⚠️ SHALLOW is load bearing to understand: if a value is itself a map,
  // the copy shares it, and editing the inner map is visible through both.
  // Nested structures want a copy per level.
  def_global("map-copy", heap.make_subr("map-copy", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_map(args[0])) vm.raise_contract("map-copy: expected a map");
    // Allocated before the entries are read out, so the source stays
    // rooted on the caller's stack across the allocation and nothing is
    // held across a possible collection.
    Value nv = vm.heap.make_map();
    nv.as_ptr<ObjMap>()->assign(*args[0].as_ptr<ObjMap>());
    return nv;
  }, 1, 1));

  // (map-delete! m k) — removes k if present, otherwise does nothing.
  // Unspecified return, per the convention that a bang procedure reports
  // nothing; ask map-has? first if you need to know.
  def_global("map-delete!", heap.make_subr("map-delete!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_map(args[0])) vm.raise_contract("map-delete!: expected a map");
    args[0].as_ptr<ObjMap>()->erase(args[1]);
    return Value::unspecified();
  }, 2, 2));

  def_global("map-has?", heap.make_subr("map-has?", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_map(args[0])) return Value::boolean_false();
    return Value::from_bool(args[0].as_ptr<ObjMap>()->has(args[1]));
  }, 2, 2));

  def_global("map-keys", heap.make_subr("map-keys", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_map(args[0])) return Value::nil();
    ObjMap *m = args[0].as_ptr<ObjMap>();
    Value res = Value::nil();
    vm.push_temp_root(&res);
    for (auto it = m->entries.rbegin(); it != m->entries.rend(); ++it) {
      res = vm.heap.cons(it->first, res);
    }
    vm.pop_temp_root();
    return res;
  }, 1, 1));

  def_global("map-values", heap.make_subr("map-values", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_map(args[0])) return Value::nil();
    ObjMap *m = args[0].as_ptr<ObjMap>();
    Value res = Value::nil();
    vm.push_temp_root(&res);
    for (auto it = m->entries.rbegin(); it != m->entries.rend(); ++it) {
      res = vm.heap.cons(it->second, res);
    }
    vm.pop_temp_root();
    return res;
  }, 1, 1));

  def_global("map-count", heap.make_subr("map-count", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_map(args[0])) return Value::from_int(0);
    return Value::from_int(static_cast<int64_t>(args[0].as_ptr<ObjMap>()->entries.size()));
  }, 1, 1));


  // ---------------------------------------------------------------------------
  // Polymorphic get
  // ---------------------------------------------------------------------------
  auto subr_get = [](VM &vm, uint32_t argc, Value *args) -> Value {
    Value coll = args[0];
    Value key = args[1];
    Value def_val = argc > 2 ? args[2] : map_missing();
    if (Heap::is_map(coll)) {
      return coll.as_ptr<ObjMap>()->get(key, def_val);
    }
    if (Heap::is_vector(coll)) {
      ObjVector *ov = coll.as_ptr<ObjVector>();
      if (key.is_int()) {
        int64_t ix = key.as_int();
        if (ix >= 0 && ix < static_cast<int64_t>(ov->size)) return ov->get(static_cast<uint32_t>(ix));
      }
      return def_val;
    }
    if (Heap::is_cons(coll)) {
      if (key.is_int()) {
        int64_t ix = key.as_int();
        Value cur = coll;
        while (ix > 0 && Heap::is_cons(cur)) {
          cur = Heap::cdr(cur);
          --ix;
        }
        if (ix == 0 && Heap::is_cons(cur)) return Heap::car(cur);
      }
      return def_val;
    }
    // Property list fallback: (get symbol prop [default])
    std::string s1 = vm.format_value(coll);
    std::string s2 = vm.format_value(key);
    auto it = vm.property_table.find({s1, s2});
    if (it != vm.property_table.end()) return it->second;
    return argc > 2 ? def_val : Value::boolean_false();
  };
  def_global("get", heap.make_subr("get", subr_get, 2, 3));

  // ---------------------------------------------------------------------------
  // Keywords
  // ---------------------------------------------------------------------------
  def_global("keyword?", heap.make_subr("keyword?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_keyword());
  }, 1, 1));

  def_global("symbol?", heap.make_subr("symbol?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(args[0].is_symbol());
  }, 1, 1));

  def_global("symbol->string", heap.make_subr("symbol->string", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!args[0].is_symbol()) return vm.heap.make_string("");
    // Immutable, as R7RS section 3.4 says the strings of symbol->string are.
    return vm.heap.make_immutable_string(vm.get_symbol_name(args[0].as_symbol_id()));
  }, 1, 1));

  def_global("string->symbol", heap.make_subr("string->symbol", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0])) return Value::unspecified();
    std::string s(args[0].as_ptr<ObjString>()->view());
    return Value::from_symbol_id(vm.intern(s));
  }, 1, 1));

  def_global("keyword->string", heap.make_subr("keyword->string", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!args[0].is_keyword()) return vm.heap.make_string("");
    return vm.heap.make_string(vm.get_symbol_name(args[0].as_keyword_id()));
  }, 1, 1));

  def_global("string->keyword", heap.make_subr("string->keyword", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0])) return Value::unspecified();
    std::string_view sv = args[0].as_ptr<ObjString>()->view();
    uint32_t id = vm.intern(std::string(sv));
    return Value::from_keyword_id(id);
  }, 1, 1));

  // ---------------------------------------------------------------------------
  // Metaprogramming & Macros
  // ---------------------------------------------------------------------------
  def_global("gensym", heap.make_subr("gensym", [](VM &vm, uint32_t argc, Value *args) -> Value {
    std::string pfx = "g";
    if (argc > 0) {
      if (Heap::is_string(args[0])) pfx = std::string(args[0].as_ptr<ObjString>()->view());
      else if (args[0].is_symbol()) pfx = vm.get_symbol_name(args[0].as_symbol_id());
    }
    std::string sym = pfx + "_" + std::to_string(vm.next_gensym_id++);
    return Value::from_symbol_id(vm.intern(sym));
  }, 0, 1));

  auto subr_macroexpand_1 = [](VM &vm, uint32_t, Value *args) -> Value {
    Value form = args[0];
    if (Heap::is_cons(form) && Heap::car(form).is_symbol()) {
      std::string op = vm.get_symbol_name(Heap::car(form).as_symbol_id());
      auto it = vm.macros.find(op);
      if (it != vm.macros.end()) {
        std::vector<Value> raw_args;
        Value cur = Heap::cdr(form);
        while (Heap::is_cons(cur)) {
          raw_args.push_back(Heap::car(cur));
          cur = Heap::cdr(cur);
        }
        return vm.call_closure(it->second, raw_args);
      }
    }
    return form;
  };
  def_global("macroexpand-1", heap.make_subr("macroexpand-1", subr_macroexpand_1, 1, 1));

  auto subr_macroexpand = [](VM &vm, uint32_t, Value *args) -> Value {
    Value form = args[0];
    while (Heap::is_cons(form) && Heap::car(form).is_symbol()) {
      std::string op = vm.get_symbol_name(Heap::car(form).as_symbol_id());
      auto it = vm.macros.find(op);
      if (it != vm.macros.end()) {
        std::vector<Value> raw_args;
        Value cur = Heap::cdr(form);
        while (Heap::is_cons(cur)) {
          raw_args.push_back(Heap::car(cur));
          cur = Heap::cdr(cur);
        }
        form = vm.call_closure(it->second, raw_args);
      } else {
        break;
      }
    }
    return form;
  };
  def_global("macroexpand", heap.make_subr("macroexpand", subr_macroexpand, 1, 1));

  def_global("macro?", heap.make_subr("macro?", [](VM &vm, uint32_t, Value *args) -> Value {
    if (args[0].is_symbol()) {
      std::string name = vm.get_symbol_name(args[0].as_symbol_id());
      return Value::from_bool(vm.macros.find(name) != vm.macros.end());
    }
    return Value::boolean_false();
  }, 1, 1));

  // ---------------------------------------------------------------------------
  // Standard Scheme Predicates & Numeric Operations
  // ---------------------------------------------------------------------------
  def_global("zero?", heap.make_subr("zero?", [](VM &vm, uint32_t, Value *args) -> Value {
    if (args[0].is_m31()) return Value::from_bool(args[0].as_m31() == 0);
    if (args[0].is_machine()) {
      Value zero = args[0].is_f32() ? Value::from_f32(0.0f) : machine_int(args[0].machine_type(), 0);
      const int c = machine_compare(args[0], zero);
      return Value::from_bool(c != 2 && c == 0);
    }
    if (!vxs_is_number(args[0])) return vm.numeric_contract("zero?", args[0]);
    // Exactly: a ratio's double may be 0.0. A NaN is none of the three.
    return Value::from_bool(!(args[0].is_double() && std::isnan(args[0].as_double())) && vxs_sign(args[0]) == 0);
  }, 1, 1));

  def_global("positive?", heap.make_subr("positive?", [](VM &vm, uint32_t, Value *args) -> Value {
    if (args[0].is_machine()) {
      Value zero = args[0].is_f32() ? Value::from_f32(0.0f) : machine_int(args[0].machine_type(), 0);
      const int c = machine_compare(args[0], zero);
      return Value::from_bool(c != 2 && c > 0);
    }
    if (!vxs_is_number(args[0])) return vm.numeric_contract("positive?", args[0]);
    // Exactly: a ratio's double may be 0.0. A NaN is none of the three.
    return Value::from_bool(!(args[0].is_double() && std::isnan(args[0].as_double())) && vxs_sign(args[0]) > 0);
  }, 1, 1));

  def_global("negative?", heap.make_subr("negative?", [](VM &vm, uint32_t, Value *args) -> Value {
    if (args[0].is_machine()) {
      Value zero = args[0].is_f32() ? Value::from_f32(0.0f) : machine_int(args[0].machine_type(), 0);
      const int c = machine_compare(args[0], zero);
      return Value::from_bool(c != 2 && c < 0);
    }
    if (!vxs_is_number(args[0])) return vm.numeric_contract("negative?", args[0]);
    // Exactly: a ratio's double may be 0.0. A NaN is none of the three.
    return Value::from_bool(!(args[0].is_double() && std::isnan(args[0].as_double())) && vxs_sign(args[0]) < 0);
  }, 1, 1));

  def_global("even?", heap.make_subr("even?", [](VM &vm, uint32_t, Value *args) -> Value {
    if (args[0].is_u32() || args[0].is_i32()) return Value::from_bool((args[0].machine_bits() & 1u) == 0);
    IntOperand n;
    if (!integer_operand(vm, args[0], "even?", n)) return Value::unspecified();
    if (n.big) return Value::from_bool(mp_iseven(vxs_mp(args[0])));
    return Value::from_bool(n.exact ? n.i % 2 == 0 : std::fmod(n.d, 2.0) == 0.0);
  }, 1, 1));

  def_global("odd?", heap.make_subr("odd?", [](VM &vm, uint32_t, Value *args) -> Value {
    if (args[0].is_u32() || args[0].is_i32()) return Value::from_bool((args[0].machine_bits() & 1u) != 0);
    IntOperand n;
    if (!integer_operand(vm, args[0], "odd?", n)) return Value::unspecified();
    if (n.big) return Value::from_bool(mp_isodd(vxs_mp(args[0])));
    return Value::from_bool(n.exact ? n.i % 2 != 0 : std::fmod(n.d, 2.0) != 0.0);
  }, 1, 1));

  def_global("quotient", heap.make_subr("quotient", [](VM &vm, uint32_t, Value *args) -> Value {
    if (any_machine(2, args)) return machine_division(vm, args, "quotient", IntDiv::Quotient);
    return integer_division(vm, args, "quotient", IntDiv::Quotient);
  }, 2, 2));

  def_global("remainder", heap.make_subr("remainder", [](VM &vm, uint32_t, Value *args) -> Value {
    if (any_machine(2, args)) return machine_division(vm, args, "remainder", IntDiv::Remainder);
    return integer_division(vm, args, "remainder", IntDiv::Remainder);
  }, 2, 2));

  def_global("modulo", heap.make_subr("modulo", [](VM &vm, uint32_t, Value *args) -> Value {
    if (any_machine(2, args)) return machine_division(vm, args, "modulo", IntDiv::Modulo);
    return integer_division(vm, args, "modulo", IntDiv::Modulo);
  }, 2, 2));

  def_global("truncate", heap.make_subr("truncate", [](VM &vm, uint32_t, Value *args) -> Value {
    if (vxs_is_exact_integer(args[0])) return args[0];
    if (Heap::is_ratio(args[0])) return ratio_round(vm, args[0], Rounding::Truncate);
    if (!vxs_is_number(args[0]))
      return f32_unary(vm, "truncate", args[0], [](double x) { return std::trunc(x); }, true);
    return Value::from_double(std::trunc(vxs_as_num(args[0])));
  }, 1, 1));

  // Structural Equality
  def_global("equal?", heap.make_subr("equal?", subr_equal, 2, 2));

  def_global("memq", heap.make_subr("memq", [](VM &, uint32_t, Value *args) -> Value {
    Value item = args[0];
    Value cur = args[1];
    while (Heap::is_cons(cur)) {
      if (Heap::car(cur) == item) return cur;
      cur = Heap::cdr(cur);
    }
    return Value::boolean_false();
  }, 2, 2));

  def_global("assq", heap.make_subr("assq", [](VM &, uint32_t, Value *args) -> Value {
    Value key = args[0];
    Value cur = args[1];
    while (Heap::is_cons(cur)) {
      Value pair = Heap::car(cur);
      if (Heap::is_cons(pair) && Heap::car(pair) == key) return pair;
      cur = Heap::cdr(cur);
    }
    return Value::boolean_false();
  }, 2, 2));

  auto subr_memv = [](VM &, uint32_t, Value *args) -> Value {
    for (Value cur = args[1]; Heap::is_cons(cur); cur = Heap::cdr(cur))
      if (values_eqv(Heap::car(cur), args[0])) return cur;
    return Value::boolean_false();
  };
  def_global("memv", heap.make_subr("memv", subr_memv, 2, 2));

  def_global("member", heap.make_subr("member", [](VM &, uint32_t, Value *args) -> Value {
    for (Value cur = args[1]; Heap::is_cons(cur); cur = Heap::cdr(cur))
      if (values_equal(Heap::car(cur), args[0])) return cur;
    return Value::boolean_false();
  }, 2, 2));

  auto subr_assv = [](VM &, uint32_t, Value *args) -> Value {
    for (Value cur = args[1]; Heap::is_cons(cur); cur = Heap::cdr(cur)) {
      Value pair = Heap::car(cur);
      if (Heap::is_cons(pair) && values_eqv(Heap::car(pair), args[0])) return pair;
    }
    return Value::boolean_false();
  };
  def_global("assv", heap.make_subr("assv", subr_assv, 2, 2));

  def_global("assoc", heap.make_subr("assoc", [](VM &, uint32_t, Value *args) -> Value {
    for (Value cur = args[1]; Heap::is_cons(cur); cur = Heap::cdr(cur)) {
      Value pair = Heap::car(cur);
      if (Heap::is_cons(pair) && values_equal(Heap::car(pair), args[0])) return pair;
    }
    return Value::boolean_false();
  }, 2, 2));

  // Strings
  def_global("number->string", heap.make_subr("number->string", [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (!vxs_is_number(args[0]) && !args[0].is_machine()) return vm.numeric_contract("number->string", args[0]);
    int radix = 10;
    if (argc > 1) {
      // A radix that was not a fixnum in [2, 36] used to be ignored, and
      // the number came back in decimal as if none had been given.
      double r;
      if (!vxs_index_arg(vm, args[1], "number->string", r)) return Value::unspecified();
      if (r < 2.0 || r > 36.0) {
        vxs_fail(vm, "number->string: radix must be between 2 and 36, got " + vm.format_value(args[1]));
        return Value::unspecified();
      }
      radix = static_cast<int>(r);
    }
    // As write writes it, suffix and all; a u32 or an i32 in the radix
    // asked for, which the reader reads back under a radix prefix: #xffu.
    if (args[0].is_machine()) {
      if (radix == 10 || args[0].is_f32()) return vm.heap.make_string(vm.format_value(args[0]));
      MpTemp z;
      mp_set_i64(&z.z, args[0].is_u32() ? static_cast<int64_t>(args[0].as_u32()) : args[0].as_i32());
      return vm.heap.make_string(vxs_bignum_to_string(&z.z, radix) + (args[0].is_u32() ? "u" : "i32"));
    }
    if (Heap::is_bignum(args[0]))
      return vm.heap.make_string(vxs_bignum_to_string(vxs_mp(args[0]), radix));
    if (Heap::is_ratio(args[0])) {
      const ObjRatio *r = args[0].as_ptr<ObjRatio>();
      return vm.heap.make_string(vxs_bignum_to_string(&r->num, radix) + "/" +
                                 vxs_bignum_to_string(&r->den, radix));
    }
    if (radix != 10) {
      // Both exact fixnums and INTEGRAL flonums format here. This path
      // used to accept only fixnums, so (number->string x 16) on an
      // integral flonum (every u32 above 2^31 was one, while fixnums were
      // 32-bit) fell through and silently returned DECIMAL text, ignoring
      // the radix it was handed. Formatting it is the useful answer; note
      // that R7RS leaves inexact + non-decimal radix undefined, and
      // exactness does not round-trip through it below 2^31.
      bool integral = false;
      int64_t iv = 0;
      if (args[0].is_int()) {
        iv = args[0].as_int();
        integral = true;
      } else if (args[0].is_double()) {
        double d = args[0].as_double();
        // 2^53 is where consecutive integers stop being representable.
        if (d == std::floor(d) && std::fabs(d) <= 9007199254740992.0) {
          iv = static_cast<int64_t>(d);
          integral = true;
        }
      }
      if (integral) {
        bool neg = iv < 0;
        uint64_t uv = neg ? static_cast<uint64_t>(-iv)
                          : static_cast<uint64_t>(iv);
        static const char DIGITS[] = "0123456789abcdefghijklmnopqrstuvwxyz";
        std::string digits;
        if (uv == 0) {
          digits = "0";
        } else {
          while (uv > 0) {
            digits.push_back(DIGITS[uv % static_cast<uint64_t>(radix)]);
            uv /= static_cast<uint64_t>(radix);
          }
          std::reverse(digits.begin(), digits.end());
        }
        if (neg) digits.insert(digits.begin(), '-');
        return vm.heap.make_string(digits);
      }
    }
    if (args[0].is_int()) {
      return vm.heap.make_string(std::to_string(args[0].as_int()));
    }
    if (args[0].is_double()) {
      // Route through the one shared formatter (format_double, used by
      // format_value/write/display too) rather than a second copy of
      // this logic — a second copy is exactly how this bug happened:
      // whole-number doubles here used to short-circuit to
      // std::to_string(int64_t), producing bare integer text ("0" for
      // 0.0) with no decimal point at all, indistinguishable from the
      // exact integer 0. string->number then read it back as exact,
      // and (eqv? 0.0 0) is false (eqv? requires matching exactness) —
      // number->string must produce something string->number reads
      // back as the SAME exactness, not just the same magnitude.
      // format_double already guards this (appends ".0" whenever
      // to_chars' output has neither '.' nor 'e'); this path just
      // wasn't using it.
      return vm.heap.make_string(format_double(args[0].as_double()));
    }
    return vm.heap.make_string("0");
  }, 1, 2));

  def_global("string->number", heap.make_subr("string->number", [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (!Heap::is_string(args[0])) return Value::boolean_false();
    std::string_view sv = args[0].as_ptr<ObjString>()->view();
    int radix = 10;
    if (argc > 1) {
      if (!args[1].is_int()) return Value::boolean_false();
      if (args[1].as_int() < 2 || args[1].as_int() > 36) return Value::boolean_false();
      radix = static_cast<int>(args[1].as_int());
    }

    // The reader's grammar (vxs_parse_number), with radix as the default
    // that a prefix in the text overrides: "#xff" is 255 whatever radix
    // says. #f for text that gives no number vxs can hold: text that is no
    // number, and "1e500" or "1/0" too, which the reader calls an error. A
    // literal is the programmer's claim, worth stopping on; this is a
    // question, as in a loop asking whether a usable number was typed.
    // strtod used to decide, so "inf" and "0x10" were numbers.
    Value v;
    std::string why;
    if (vxs_parse_number(vm, sv, radix, v, why) == NumberSyntax::Number) return v;
    return Value::boolean_false();
  }, 1, 2));

  def_global("string-length", heap.make_subr("string-length", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0])) return Value::from_int(0);
    return Value::from_int(static_cast<int64_t>(args[0].as_ptr<ObjString>()->view().size()));
  }, 1, 1));

  // string-ref and string-set! used to answer #\nul (or do nothing) for a
  // non-string, a non-number index or one out of range: the as_int() wart
  // in its string form.
  def_global("string-ref", heap.make_subr("string-ref", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0])) {
      vxs_fail(vm, "string-ref: contract violation, expected a string, got " + vm.format_value(args[0]));
      return Value::unspecified();
    }
    std::string_view sv = args[0].as_ptr<ObjString>()->view();
    double ix;
    if (!vxs_index_arg(vm, args[1], "string-ref", ix)) return Value::unspecified();
    if (ix < 0.0 || ix >= static_cast<double>(sv.size())) {
      vxs_fail(vm, "string-ref: index " + vm.format_value(args[1]) + " out of range for a string of length " +
                       std::to_string(sv.size()));
      return Value::unspecified();
    }
    return Value::from_char(sv[static_cast<size_t>(ix)]);
  }, 2, 2));

  // Anything that is neither a string nor a symbol used to fall through
  // this loop SILENTLY, so (string-append "a" 5) was "a" — an argument
  // discarded and a plausible-looking result returned. Worse than the
  // wrong value a bad cxr used to give, because there is nothing left to
  // notice.
  //
  // Symbols are still coerced. That is a deliberate extension rather than
  // an oversight (R7RS takes strings only), it is lossless, and enough of
  // this codebase builds messages out of symbol names to make it worth
  // keeping.
  def_global("string-append", heap.make_subr("string-append", [](VM &vm, uint32_t argc, Value *args) -> Value {
    std::string res;
    for (uint32_t i = 0; i < argc; ++i) {
      if (Heap::is_string(args[i])) {
        res += args[i].as_ptr<ObjString>()->view();
      } else if (args[i].is_symbol()) {
        res += vm.get_symbol_name(args[i].as_symbol_id());
      } else {
        if (vm.current_fiber) {
          vm.current_fiber->state = Fiber::State::Error;
          vm.current_fiber->error_message =
              "[VM Error] string-append: contract violation, expected a string, got " +
              vm.format_value(args[i]);
        }
        return Value::unspecified();
      }
    }
    return vm.heap.make_string(res);
  }, 0, UINT32_MAX));

  // R7RS requires 0 <= start <= end <= length, and a violation is an
  // error. Every one of them used to be papered over instead:
  //
  //   (substring 5 0 1)        was ""      non-string, silently empty
  //   (substring "abc" 1 99)   was "bc"    end past the end, clamped
  //   (substring "abc" 2 1)    was ""      start after end
  //   (substring "abc" -3 2)   was "ab"    negative start, clamped
  //   (substring "abc" "x" 2)  was "ab"    as_int() on a STRING
  //
  // The last is the one that decided it: reading a non-number through
  // as_int reinterprets whatever bits the value holds, which for a heap
  // object is a pointer. It happened to yield 0.
  //
  // Indices are any INTEGRAL number rather than strictly exact integers:
  // (/ 4 2) is inexact here, so (substring s 0 (/ n 2)) is a reasonable
  // thing to write and demanding exactness would reject it. 2.5 is still
  // refused.
  def_global("substring", heap.make_subr("substring", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0])) {
      vxs_fail(vm, "substring: contract violation, expected a string, got " +
                       vm.format_value(args[0]));
      return Value::unspecified();
    }
    std::string_view sv = args[0].as_ptr<ObjString>()->view();
    double ds, de;
    if (!vxs_index_arg(vm, args[1], "substring", ds)) return Value::unspecified();
    if (!vxs_index_arg(vm, args[2], "substring", de)) return Value::unspecified();
    long start = static_cast<long>(ds), end = static_cast<long>(de);
    long len = static_cast<long>(sv.size());
    if (start < 0 || end > len || start > end) {
      vxs_fail(vm, "substring: range out of bounds — need 0 <= start <= end <= " +
                       std::to_string(len) + ", got start " + std::to_string(start) +
                       " end " + std::to_string(end));
      return Value::unspecified();
    }
    return vm.heap.make_string(std::string(sv.substr(start, end - start)));
  }, 3, 3));

  def_global("make-string", heap.make_subr("make-string", [](VM &vm, uint32_t argc, Value *args) -> Value {
    double lend;
    if (!vxs_count_arg(vm, args[0], "make-string", lend)) return Value::unspecified();
    uint32_t len = static_cast<uint32_t>(lend);
    char fill = (argc > 1 && args[1].is_char()) ? args[1].as_char() : ' ';
    return vm.heap.make_string(std::string(len, fill));
  }, 1, 2));

  def_global("string", heap.make_subr("string", [](VM &vm, uint32_t argc, Value *args) -> Value {
    std::string s;
    s.reserve(argc);
    for (uint32_t i = 0; i < argc; ++i) {
      if (args[i].is_char()) s += args[i].as_char();
    }
    return vm.heap.make_string(s);
  }, 0, UINT32_MAX));

  def_global("string-copy", heap.make_subr("string-copy", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0])) return vm.heap.make_string("");
    return vm.heap.make_string(std::string(args[0].as_ptr<ObjString>()->view()));
  }, 1, 1));

  // (string->immutable-string s): s itself if it is immutable, else an
  // immutable copy (Racket's name and contract). A map shares such a key,
  // so a key made here once goes into any number of maps without a copy.
  def_global("string->immutable-string", heap.make_subr("string->immutable-string", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0])) {
      vxs_fail(vm, "string->immutable-string: contract violation, expected a string, got " + vm.format_value(args[0]));
      return Value::unspecified();
    }
    return vm.heap.map_key(args[0]);
  }, 1, 1));

  def_global("string-set!", heap.make_subr("string-set!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0])) {
      vxs_fail(vm, "string-set!: contract violation, expected a string, got " + vm.format_value(args[0]));
      return Value::unspecified();
    }
    if (Heap::is_immutable(args[0])) {
      vxs_fail(vm, "string-set!: contract violation, expected a mutable string, got the immutable string " +
                       vm.format_value(args[0]) + " (a literal, a map key, or a string from symbol->string, string->immutable-string or read-constant)");
      return Value::unspecified();
    }
    ObjString *os = args[0].as_ptr<ObjString>();
    double ix;
    if (!vxs_index_arg(vm, args[1], "string-set!", ix)) return Value::unspecified();
    if (ix < 0.0 || ix >= static_cast<double>(os->length)) {
      vxs_fail(vm, "string-set!: index " + vm.format_value(args[1]) + " out of range for a string of length " +
                       std::to_string(os->length));
      return Value::unspecified();
    }
    if (!args[2].is_char()) {
      vxs_fail(vm, "string-set!: contract violation, expected a character, got " + vm.format_value(args[2]));
      return Value::unspecified();
    }
    os->chars[static_cast<size_t>(ix)] = args[2].as_char();
    return Value::unspecified();
  }, 3, 3));

  def_global("string-fill!", heap.make_subr("string-fill!", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0]) || !args[1].is_char()) return Value::unspecified();
    if (Heap::is_immutable(args[0])) {
      vxs_fail(vm, "string-fill!: contract violation, expected a mutable string, got the immutable string " +
                       vm.format_value(args[0]) + " (a literal, a map key, or a string from symbol->string, string->immutable-string or read-constant)");
      return Value::unspecified();
    }
    ObjString *os = args[0].as_ptr<ObjString>();
    std::memset(os->chars, args[1].as_char(), os->length);
    return Value::unspecified();
  }, 2, 2));

  def_global("vector-fill!", heap.make_subr("vector-fill!", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_vector(args[0])) return Value::unspecified();
    ObjVector *ov = args[0].as_ptr<ObjVector>();
    for (uint32_t i = 0; i < ov->size; ++i) ov->set(i, args[1]);
    return Value::unspecified();
  }, 2, 2));

  // R7RS's answer to "why won't for-each/map walk a vector": separate,
  // type-specific procedures rather than generalizing for-each/map
  // themselves (see yesterday's for-each fix — vxs follows
  // mainstream Scheme here, not Clojure's single-seq-abstraction model).
  auto subr_vector_for_each = [](VM &vm, uint32_t argc, Value *args) -> Value {
    Value fn = args[0];
    for (uint32_t i = 1; i < argc; ++i) {
      if (!Heap::is_vector(args[i])) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] vector-for-each: not a vector, got " + vm.format_value(args[i]);
        return Value::unspecified();
      }
    }
    uint32_t len = args[1].as_ptr<ObjVector>()->size;
    for (uint32_t i = 2; i < argc; ++i) len = std::min(len, args[i].as_ptr<ObjVector>()->size);
    std::vector<Value> step_args(argc - 1);
    for (uint32_t i = 0; i < len; ++i) {
      for (uint32_t k = 1; k < argc; ++k) step_args[k - 1] = args[k].as_ptr<ObjVector>()->get(i);
      vm.call_value(fn, static_cast<uint32_t>(step_args.size()), step_args.data());
    }
    return Value::unspecified();
  };
  def_global("vector-for-each", heap.make_subr("vector-for-each", subr_vector_for_each, 2, UINT32_MAX));

  auto subr_vector_map = [](VM &vm, uint32_t argc, Value *args) -> Value {
    Value fn = args[0];
    for (uint32_t i = 1; i < argc; ++i) {
      if (!Heap::is_vector(args[i])) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] vector-map: not a vector, got " + vm.format_value(args[i]);
        return Value::unspecified();
      }
    }
    uint32_t len = args[1].as_ptr<ObjVector>()->size;
    for (uint32_t i = 2; i < argc; ++i) len = std::min(len, args[i].as_ptr<ObjVector>()->size);
    // `out`'s underlying ObjVector, once rooted, has a stable address for
    // the rest of this call (the collector never moves live objects) —
    // safe to cache `ov` across the loop the same way map/filter's
    // result-chain accumulators are protected via push_temp_root.
    Value out = vm.heap.make_vector(len);
    vm.push_temp_root(&out);
    ObjVector *ov = out.as_ptr<ObjVector>();
    std::vector<Value> step_args(argc - 1);
    for (uint32_t i = 0; i < len; ++i) {
      for (uint32_t k = 1; k < argc; ++k) step_args[k - 1] = args[k].as_ptr<ObjVector>()->get(i);
      Value res = Value::unspecified();
      res = vm.call_value(fn, static_cast<uint32_t>(step_args.size()), step_args.data());
      ov->set(i, res);
    }
    vm.pop_temp_root();
    return out;
  };
  def_global("vector-map", heap.make_subr("vector-map", subr_vector_map, 2, UINT32_MAX));

  auto subr_string_for_each = [](VM &vm, uint32_t argc, Value *args) -> Value {
    Value fn = args[0];
    for (uint32_t i = 1; i < argc; ++i) {
      if (!Heap::is_string(args[i])) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] string-for-each: not a string, got " + vm.format_value(args[i]);
        return Value::unspecified();
      }
    }
    uint32_t len = args[1].as_ptr<ObjString>()->length;
    for (uint32_t i = 2; i < argc; ++i) len = std::min(len, args[i].as_ptr<ObjString>()->length);
    std::vector<Value> step_args(argc - 1);
    for (uint32_t i = 0; i < len; ++i) {
      for (uint32_t k = 1; k < argc; ++k) step_args[k - 1] = Value::from_char(args[k].as_ptr<ObjString>()->chars[i]);
      vm.call_value(fn, static_cast<uint32_t>(step_args.size()), step_args.data());
    }
    return Value::unspecified();
  };
  def_global("string-for-each", heap.make_subr("string-for-each", subr_string_for_each, 2, UINT32_MAX));

  auto subr_string_map = [](VM &vm, uint32_t argc, Value *args) -> Value {
    Value fn = args[0];
    for (uint32_t i = 1; i < argc; ++i) {
      if (!Heap::is_string(args[i])) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] string-map: not a string, got " + vm.format_value(args[i]);
        return Value::unspecified();
      }
    }
    uint32_t len = args[1].as_ptr<ObjString>()->length;
    for (uint32_t i = 2; i < argc; ++i) len = std::min(len, args[i].as_ptr<ObjString>()->length);
    // No GC-safety concern building this up as a plain std::string —
    // unlike vector-map's output, it isn't Scheme-heap-visible (and thus
    // isn't at risk from an intervening collection) until make_string
    // constructs the real ObjString at the very end.
    std::string result;
    result.reserve(len);
    std::vector<Value> step_args(argc - 1);
    for (uint32_t i = 0; i < len; ++i) {
      for (uint32_t k = 1; k < argc; ++k) step_args[k - 1] = Value::from_char(args[k].as_ptr<ObjString>()->chars[i]);
      Value res = Value::unspecified();
      res = vm.call_value(fn, static_cast<uint32_t>(step_args.size()), step_args.data());
      if (res.is_char()) result += res.as_char();
    }
    return vm.heap.make_string(result);
  };
  def_global("string-map", heap.make_subr("string-map", subr_string_map, 2, UINT32_MAX));

  def_global("list->string", heap.make_subr("list->string", [](VM &vm, uint32_t, Value *args) -> Value {
    std::string s;
    Value cur = args[0];
    while (Heap::is_cons(cur)) {
      Value c = Heap::car(cur);
      if (c.is_char()) s += c.as_char();
      cur = Heap::cdr(cur);
    }
    return vm.heap.make_string(s);
  }, 1, 1));

  // Control & IO
  def_global("gc", heap.make_subr("gc", [](VM &vm, uint32_t, Value *) -> Value {
    vm.collect_garbage();
    return Value::unspecified();
  }, 0, 0));

  // (vm-stats) -> association list of runtime counters. Same numbers the
  // wasm build serves over vxs_stats_json, available here so allocation
  // behaviour is measurable from a plain CLI benchmark instead of being
  // inferred from wall-clock deltas.
  def_global("vm-stats", heap.make_subr("vm-stats", [](VM &vm, uint32_t, Value *) -> Value {
    GCGuard guard(vm.heap);
    auto entry = [&vm](const char *name, size_t v) {
      return vm.heap.cons(vm.heap.cons(Value::from_symbol_id(vm.intern(name)),
                                       vxs_integer(vm, static_cast<int64_t>(v))),
                          Value::nil());
    };
    // Built back-to-front so the list reads in the order written here.
    Value list = Value::nil();
    auto push = [&](const char *name, size_t v) {
      Value cell = entry(name, v);
      Heap::set_cdr(cell, list);
      list = cell;
    };
    push("active-fibers", vm.active_fibers.size());
    push("gc-last-freed", vm.heap.get_last_gc_freed());
    push("gc-count", vm.heap.get_gc_count());
    push("gc-threshold", vm.heap.get_gc_threshold());
    push("total-objects-freed", vm.heap.get_total_objects_freed());
    push("total-objects-allocated", vm.heap.get_total_objects_allocated());
    push("total-bytes-allocated", vm.heap.get_total_bytes_allocated());
    push("live-objects", vm.heap.get_live_objects());
    push("live-bytes", vm.heap.get_bytes_allocated());
    return list;
  }, 0, 0));

  def_global("time", heap.make_subr("time", [](VM &vm, uint32_t, Value *args) -> Value {
    Value thunk = args[0];
    auto t0 = std::chrono::high_resolution_clock::now();
    Value res = Value::unspecified();
    vm.push_temp_root(&res);
    if (Heap::is_closure(thunk)) {
      res = vm.call_closure(thunk.as_ptr<ObjClosure>(), {});
    } else if (Heap::is_subr(thunk)) {
      res = vm.call_subr(thunk.as_ptr<ObjSubr>(), 0, nullptr);
    }
    auto t1 = std::chrono::high_resolution_clock::now();
    double secs = std::chrono::duration<double>(t1 - t0).count();
    Value pair = vm.heap.cons(Value::from_double(secs), res);
    vm.pop_temp_root();
    return pair;
  }, 1, 1));

  // What (define-library ...) and (import ...) compile to; see the
  // compiler. A failure in a library's body is on the fiber already, and
  // LibraryAbort only unwinds to here.
  def_global("%define-library", heap.make_subr("%define-library", [](VM &vm, uint32_t, Value *args) -> Value {
    try {
      define_library(vm, args[0]);
    } catch (const LibraryAbort &) {
    }
    return Value::unspecified();
  }, 1, 1));

  def_global("%import", heap.make_subr("%import", [](VM &vm, uint32_t, Value *args) -> Value {
    try {
      VM::Library &into = vm.current_library ? *vm.current_library : vm.top_level;
      for (Value s = args[0]; Heap::is_cons(s); s = Heap::cdr(s)) import_into(vm, into, Heap::car(s), "import");
    } catch (const LibraryAbort &) {
    }
    return Value::unspecified();
  }, 1, 1));

  // (library-exports '(scheme base)): the names a library exports, sorted,
  // loading it if it is not loaded. What a REPL asks of a library.
  def_global("library-exports", heap.make_subr("library-exports", [](VM &vm, uint32_t, Value *args) -> Value {
    std::vector<std::string> names;
    try {
      for (const auto &kv : find_library(vm, args[0], "library-exports").exports) names.push_back(kv.first);
    } catch (const LibraryAbort &) {
      return Value::unspecified();
    }
    std::sort(names.begin(), names.end());
    Rooted list(vm.heap, Value::nil());
    for (auto it = names.rbegin(); it != names.rend(); ++it)
      list = vm.heap.cons(Value::from_symbol_id(vm.intern(*it)), list);
    return list;
  }, 1, 1));

  def_global("load", heap.make_subr("load", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_string(args[0])) return Value::unspecified();
    std::string filename = std::string(args[0].as_ptr<ObjString>()->view());
    std::string code;
    if (!find_source(vm, filename, code)) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] load: cannot open file " + filename;
      }
      return Value::unspecified();
    }
    Reader reader(vm, code);
    Value last_res = Value::unspecified();
    while (true) {
      Value form = reader.read_form();
      if (form.is_eof()) break;
      Compiler compiler(vm);
      ObjClosure *closure = compiler.compile_top_level(form);
      last_res = vm.call_closure(closure, {});
      if (vm.current_fiber && vm.current_fiber->state == Fiber::State::Error) {
        return Value::unspecified();
      }
    }
    return last_res;
  }, 1, 1));

  // error now RAISES (an error-object) rather than directly killing the
  // fiber — the same mechanism (raise) that (guard ...) catches, so
  // every existing (error ...) call site in the codebase (assert, the
  // AOT/reader bootstrap snippets, ...) is transparently catchable now.
  // An uncaught error surfaces exactly as before: format_raised_value
  // produces the identical "[Scheme Error] reason irritant..." text,
  // and RaiseEscape derives from std::exception, so main.cpp's top-level
  // catch (and vx_wasm.cpp's) need no changes at all.
  //--- generators -------------------------------------------------------
  // A fiber driven by hand. See ObjGenerator for why this is not a future
  // with an extra argument.

  // (generator proc arg ...) — the arguments are passed to proc.
  //
  // They have to be passed HERE rather than by the caller writing
  // (generator (lambda () (apply proc args))), because `apply` calls a
  // closure from native code: a yield inside proc would then be crossing
  // a native frame and would die with "yielded mid-call". Closing over
  // LITERAL arguments works — (generator (lambda () (proc 1 2))) is
  // fine — but a proc whose arguments arrive as a list has no way to
  // spread them without apply. See MANUAL section 2.
  //
  // The frame is built exactly as OP_CALL builds one: the closure in slot
  // 0, its arguments after it, then locals out to max_locals.
  def_global("generator", heap.make_subr("generator", [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (!Heap::is_closure(args[0])) {
      generator_fault(vm, "generator: expected a procedure");
    }
    ObjClosure *closure = args[0].as_ptr<ObjClosure>();
    uint32_t nargs = argc - 1;
    if (closure->is_variadic ? (nargs < closure->arity) : (nargs != closure->arity)) {
      generator_fault(vm, "generator: procedure expects " +
                              std::to_string(closure->arity) +
                              (closure->is_variadic ? " or more" : "") +
                              " arguments, got " + std::to_string(nargs));
    }
    // Object first, fiber second — see make_generator. args[0] keeps the
    // closure rooted on the caller's stack across the allocation.
    // A variadic procedure's surplus arguments become its rest list, the
    // same as in OP_CALL. Built before the generator is allocated and
    // rooted across it, since consing can collect.
    Value rest_list = Value::nil();
    uint32_t fixed = closure->arity;
    if (closure->is_variadic) {
      vm.push_temp_root(&rest_list);
      for (uint32_t i = nargs; i > fixed; --i) {
        rest_list = vm.heap.cons(args[i], rest_list);
      }
      // The root is released AFTER the list is installed on the child's
      // stack, below -- not here. The comment above always said "rooted
      // across it", and releasing one line before make_generator left the
      // list reachable from nothing across that allocation. Under
      // --gc-stress it was collected every time, and the second `resume`
      // of a variadic generator read a freed cons.
    }

    Value gen_val = vm.heap.make_generator(nullptr);
    ObjGenerator *g = gen_val.as_ptr<ObjGenerator>();

    Fiber *child = new Fiber(__FILE__, __LINE__);
    child->owner = reinterpret_cast<Obj *>(g);   // blacken_obj marks it via g
    // Same dynamic binding as `future`: a generator created inside a
    // redirection writes there, and one that redirects itself does not
    // leak that to whoever resumes it.
    child->out_port = vm.effective_out_port();
    child->in_port = vm.effective_in_port();
    child->params = vm.effective_params();
    child->driven_by_generator = true;
    child->push(args[0]);                       // slot 0: the closure
    if (closure->is_variadic) {
      for (uint32_t i = 1; i <= fixed; ++i) child->push(args[i]);
      child->push(rest_list);
    } else {
      for (uint32_t i = 1; i < argc; ++i) child->push(args[i]);
    }
    if (closure->is_variadic) vm.pop_temp_root();   // rest_list, now installed
    child->stack.resize(std::max<size_t>(child->stack.size(), closure->max_locals),
                        Value::unspecified());
    child->frames.push_back({closure, closure->chunk->code.data(), 0});
    // NOT pushed to active_fibers, and that is the whole point: nothing
    // round-robins a generator. It makes progress only when resumed, so
    // a generator nobody resumes costs nothing but memory.
    g->fiber = child;
    return gen_val;
  }, 1, UINT32_MAX));

  // (resume g) / (resume g value) — run to the next yield and hand back
  // what it yielded. The optional value becomes the result of the (yield)
  // expression inside, which is the half that makes this a conversation
  // rather than a pump.
  def_global("resume", heap.make_subr("resume", [](VM &vm, uint32_t argc, Value *args) -> Value {
    if (!Heap::is_generator(args[0])) {
      generator_fault(vm, "resume: not a generator");
    }
    ObjGenerator *g = args[0].as_ptr<ObjGenerator>();
    if (g->done || !g->fiber) {
      generator_fault(vm, "resume: this generator has already finished");
    }
    // Self-resumption, directly or round a chain, would re-enter a fiber
    // already running further down the C++ stack — the same hazard
    // is_dispatching guards for futures, in the form this type can hit.
    if (g->running) {
      generator_fault(vm, "resume: this generator is already running");
    }

    g->fiber->resume_value = (argc > 1) ? args[1] : Value::unspecified();
    g->running = true;
    StepResult res;
    try {
      // Preemption is not a yield and must not be reported as one: the
      // wall-clock backstop can cut a long-running body off mid-flight,
      // and resume's contract is "to the next yield", so it keeps going.
      do {
        res = vm.step_fiber(*g->fiber);
      } while (res == StepResult::Preempted);
    } catch (...) {
      g->running = false;
      throw;
    }
    g->running = false;

    if (res == StepResult::Yielded) {
      // A generator is not in active_fibers, so nothing will ever settle
      // a future on its behalf or step it again. Blocking on one is a
      // hang, not a suspension, and saying so beats returning the stale
      // unspecified that `yielded` would hold.
      if (!g->fiber->awaited.is_nil()) {
        generator_fault(vm, "resume: this generator is waiting on a future, "
                            "which nothing will settle — a generator is driven "
                            "only by resume");
      }
      return g->fiber->yielded;
    }

    // Finished, one way or the other. The fiber is freed here rather than
    // left for the destructor: a long-lived generator that ran to
    // completion should not keep a whole stack alive.
    g->done = true;
    if (res == StepResult::Error) {
      g->is_error = true;
      std::string msg = g->fiber->error_message;
      delete g->fiber;
      g->fiber = nullptr;
      generator_fault(vm, msg);
    }
    g->result = g->fiber->result;
    delete g->fiber;
    g->fiber = nullptr;
    return g->result;
  }, 1, 2));

  // (in-generator?) — is the current fiber being driven by `resume`?
  //
  // The question a form like `at` needs, and one nothing else can answer:
  // yield outside a generator is legal (the scheduler resumes it with
  // unspecified), so the failure is silent rather than loud. A model
  // function called directly runs, yields, receives unspecified, and —
  // because arithmetic here does not type-check — returns a plausible
  // number. This is how a caller refuses that instead.
  def_global("in-generator?", heap.make_subr("in-generator?", [](VM &vm, uint32_t, Value *) -> Value {
    return (vm.current_fiber && vm.current_fiber->driven_by_generator)
               ? Value::boolean_true() : Value::boolean_false();
  }, 0, 0));

  def_global("generator?", heap.make_subr("generator?", [](VM &, uint32_t, Value *args) -> Value {
    return Heap::is_generator(args[0]) ? Value::boolean_true() : Value::boolean_false();
  }, 1, 1));

  // False once the thunk has returned. The idiom is to resume, use the
  // value, then ask — because the LAST resume returns the thunk's return
  // value, not a yielded one, and only this can tell them apart.
  def_global("generator-live?", heap.make_subr("generator-live?", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_generator(args[0])) {
      generator_fault(vm, "generator-live?: not a generator");
    }
    return args[0].as_ptr<ObjGenerator>()->done ? Value::boolean_false()
                                                : Value::boolean_true();
  }, 1, 1));

  def_global("error", heap.make_subr("error", [](VM &vm, uint32_t argc, Value *args) -> Value {
    std::vector<Value> irritants(args + 1, args + argc);
    Value err_obj = vm.heap.make_error_object(args[0], irritants);
    std::string msg = format_raised_value(vm, err_obj);
    vm.in_flight_raises.push_back(err_obj);
    throw RaiseEscape(msg);
  }, 1, UINT32_MAX));

  // (raise obj) — obj can be anything, not just an error-object (R7RS
  // permits (raise 'some-symbol), (raise 42), ...); error-object? is
  // what lets a guard clause tell the two apart. raise-continuable is
  // deliberately not implemented: it requires the handler's return value
  // to become raise-continuable's own return value, which is a
  // fundamentally different (non-escape) control shape than everything
  // else in this VM's exception handling — a real omission, not an
  // oversight, and one we're comfortable with per "no interest in Rx
  // compatibility for its own sake."
  def_global("raise", heap.make_subr("raise", [](VM &vm, uint32_t, Value *args) -> Value {
    std::string msg = format_raised_value(vm, args[0]);
    vm.in_flight_raises.push_back(args[0]);
    throw RaiseEscape(msg);
  }, 1, 1));

  def_global("error-object?", heap.make_subr("error-object?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(Heap::is_error_object(args[0]));
  }, 1, 1));

  def_global("error-object-message", heap.make_subr("error-object-message", [](VM &, uint32_t, Value *args) -> Value {
    if (!Heap::is_error_object(args[0])) return Value::boolean_false();
    return args[0].as_ptr<ObjVector>()->get(0);
  }, 1, 1));

  def_global("error-object-irritants", heap.make_subr("error-object-irritants", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!Heap::is_error_object(args[0])) return Value::nil();
    ObjVector *ov = args[0].as_ptr<ObjVector>();
    Value res = Value::nil();
    vm.push_temp_root(&res);
    for (uint32_t i = ov->size; i > 1; --i) res = vm.heap.cons(ov->get(i - 1), res);
    vm.pop_temp_root();
    return res;
  }, 1, 1));

  // The SYSTEM is vxs; `vx-scheme` is only the command-line binary's name.
  def_global("scheme-implementation-type", heap.make_subr("scheme-implementation-type", [](VM &vm, uint32_t, Value *) -> Value {
    return Value::from_symbol_id(vm.intern("vxs"));
  }, 0, 0));

  // R7RS: no argument or #t is success, #f is failure, an integer is the
  // status. #f used to exit 0, and so did anything else not a fixnum.
  def_global("exit", heap.make_subr("exit", [](VM &vm, uint32_t argc, Value *args) -> Value {
    int code = 0;
    if (argc > 0) {
      if (args[0].is_false()) code = 1;
      else if (args[0].is_int()) code = static_cast<int>(args[0].as_int());
      else if (args[0] != Value::boolean_true()) {
        vxs_fail(vm, "exit: expected #t, #f or an exact integer, got " + vm.format_value(args[0]));
        return Value::unspecified();
      }
    }
    std::exit(code);
  }, 0, 1));

  def_global("scheme-implementation-platform", heap.make_subr("scheme-implementation-platform", [](VM &vm, uint32_t, Value *) -> Value {
    return Value::from_symbol_id(vm.intern("native"));
  }, 0, 0));

  def_global("vxs-implementation-type", heap.make_subr("vxs-implementation-type", [](VM &vm, uint32_t, Value *) -> Value {
    return Value::from_symbol_id(vm.intern("vm"));
  }, 0, 0));

  def_global("defined?", heap.make_subr("defined?", [](VM &vm, uint32_t, Value *args) -> Value {
    if (!args[0].is_symbol() && !Heap::is_string(args[0])) return Value::boolean_false();
    std::string sym = args[0].is_symbol() ? vm.get_symbol_name(args[0].as_symbol_id()) : std::string(args[0].as_ptr<ObjString>()->view());
    return Value::from_bool(vm.globals.find(sym) != vm.globals.end());
  }, 1, 1));

  // Deliberately BROAD: it answers "can this be applied?", and vectors,
  // maps and keywords are all applicable in vxs. A second, narrower
  // definition (closures and subrs only) used to sit ~130 lines above this
  // one, dead — this override always won. Removed rather than reconciled,
  // because breadth is the answer callers want.
  //
  // The one place that must NOT use it is `force`, which needs "is this a
  // delayed computation?" — a different question, and the reason force
  // tests is_closure directly. See the comment there.
  def_global("procedure?", heap.make_subr("procedure?", [](VM &vm, uint32_t, Value *args) -> Value {
    return Value::from_bool(Heap::is_closure(args[0]) || Heap::is_subr(args[0]) || args[0].is_keyword() ||
                            Heap::is_map(args[0]) || Heap::is_vector(args[0]) || vm.is_applicable_record(args[0]));
  }, 1, 1));

  // THE definition of force — do not add a Scheme one to the prelude. One
  // used to exist as a bootstrap snippet earlier in this function, reading
  // (if (procedure? p) (p) p), and this def_global silently overrode it.
  // Keeping it that way is correct rather than merely conservative:
  // `procedure?` here is broad enough to include vectors, maps and
  // keywords, so the Scheme form calls anything callable instead of
  // returning it — (force (vector 1 2 3)) gives () rather than the vector.
  // is_closure is the right question. Locked down by layer 14.
  def_global("force", heap.make_subr("force", [](VM &vm, uint32_t, Value *args) -> Value {
    if (Heap::is_closure(args[0])) {
      return vm.call_closure(args[0].as_ptr<ObjClosure>(), {});
    }
    return args[0];
  }, 1, 1));

  def_global("promise?", heap.make_subr("promise?", [](VM &, uint32_t, Value *args) -> Value {
    return Value::from_bool(Heap::is_closure(args[0]));
  }, 1, 1));

  // Escape-only ("bounded") continuations. General re-entrant call/cc is
  // deliberately not supported (see vx_vm.h's ContinuationEscape comment
  // and ARCHITECTURE_ARC.md, Milestone 7) — the escape procedure below
  // may only be invoked to unwind outward, and only within the dynamic
  // extent of this call; invoking it later throws all the way to the
  // top level as an ordinary runtime error instead of resuming anything.
  auto subr_call_cc = [](VM &vm, uint32_t, Value *args) -> Value {
    Value proc = args[0];
    if (!Heap::is_closure(proc) && !Heap::is_subr(proc)) {
      if (vm.current_fiber) {
        vm.current_fiber->state = Fiber::State::Error;
        vm.current_fiber->error_message = "[VM Error] call/cc: not a procedure";
      }
      return Value::unspecified();
    }

    // A fresh ObjSubr per invocation; its own address is its identity
    // (see ContinuationEscape / VM::current_subr in vx_vm.h) — no
    // separate token bookkeeping needed.
    ObjSubr *escape = vm.heap.allocate<ObjSubr>(
        "continuation",
        [](VM &vm, uint32_t argc, Value *args) -> Value {
          throw ContinuationEscape(vm.current_subr, argc > 0 ? args[0] : Value::unspecified());
        },
        0, 1);
    Value escape_val = Value::from_ptr(escape);

    // A C++ exception unwinds the Scheme-level f.stack/f.frames' backing
    // vectors/deques (see call_closure's use of run_dispatch throughout
    // this file, and OP_TAIL_CALL and OP_CALL). C++ exception unwinding
    // only touches the *C++* call stack, not those — restore them
    // explicitly on the caught path so the OP_CALL that invoked this
    // very subr sees the same stack shape it would have on an ordinary
    // (non-escaping) return.
    Fiber *f = vm.current_fiber;
    size_t saved_stack_size = f ? f->stack.size() : 0;
    size_t saved_frames_size = f ? f->frames.size() : 0;
    size_t saved_winders_size = f ? f->winders.size() : 0;
    // See truncate_temp_roots: unwinding skips every pop_temp_root between
    // the throw and here, and each skipped one leaves the collector a
    // pointer to a dead stack local.
    size_t saved_temp_roots = vm.heap.temp_roots.size();
    size_t saved_temp_obj_roots = vm.heap.temp_obj_roots.size();

    try {
      if (Heap::is_closure(proc)) {
        return vm.call_closure(proc.as_ptr<ObjClosure>(), {escape_val});
      }
      return vm.call_subr(proc.as_ptr<ObjSubr>(), 1, &escape_val);
    } catch (ContinuationEscape &e) {
      if (e.target != static_cast<Obj *>(escape)) throw; // not ours — keep unwinding
      // Copy out of the caught exception object before touching anything
      // that can allocate: e.value lives in C++ exception-handling
      // storage, which mark_roots has no way to see. That was harmless
      // right up until run_pending_winders below started existing —
      // a winder's cleanup can call_closure, which can GC, and at that
      // point e.value (if it's a fresh, otherwise-unrooted heap object)
      // would be invisible to the collector. escape_value is an ordinary
      // local instead, protected the ordinary way.
      Value escape_value = e.value;
      // Truncate FIRST, then root the value being carried out: rooting it
      // before would push it above the dead entries and the truncation
      // would drop it again.
      vm.truncate_temp_roots(saved_temp_roots);
      vm.truncate_temp_obj_roots(saved_temp_obj_roots);
      vm.push_temp_root(&escape_value);
      if (f) {
        f->stack.resize(saved_stack_size);
        f->frames.resize(saved_frames_size);
        // The frames just discarded may have entered unwind-protect
        // extents whose cleanups are still pending on the winder list —
        // run them (innermost first) now that the fiber is coherent
        // again, before handing the escape value back. This is the
        // "finally fires on the way out" half of the design.
        vm.run_pending_winders(*f, saved_winders_size);
      }
      vm.pop_temp_root();
      return escape_value;
    }
  };
  def_global("call-with-current-continuation", heap.make_subr("call-with-current-continuation", subr_call_cc, 1, 1));
  def_global("call/cc", heap.make_subr("call/cc", subr_call_cc, 1, 1));

  // %guard — internal-only (reserved-name convention), the C++ half of
  // the `guard` compiler special form below. Not itself compiled inline
  // the way unwind-protect is: unlike a pending cleanup (a value on a
  // list, consulted by whichever catch site gets there first), guard
  // needs an actual C++ try/catch scoping its body, and try/catch is
  // inherently tied to C++ call-stack depth — there is no bytecode-level
  // trick that gives a specific instruction pointer its own catch
  // boundary without a nested C++ call. That means (yield) inside a
  // guard body is illegal, exactly like inside a call/cc thunk today —
  // not a new limitation, the same one, for the same underlying reason.
  auto subr_guard = [](VM &vm, uint32_t, Value *args) -> Value {
    Value handler = args[0]; // (lambda (var) (cond clause... (else (raise var))))
    Value thunk = args[1];   // (lambda () body...)

    Fiber *f = vm.current_fiber;
    size_t saved_stack_size = f ? f->stack.size() : 0;
    size_t saved_frames_size = f ? f->frames.size() : 0;
    size_t saved_winders_size = f ? f->winders.size() : 0;
    // See truncate_temp_roots: unwinding skips every pop_temp_root between
    // the throw and here, and each skipped one leaves the collector a
    // pointer to a dead stack local.
    size_t saved_temp_roots = vm.heap.temp_roots.size();
    size_t saved_temp_obj_roots = vm.heap.temp_obj_roots.size();

    try {
      if (Heap::is_closure(thunk)) {
        return vm.call_closure(thunk.as_ptr<ObjClosure>(), {});
      }
      return vm.call_subr(thunk.as_ptr<ObjSubr>(), 0, nullptr);
    } catch (RaiseEscape &) {
      // Whichever raise got us here pushed exactly one value; it's ours
      // to pop (see VM::in_flight_raises' comment on LIFO nesting).
      Value raised = vm.in_flight_raises.back();
      vm.in_flight_raises.pop_back();
      vm.push_temp_root(&raised);
      vm.truncate_temp_roots(saved_temp_roots);
      vm.truncate_temp_obj_roots(saved_temp_obj_roots);
      if (f) {
        f->stack.resize(saved_stack_size);
        f->frames.resize(saved_frames_size);
        vm.run_pending_winders(*f, saved_winders_size);
      }
      Value result;
      if (Heap::is_closure(handler)) {
        result = vm.call_closure(handler.as_ptr<ObjClosure>(), {raised});
      } else {
        result = vm.call_subr(handler.as_ptr<ObjSubr>(), 1, &raised);
      }
      vm.pop_temp_root();
      return result;
    }
  };
  def_global("%guard", heap.make_subr("%guard", subr_guard, 2, 2));

  // The prelude runs LAST, so it sees every primitive defined above.
  // Skipped entirely under --no-prelude, which leaves the bare kernel:
  // compiler special forms and C++ primitives, nothing else.
  if (prelude_enabled) {
    Reader r(*this, embedded_lib_source("prelude.scm"));
    while (true) {
      Value form = r.read_form();
      if (form.is_eof()) break;
      Compiler comp(*this);
      ObjClosure *cl = comp.compile_top_level(form);
      call_closure(cl, {});
    }
  }

  register_base_library(*this);

  // Sweep any temporary artifacts from bootstrap evaluation
  collect_garbage();
}

bool vxs_run_top_level(VM &vm, ObjClosure *closure, Value &result, std::string &err) {
  result = Value::unspecified();
  try {
    Fiber fiber(__FILE__, __LINE__);
    // Pinned for as long as this scope holds it: the loop below drives
    // the scheduler while `fiber` is Suspended, and nothing else roots
    // it then.
    VM::FiberPin pin(vm, fiber);
    fiber.push(Value::from_ptr(closure));
    size_t frame_slots = std::max<size_t>(1, closure->max_locals);
    fiber.stack.resize(frame_slots, Value::unspecified());
    fiber.frames.push_back({closure, closure->chunk->code.data(), 0});

    // UNBOUNDED: a top-level script that never terminates is the
    // program's bug, same as in any interpreter — not the VM's to cap.
    VM::StepResult res = vm.step_fiber(fiber);

    // A top-level form can suspend: on (yield), or on (touch) of a
    // future that has not settled yet. Drive the scheduler and resume,
    // which is the native embedder's counterpart to what
    // requestAnimationFrame does in the browser. Without this the form
    // is silently abandoned mid-expression and evaluates to nothing.
    while (res == VM::StepResult::Yielded &&
           fiber.state == Fiber::State::Suspended) {
      vm.step_all_active_fibers();
      // Blocked on a future that nothing left can settle: no fiber is
      // computing it and none is running to start. Report it rather
      // than spinning forever — a hang here is indistinguishable from
      // a slow program, and this is neither.
      if (Heap::is_future(fiber.awaited) && vm.active_fibers.empty()) {
        ObjFuture *awaited = fiber.awaited.as_ptr<ObjFuture>();
        // `external` is the difference between a deadlock and a slow
        // GPU: both look like "not completed, no fiber". Only the first
        // is a bug. (A native host has no event loop to settle an
        // external future, so one here really is terminal — but say so
        // in those terms rather than calling it a deadlock.)
        if (!awaited->is_completed && !awaited->fiber && awaited->external) {
          err = "[VM Error] touch: awaiting an external future, but this "
                "host has no event loop to settle it";
          return false;
        }
        if (!awaited->is_completed && !awaited->fiber) {
          err = "[VM Error] touch: awaiting a future that nothing "
                "can complete (deadlock)";
          return false;
        }
      }
      res = vm.step_fiber(fiber);
    }

    if (res == VM::StepResult::Error || fiber.state == Fiber::State::Error) {
      err = fiber.error_message.empty() ? "[VM Error] Execution error" : fiber.error_message;
      return false;
    }
    result = fiber.result;
    return true;
  } catch (const RaiseEscape &e) {
    // Already formatted (format_raised_value): "[Scheme Error] ..." for an
    // error object, "uncaught exception: ..." for any other raised value.
    err = e.what();
    return false;
  } catch (const std::exception &e) {
    err = std::string("[Error] ") + e.what();
    return false;
  }
}

} // namespace vxs

// libtommath, outside namespace vxs. See vx_tommath_unity.inc.
#include "vx_tommath_unity.inc"
