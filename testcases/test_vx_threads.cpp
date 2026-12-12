// Several VMs, one per thread, all running at once. Each VM makes many
// fibers (top-level forms, futures, generators) and collects garbage, so
// the fiber registry sees concurrent births and deaths. Build it with
// -fsanitize=thread (`make tsan`) to see a data race directly.
#include "../src/vx_value.h"
#include "../src/vx_heap.h"
#include "../src/vx_vm.h"
#include "../src/vx_reader.h"
#include "../src/vx_compiler.h"
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

using namespace vxs;

namespace {

// Futures that yield, each summing a generator's values: three kinds of
// fiber per round, and enough allocation to collect many times.
const char *PROGRAM = R"(
(define (count-to n)
  (generator (lambda ()
    (let loop ((i 0))
      (if (< i n) (begin (yield i) (loop (+ i 1))) 'done)))))
(define (gen-sum n)
  (let ((g (count-to n)))
    (let loop ((acc 0))
      (let ((v (resume g)))
        (if (number? v) (loop (+ acc v)) acc)))))
(define (fan k)
  (let loop ((i 0) (fs '()))
    (if (< i k)
        (loop (+ i 1) (cons (let ((n i)) (future (yield) (gen-sum n))) fs))
        (apply + (map (lambda (f) (touch f)) fs)))))
(let loop ((round 0) (acc 0))
  (if (< round 300) (loop (+ round 1) (+ acc (fan 20))) acc))
)";

// The sum of n*(n-1)/2 for n below 20 is C(20, 3) = 1140, so 300 rounds give 342000.
const char *EXPECTED = "342000";

// Evaluates each top-level form and drives the scheduler while one waits,
// as eval_string in main.cpp does.
bool eval(VM &vm, const std::string &code, std::string &out) {
  try {
    Reader reader(vm, code);
    Value last = Value::unspecified();
    while (true) {
      Value form = reader.read_form();
      if (form.is_eof()) break;
      Compiler compiler(vm);
      ObjClosure *closure = compiler.compile_top_level(form);
      Fiber fiber(__FILE__, __LINE__);
      VM::FiberPin pin(vm, fiber);
      fiber.push(Value::from_ptr(closure));
      fiber.stack.resize(std::max<size_t>(1, closure->max_locals), Value::unspecified());
      fiber.frames.push_back({closure, closure->chunk->code.data(), 0});
      VM::StepResult res = vm.step_fiber(fiber);
      while (res == VM::StepResult::Yielded && fiber.state == Fiber::State::Suspended) {
        vm.step_all_active_fibers();
        res = vm.step_fiber(fiber);
      }
      if (res == VM::StepResult::Error || fiber.state == Fiber::State::Error) {
        out = fiber.error_message;
        return false;
      }
      last = fiber.result;
    }
    out = vm.format_value(last);
    return true;
  } catch (const std::exception &e) {
    out = e.what();
    return false;
  }
}

}  // namespace

int main() {
  std::printf("=== RUNNING SEVERAL VMS ON SEVERAL THREADS ===\n");
  const int threads = 4;
  const int vms_per_thread = 3;
  std::atomic<int> failures{0};
  std::vector<std::thread> pool;
  for (int t = 0; t < threads; ++t) {
    pool.emplace_back([&failures, t] {
      // One VM after another on each thread, so the registry also sees a
      // VM's fibers die before the next VM's are born.
      for (int k = 0; k < vms_per_thread; ++k) {
        VM vm;
        std::string out;
        if (!eval(vm, PROGRAM, out) || out != EXPECTED) {
          std::fprintf(stderr, "  [FAIL] thread %d, VM %d: %s\n", t, k, out.c_str());
          ++failures;
        }
      }
    });
  }
  for (auto &th : pool) th.join();
  if (failures != 0) return 1;
  std::printf("  [PASS] %d threads x %d VMs gave %s each\n", threads, vms_per_thread, EXPECTED);
  return 0;
}
