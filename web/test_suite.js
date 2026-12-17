// test_suite.js: In-browser & Node.js Comprehensive Scheme Unit Test Matrix

const TEST_DEFINITIONS = [
  // 1. Primitive Arithmetic & Types
  { id: 'math-add', name: 'N-ary Addition', code: '(+ 1 2 3 4 5)', expectOk: true, expectResult: '15' },
  { id: 'math-sub', name: 'N-ary Subtraction', code: '(- 100 25 15)', expectOk: true, expectResult: '60' },
  { id: 'math-neg', name: 'Unary Negation', code: '(- 42)', expectOk: true, expectResult: '-42' },
  { id: 'math-mul', name: 'N-ary Multiplication', code: '(* 2 3 4 5)', expectOk: true, expectResult: '120' },
  { id: 'math-div', name: 'Exact Division', code: '(/ 100 4 5)', expectOk: true, expectResult: '5' },
  { id: 'math-div-ratio', name: 'Exact Rational Division', code: '(/ 6 4)', expectOk: true, expectResult: '3/2' },
  { id: 'math-div-float', name: 'Float Division', code: '(/ 5.0 2)', expectOk: true, expectResult: '2.5' },
  { id: 'math-rem', name: 'Integer Remainder', code: '(remainder 17 5)', expectOk: true, expectResult: '2' },
  { id: 'math-mod', name: 'Modulo Operation', code: '(modulo -17 5)', expectOk: true, expectResult: '3' },
  { id: 'math-abs', name: 'Absolute Value', code: '(abs -42)', expectOk: true, expectResult: '42' },
  { id: 'math-sqrt', name: 'Square Root', code: '(sqrt 16.0)', expectOk: true, expectResult: '4.0' },

  // 2. Comparisons & Predicates
  { id: 'pred-eq', name: 'Numeric Equality', code: '(= (+ 2 2) 4)', expectOk: true, expectResult: '#t' },
  { id: 'pred-lt', name: 'Less Than', code: '(< 10 20)', expectOk: true, expectResult: '#t' },
  { id: 'pred-gt', name: 'Greater Than', code: '(> 10 20)', expectOk: true, expectResult: '#f' },
  { id: 'pred-null', name: 'Null Predicate', code: '(null? \'())', expectOk: true, expectResult: '#t' },
  { id: 'pred-null-neg', name: 'Null Predicate (non-null)', code: '(null? \'(1 2))', expectOk: true, expectResult: '#f' },
  { id: 'pred-pair', name: 'Pair Predicate', code: '(pair? \'(1 . 2))', expectOk: true, expectResult: '#t' },
  { id: 'pred-not', name: 'Logical Not', code: '(not #f)', expectOk: true, expectResult: '#t' },

  // 3. List Operations
  { id: 'list-construct', name: 'List Construction', code: '(list 1 2 3 4)', expectOk: true, expectResult: '(1 2 3 4)' },
  { id: 'list-length', name: 'List Length', code: '(length \'(a b c d e))', expectOk: true, expectResult: '5' },
  { id: 'list-reverse', name: 'List Reverse', code: '(reverse \'(1 2 3 4))', expectOk: true, expectResult: '(4 3 2 1)' },
  { id: 'list-append', name: 'List Append', code: '(append \'(1 2) \'(3 4) \'(5))', expectOk: true, expectResult: '(1 2 3 4 5)' },
  { id: 'list-cadr', name: 'cadr / caddr accessors', code: '(caddr \'(10 20 30 40))', expectOk: true, expectResult: '30' },

  // 4. Higher-Order Functions & Closures
  { id: 'fn-map', name: 'Higher-Order map', code: '(map (lambda (x) (* x 2)) \'(1 2 3 4))', expectOk: true, expectResult: '(2 4 6 8)' },
  { id: 'fn-apply', name: 'Higher-Order apply', code: '(apply + \'(10 20 30 40))', expectOk: true, expectResult: '100' },
  { id: 'fn-curry', name: 'Lexical Upvalue Capture', code: '(define (make-adder x) (lambda (y) (+ x y))) ((make-adder 10) 32)', expectOk: true, expectResult: '42' },
  { id: 'fn-fact', name: 'Recursive Factorial', code: '(define (fact n) (if (<= n 1) 1 (* n (fact (- n 1))))) (fact 6)', expectOk: true, expectResult: '720' },

  // 5. Special Forms & Macros
  { id: 'form-named-let', name: 'Named Let Tail Recursion', code: '(let loop ((i 0) (sum 0)) (if (> i 10) sum (loop (+ i 1) (+ sum i))))', expectOk: true, expectResult: '55' },
  // A generated tape: let* of 2,000 bindings. Compiled as nested lets, this
  // was 2,000 levels of C++ recursion and overflowed the 64 KB wasm stack.
  { id: 'form-long-let-star', name: 'let* of 2,000 Bindings', code: '(defmacro (long-let* n) (let ((v (lambda (i) (string->symbol (string-append "v" (number->string i)))))) (let loop ((i 1) (bs (list (list (v 0) 0)))) (if (> i n) `(let* ,(reverse bs) ,(v n)) (loop (+ i 1) (cons (list (v i) `(+ ,(v (- i 1)) 1)) bs)))))) (long-let* 2000)', expectOk: true, expectResult: '2000' },
  { id: 'form-let-star', name: 'Sequential let*', code: '(let* ((x 10) (y (+ x 5)) (z (* y 2))) z)', expectOk: true, expectResult: '30' },
  { id: 'form-do', name: 'Do Iteration Macro', code: '(do ((i 0 (+ i 1)) (acc 0 (+ acc i))) ((= i 5) acc))', expectOk: true, expectResult: '10' },
  { id: 'form-cond', name: 'Cond Multi-Branch', code: '(cond ((= 1 2) \'no) ((= 2 2) \'yes) (else \'other))', expectOk: true, expectResult: 'yes' },
  { id: 'form-when', name: 'When Macro', code: '(when (= (+ 2 2) 4) 999)', expectOk: true, expectResult: '999' },
  { id: 'form-and-or', name: 'Short-Circuit And/Or', code: '(and #t (= 2 2) (or #f 77))', expectOk: true, expectResult: '77' },

  // 6. First-Class Futures & Fiber Concurrency
  { id: 'fut-touch', name: 'Future & Touch', code: '(touch (future (* 6 7)))', expectOk: true, expectResult: '42' },
  { id: 'fut-multi', name: 'Concurrent Futures Sync', code: '(define f1 (future (+ 10 20))) (define f2 (future (+ 30 40))) (+ (touch f1) (touch f2))', expectOk: true, expectResult: '100' },
  { id: 'fut-coop-fiber', name: 'Cooperative Fiber Yielding', code: '(define bg 0) (future (begin (set! bg 1) (yield) (set! bg 2))) (run-fibers) bg', expectOk: true, expectResult: '2' },

  // 7. Modern Collections, Keywords & Maps
  { id: 'kw-literal', name: 'Keyword Literal & Predicate', code: '(and (keyword? :foo) (not (symbol? :foo)))', expectOk: true, expectResult: '#t' },
  { id: 'kw-conv', name: 'Keyword to String & Back', code: '(string->keyword (keyword->string :webgpu))', expectOk: true, expectResult: ':webgpu' },
  { id: 'vec-literal', name: 'Vector Literal [ ... ]', code: '[1 2 (+ 10 20)]', expectOk: true, expectResult: '[1 2 30]' },
  { id: 'vec-ref-len', name: 'Vector Ref & Length', code: '(let ((v [10 20 30 40])) (+ (vector-ref v 2) (vector-length v)))', expectOk: true, expectResult: '34' },
  { id: 'vec-as-proc', name: 'Vector As Procedure', code: '([100 200 300] 1)', expectOk: true, expectResult: '200' },
  { id: 'map-literal', name: 'Map Literal { ... }', code: '(map-ref {:x 100 :y 200} :y)', expectOk: true, expectResult: '200' },
  { id: 'map-as-proc', name: 'Map As Procedure', code: '({:format :rgba8unorm :usage :storage} :format)', expectOk: true, expectResult: ':rgba8unorm' },
  { id: 'kw-as-proc', name: 'Keyword As Procedure', code: '(:pipeline {:pipeline :compute-pass})', expectOk: true, expectResult: ':compute-pass' },
  { id: 'poly-get', name: 'Polymorphic get', code: '(list (get [10 20 30] 2) (get {:a 42} :a) (get \'(x y z) 1))', expectOk: true, expectResult: '(30 42 y)' },
  { id: 'bracket-let', name: 'Bracketed let [x 10 y 20]', code: '(let [x 10 y 20] (+ x y))', expectOk: true, expectResult: '30' },
  { id: 'bracket-let-star', name: 'Bracketed let* [a 10 b (* a 2)]', code: '(let* [a 10 b (* a 2) c (+ a b)] c)', expectOk: true, expectResult: '30' },
  { id: 'bracket-named-let', name: 'Bracketed Named let [i 0 acc 0]', code: '(let loop [i 0 acc 0] (if (= i 5) acc (loop (+ i 1) (+ acc i))))', expectOk: true, expectResult: '10' },
  { id: 'bracket-do', name: 'Bracketed do [i 0 (+ i 1)]', code: '(do [i 0 (+ i 1) acc 0 (+ acc i)] ((= i 5) acc))', expectOk: true, expectResult: '10' },

  // 8. Metaprogramming & Macros
  { id: 'macro-infix', name: 'Procedural defmacro (infix)', code: '(defmacro (infix a op b) `(,op ,a ,b)) (infix 10 * 4)', expectOk: true, expectResult: '40' },
  { id: 'macro-auto-gensym', name: 'Auto-Gensym (sym# hygiene)', code: '(defmacro (swap! a b) `(let [tmp# ,a] (set! ,a ,b) (set! ,b tmp#))) (define u 100) (define v 200) (swap! u v) [u v]', expectOk: true, expectResult: '[200 100]' },
  { id: 'macro-variadic-splice', name: 'Variadic Macro & Unquote-Splicing', code: '(defmacro (sum-all . nums) `(+ ,@nums)) (sum-all 10 20 30 40)', expectOk: true, expectResult: '100' },
  { id: 'macro-expand', name: 'Macro Introspection (macroexpand)', code: '(defmacro (inc x) `(+ ,x 1)) (macroexpand \'(inc 41))', expectOk: true, expectResult: '(+ 41 1)' },

  // 9. Negative & Error-Catching Tests
  { id: 'err-unbound', name: 'Catch Unbound Variable Error', code: 'nonexistent-identifier-12345', expectOk: false, errorContains: 'Unbound global variable' },
  { id: 'err-argc-mismatch', name: 'Catch Closure Arity Mismatch', code: '((lambda (x) x) 1 2 3)', expectOk: false, errorContains: 'Closure call: expected 1 args' },
  { id: 'err-non-procedure', name: 'Catch Non-Procedure Call', code: '(42 1 2)', expectOk: false, errorContains: 'Attempted to call non-procedure' },
  { id: 'err-touch-non-future', name: 'Catch Touch on Non-Future', code: '(touch "not-a-future")', expectOk: false, errorContains: 'touch: expected a future' },
  { id: 'err-car-non-pair', name: 'Catch car Contract Violation', code: '(car 42)', expectOk: false, errorContains: 'car: contract violation, expected pair' },
  { id: 'err-cdr-non-pair', name: 'Catch cdr Contract Violation', code: '(cdr \'())', expectOk: false, errorContains: 'cdr: contract violation, expected pair' },
  { id: 'err-set-car-non-pair', name: 'Catch set-car! Contract Violation', code: '(set-car! 42 10)', expectOk: false, errorContains: 'set-car!: contract violation, expected pair' },

  // 10. Reader faults.
  //
  // These used to be the quietest failures in the system. An unclosed
  // form was not an error at all: read_list stopped at end of input and
  // returned the elements it had, so a file missing one ')' still loaded
  // and still ran, with one expression nested a level deeper than it was
  // written. An unterminated string swallowed the rest of the file the
  // same way. And a STRAY ')' was worse than quiet — read_atom stopped at
  // it without consuming it, so the top-level loop read a zero-length
  // token forever: measured at 53 seconds of allocation before
  // std::bad_alloc, after which the VM could not evaluate anything again.
  //
  // Each one is checked for its POSITION as well as its message, because
  // the position is the entire benefit. "Something is unbalanced" you can
  // get by counting; which paren, on which line, you cannot.
  { id: 'read-unclosed-paren', name: 'Reader: unclosed list is reported', code: '(define (g y) (+ y 1)', expectOk: false, errorContains: "line 1, column 1: '(' is never closed" },
  // When several forms are open at end of input, the INNERMOST one is
  // reported, because that is where the recursion notices. It is also the
  // more useful of the two: one missing ')' in a long definition leaves
  // the enclosing (define ...) open too, and being told about the inner
  // (let ...) narrows the search far more than being told about the whole
  // definition you already knew you were inside.
  { id: 'read-unclosed-nested', name: 'Reader: reports the innermost unclosed form', code: '(a\n  (b\n    (c 1 2)', expectOk: false, errorContains: 'line 2, column 3' },
  { id: 'read-stray-paren', name: 'Reader: stray close paren does not hang', code: '(+ 1 2))', expectOk: false, errorContains: "line 1, column 8: unexpected ')'" },
  { id: 'read-stray-bracket', name: 'Reader: stray close bracket does not hang', code: '(+ 1 2)]', expectOk: false, errorContains: "unexpected ']'" },
  { id: 'read-unclosed-string', name: 'Reader: unterminated string is reported', code: '(define s "hello\n(define (g) 1)', expectOk: false, errorContains: 'line 1, column 11: string is never closed' },
  { id: 'read-unclosed-bracket', name: 'Reader: unclosed bracket vector is reported', code: '(define v [1 2 3', expectOk: false, errorContains: "'[' is never closed" },
  { id: 'read-unclosed-vector', name: 'Reader: unclosed literal vector is reported', code: "(define v '#(1 2 3", expectOk: false, errorContains: "'#(' is never closed" },

  // The other half of the contract: a reader that reports faults must not
  // invent them. #\( and #\) are ordinary character literals and a naive
  // balance check calls both of them broken — which would be a worse bug
  // than the one being fixed, since it rejects correct programs.
  { id: 'read-char-open-paren', name: 'Reader: #\\( is a character, not an open paren', code: '(char->integer #\\()', expectOk: true, expectResult: '40' },
  { id: 'read-char-close-paren', name: 'Reader: #\\) is a character, not a close paren', code: '(char->integer #\\))', expectOk: true, expectResult: '41' },
  { id: 'read-parens-in-string', name: 'Reader: parens inside a string are text', code: '(string-length "a ) b ( c")', expectOk: true, expectResult: '9' },
  { id: 'read-parens-in-comment', name: 'Reader: parens inside a comment are text', code: '; ) ) ( (\n(+ 20 22)', expectOk: true, expectResult: '42' },

  // And the session survives. This is the property that matters most for
  // live editing: a typo must cost you the form, not the interpreter.
  { id: 'read-vm-survives', name: 'Reader: a fault leaves the VM usable', code: '(+ 20 22)', expectOk: true, expectResult: '42' }
];

async function runTestSuite(evalJsonFn, clearFibersFn) {
  const results = [];
  let passedCount = 0;

  for (const test of TEST_DEFINITIONS) {
    if (clearFibersFn) clearFibersFn();
    const startTime = performance.now();
    let resObj;

    try {
      const rawJson = evalJsonFn(test.code);
      resObj = JSON.parse(rawJson);
    } catch (e) {
      resObj = { ok: false, error: e.message, error_type: 'parse_or_js_error' };
    }

    const elapsedMs = (performance.now() - startTime).toFixed(2);
    let passed = false;
    let failureReason = '';

    if (test.expectOk) {
      if (!resObj.ok) {
        failureReason = `Expected success, got error: ${resObj.error}`;
      } else if (test.expectResult !== undefined && resObj.result !== test.expectResult) {
        failureReason = `Expected result "${test.expectResult}", got "${resObj.result}"`;
      } else {
        passed = true;
      }
    } else {
      // Expecting failure / error
      if (resObj.ok) {
        failureReason = `Expected error, but evaluated successfully to "${resObj.result}"`;
      } else if (test.errorContains && !resObj.error.includes(test.errorContains)) {
        failureReason = `Expected error containing "${test.errorContains}", got "${resObj.error}"`;
      } else {
        passed = true;
      }
    }

    if (passed) passedCount++;

    results.push({
      id: test.id,
      name: test.name,
      code: test.code,
      passed,
      failureReason,
      resObj,
      elapsedMs
    });
  }

  return {
    total: TEST_DEFINITIONS.length,
    passed: passedCount,
    failed: TEST_DEFINITIONS.length - passedCount,
    results
  };
}

if (typeof module !== 'undefined' && module.exports) {
  module.exports = { TEST_DEFINITIONS, runTestSuite };
}
