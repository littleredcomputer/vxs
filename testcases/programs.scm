;;----------------------------------------------------------------------
;; Programs, generated: what testcases/backends.scm hands to the
;; interpreter, the AOT compiler and the wasm build, to see whether they
;; print the same thing.
;;
;; A program is a generative function's value, like any case of
;; lib/vxs/prop.scm, so a failing one shrinks like any other: forms are deleted,
;; and every choice moves toward its simplest value. Choice 0 is always the
;; simplest production, a literal, so a shrunk expression is as near to
;; literals as the failure allows.
;;
;; Expressions are typed, so that most programs run to the end instead of
;; stopping at their first contract violation: a number where a number is
;; wanted, an exact integer where quotient wants one. Errors still happen
;; (a divisor of exact 0, (exact +inf.0)), and the back ends must agree on
;; those too.
;;
;; The literals come from lib/vxs/prop.scm's generators, so they lean toward
;; the edges: bignums, ratios, signed zeros, the infinities, NaN,
;; subnormals. That matters most for AOT, which rebuilds every constant
;; from C++ source, and for wasm, a 32-bit platform with its own libc.
;;
;; Left out on purpose: the transcendental functions (exp, log, sin, ...).
;; macOS's libm and emscripten's differ in the last place on a few percent
;; of arguments (tan on about 40%), so they would not agree, and the
;; comparison here is exact. Each host keeps its own libm (decided).
;; m31 elements have productions too, made by (m31 n), since an element
;; has no read syntax to quote.
;; The machine numbers (u32, i32, f32) have productions of their own,
;; their f32 literals drawn from every bit pattern there is, and a few
;; forms that mix types on purpose, which every back end must refuse
;; alike.
;; A quoted char may be any byte, which write and read agree on, but a
;; string stays printable ASCII: the wasm host takes a program as a C
;; string, which a NUL would end.
;;----------------------------------------------------------------------

(import (vxs prop) (vxs gen))

(define expression-depth 4)

;; Variables are named by how many are in scope, so a name never shadows
;; one in scope with a different type.
(define (fresh prefix env)
  (string->symbol (string-append prefix (number->string (length env)))))

;; The names in env usable as a value of type t. An exact integer will do
;; for a number.
(define (vars-of t env)
  (map car (filter (lambda (b) (or (eq? (cdr b) t) (and (eq? t 'num) (eq? (cdr b) 'int))))
                   env)))

;;--- literals ------------------------------------------------------------

;; ASCII, with the characters that need escaping or naming weighted up.
(define char-specials (list #\space #\newline #\tab #\" #\\ #\( #\) #\; #\# #\' #\| #\[ #\{))
(define-gen (chars)
  (if (= 0 (at :family (weighted 3 1)))
      (integer->char (at :code (integer-in 97 122)))   ; simplest is a letter
      (case (at :kind (weighted 1 1))
        ((0) (pick char-specials :special))
        (else (integer->char (at :code (integer-in 32 126)))))))
(define char (chars))

;; A char for quoting: usually one of the above, sometimes any byte at all.
(define-gen (any-chars)
  (if (= 0 (at :family (weighted 3 1)))
      (at :char char)
      (integer->char (at :byte (integer-in 0 255)))))
(define any-char (any-chars))

(define-gen (strings)
  (list->string (at :chars (list-of char 0 6))))
(define string-literal (strings))

(define symbol-literals '(a b foo x1 lambda if + - ... <=? ->x a.b set!))
(define keyword-literals '(:a :b :key :x1))

;; Machine numbers: a u32 or i32 from an integer leaning to the edges of
;; 32 bits, an f32 from any bit pattern (subnormals, infinities and NaN
;; included) or rounded from a flonum.
(define u32-bits (integer-between 0 4294967295))
(define f32-bits-view (bytes-view (make-bytes 4) :u32))
(define f32-float-view (bytes-view (view-bytes f32-bits-view) :f32))
(define (f32-of-bits b)
  (view-set! f32-bits-view 0 b)
  (f32 (view-ref f32-float-view 0)))
(define-gen (machine-literals t)
  (case t
    ((u32) (u32-wrap (at :bits u32-bits)))
    ((i32) (i32-wrap (at :bits u32-bits)))
    (else (if (= 0 (at :from (weighted 1 1)))
              (f32 (at :flonum flonum))
              (f32-of-bits (at :bits u32-bits))))))
(define-gen (machine-numbers)
  (at :number (machine-literals (pick '(u32 i32 f32) :type))))
(define machine-number (machine-numbers))

;; A datum, for quote: the constants AOT has to rebuild.
(define-gen (datums depth)
  (case (at :family (weighted 4 2 2 2 1 1 1 2 1 1 1 1))
    ((0) (at :number number))
    ((11) (at :machine machine-number))
    ((1) (at :string string-literal))
    ((2) (at :char any-char))
    ((3) (pick symbol-literals :symbol))
    ((4) (pick keyword-literals :keyword))
    ((5) (= 1 (at :bool (integer-in 0 1))))
    ((6) '())
    ((7) (if (> depth 0) (at :list (list-of (datums (- depth 1)) 0 4)) '()))
    ((8) (if (> depth 0) (list->vector (at :vector (list-of (datums (- depth 1)) 0 3))) '()))
    ((9) (if (> depth 0)
             (let ((m (map-copy {})))
               (for-each (lambda (kv) (map-set! m (car kv) (cadr kv)))
                         (at :map (list-of (tuple-of (list (one-of :a :b :c 1 2 "k")
                                                           (datums (- depth 1))))
                                           0 3)))
               m)
             '()))
    (else (if (> depth 0)
              (cons (at :car (datums (- depth 1))) (at :cdr (datums 0)))
              '()))))

;;--- expressions ---------------------------------------------------------
;; A production is (weight leaf? applicable? build): build makes the
;; expression from the environment and the depth left, with `at` for its
;; choices. A leaf is all that is allowed at depth 0.

(define (production w leaf? ok? build) (list w leaf? ok? build))
(define (always env) #t)
(define (sub address t env depth) (at address (expr t env depth)))

;; Choose one of the names in scope of type t.
(define (variable t)
  (production 3 #t (lambda (env) (pair? (vars-of t env)))
              (lambda (env d) (pick (vars-of t env) :var))))

;; (op a ...) for one of ops, each argument of type t. The arguments are
;; at :a, :b and :c, not 0, 1 and 2, which the shrinker would take for the
;; elements of a list and try deleting.
(define (operation w ops arity t)
  (production w #f always
              (lambda (env d)
                (cons (pick ops :op)
                      (let loop ((i 0))
                        (if (= i arity)
                            '()
                            (cons (sub (list-ref '(:a :b :c) i) t env d) (loop (+ i 1)))))))))

;; Binding and control, for any result type.
(define (control t)
  (list
   (production 2 #f always
               (lambda (env d) `(if ,(sub :test 'bool env d) ,(sub :then t env d) ,(sub :else t env d))))
   (production 2 #f always
               (lambda (env d)
                 (let* ((u (pick '(num int bool str u32 f32 m31) :bind-type))
                        (v (fresh "x" env)))
                   `(let ((,v ,(sub :init u env d))) ,(sub :body t (cons (cons v u) env) d)))))
   (production 1 #f always
               (lambda (env d)
                 (let ((v (fresh "x" env)))
                   `((lambda (,v) ,(sub :body t (cons (cons v 'num) env) d)) ,(sub :arg 'num env d)))))
   ;; An escape: the continuation is called before the + can happen.
   (production 1 #f always
               (lambda (env d)
                 `(call/cc (lambda (k) (+ 1 (k ,(sub :value t env d)))))))
   (production 1 #f always
               (lambda (env d)
                 `(guard (e (#t e)) (raise ,(sub :value t env d)))))
   (production 1 #f always
               (lambda (env d) `(touch (future ,(sub :value t env d)))))
   (production 1 #f always
               (lambda (env d)
                 `(vector-ref (vector ,(sub :a t env d) ,(sub :b t env d)) ,(at :index (integer-in 0 1)))))))

(define num-productions
  (append
   (list
    (production 4 #t always (lambda (env d) (at :value number)))
    (variable 'num)
    (production 2 #f always (lambda (env d) (sub :int 'int env d)))
    (operation 6 '(+ - * / min max) 2 'num)
    (operation 1 '(+ * min max) 3 'num)
    (operation 5 '(- / abs floor ceiling round truncate exact inexact square sqrt numerator denominator) 1 'num)
    (production 1 #f always (lambda (env d) `(expt ,(sub :base 'num env d) ,(at :power (integer-in -3 4)))))
    (operation 1 '(rationalize) 2 'num)
    (production 1 #f always (lambda (env d) `(string->number (number->string ,(sub :n 'num env d)))))
    (production 1 #f always (lambda (env d) `(apply ,(pick '(+ * max) :op) (list ,(sub :a 'num env d) ,(sub :b 'num env d)))))
    (production 2 #f always
                (lambda (env d)
                  (let ((t (pick '(u32 i32 f32) :from)))
                    `(,(pick '(f64 exact inexact) :op) ,(sub :x t env d)))))
    ;; A loop: n steps of an accumulator, with the step's own variables.
    (production 1 #f always
                (lambda (env d)
                  (let* ((i (fresh "i" env))
                         (acc (fresh "acc" env))
                         (n (at :n (integer-in 0 5)))
                         (init (sub :init 'num env d))
                         (step (sub :step 'num (cons (cons acc 'num) (cons (cons i 'int) env)) d)))
                    `(let loop ((,i 0) (,acc ,init))
                       (if (< ,i ,n) (loop (+ ,i 1) ,step) ,acc))))))
   (control 'num)))

(define int-productions
  (append
   (list
    (production 4 #t always (lambda (env d) (at :value integer)))
    (variable 'int)
    (operation 5 '(+ - *) 2 'int)
    (operation 3 '(quotient remainder modulo) 2 'int)
    (operation 1 '(gcd lcm) 2 'int)
    (operation 1 '(abs integer-length) 1 'int)
    (operation 2 '(bitwise-and bitwise-or bitwise-xor) 2 'int)
    (production 1 #f always (lambda (env d) `(ash ,(sub :n 'int env d) ,(at :shift (integer-in -70 70)))))
    (production 1 #f always (lambda (env d) `(expt ,(sub :base 'int env d) ,(at :power (integer-in 0 5)))))
    (production 1 #f always
                (lambda (env d) `(exact (,(pick '(floor ceiling round truncate) :op) ,(sub :x 'num env d)))))
    (production 1 #f always (lambda (env d) `(numerator (/ ,(sub :a 'int env d) ,(sub :b 'int env d)))))
    (production 1 #f always (lambda (env d) `(exact ,(sub :x 'm31 env d))))
    (production 1 #f always (lambda (env d) `(string-length ,(sub :s 'str env d))))
    (production 1 #f always
                (lambda (env d)
                  (let ((r (pick '(10 2 8 16) :radix)))
                    `(string->number (number->string ,(sub :n 'int env d) ,r) ,r))))
    (production 1 #f always
                (lambda (env d)
                  `(call-with-values (lambda () (exact-integer-sqrt (abs ,(sub :n 'int env d))))
                     (lambda (s r) (- s r))))))
   (control 'int)))

(define bool-productions
  (append
   (list
    (production 3 #t always (lambda (env d) (= 1 (at :value (integer-in 0 1)))))
    (variable 'bool)
    (operation 5 '(< <= = >= >) 2 'num)
    (operation 1 '(< <= = >= >) 3 'num)
    (operation 3 '(exact? inexact? integer? rational? real? nan? zero? positive? negative?
                   exact-integer? finite? infinite?) 1 'num)
    (operation 1 '(even? odd?) 1 'int)
    (production 3 #f always
                (lambda (env d)
                  (let ((t (pick '(u32 i32 f32) :type)))
                    `(,(pick '(< <= = >= > eqv?) :op) ,(sub :a t env d) ,(sub :b t env d)))))
    (production 1 #f always
                (lambda (env d)
                  `(,(pick '(nan? zero? negative? integer? exact? finite? f32? u32?) :op) ,(sub :x 'f32 env d))))
    (production 1 #f always (lambda (env d) `(= ,(sub :a 'm31 env d) ,(sub :b 'm31 env d))))
    (production 1 #f always (lambda (env d) `(,(pick '(zero? m31? number?) :op) ,(sub :x 'm31 env d))))
    (operation 2 '(eqv? equal?) 2 'num)
    (operation 1 '(equal?) 2 'data)
    (operation 1 '(not) 1 'bool)
    (operation 1 '(and or) 2 'bool))
   (control 'bool)))

(define str-productions
  (append
   (list
    (production 3 #t always (lambda (env d) (at :value string-literal)))
    (variable 'str)
    (operation 3 '(number->string) 1 'num)
    (production 1 #f always
                (lambda (env d) `(number->string ,(sub :n 'int env d) ,(pick '(10 2 8 16) :radix))))
    (operation 2 '(string-append) 2 'str)
    (production 1 #f always
                (lambda (env d) `(number->string ,(sub :n (pick '(u32 i32 f32) :type) env d))))
    (production 1 #f always
                (lambda (env d) `(number->string ,(sub :n 'u32 env d) ,(pick '(10 2 8 16) :radix))))
    (production 1 #f always (lambda (env d) `(symbol->string ',(pick symbol-literals :symbol)))))
   (control 'str)))

(define data-productions
  (append
   (list
    (production 4 #t always (lambda (env d) `(quote ,(at :datum (datums 3)))))
    (variable 'data)
    (production 2 #f always (lambda (env d) `(list ,(sub :a 'any env d) ,(sub :b 'any env d))))
    (production 1 #f always (lambda (env d) `(cons ,(sub :a 'any env d) ,(sub :b 'any env d))))
    (production 1 #f always (lambda (env d) `(vector ,(sub :a 'any env d) ,(sub :b 'any env d))))
    (production 1 #f always
                (lambda (env d)
                  (let ((v (fresh "x" env)))
                    `(map (lambda (,v) ,(sub :body 'num (cons (cons v 'num) env) d))
                          (list ,(sub :a 'num env d) ,(sub :b 'num env d)))))))
   (control 'data)))

;; u32 and i32: wrapping arithmetic, truncating division, the bitwise
;; family, and the ways in and out. i32 is u32's productions at i32.
(define (machine-int-productions t)
  (append
   (list
    (production 4 #t always (lambda (env d) (at :value (machine-literals t))))
    (variable t)
    (operation 5 '(+ - * min max) 2 t)
    (operation 1 '(+ *) 3 t)
    (operation 2 '(quotient remainder modulo /) 2 t)
    (operation 2 '(bitwise-and bitwise-or bitwise-xor) 2 t)
    (operation 1 '(bitwise-not abs square -) 1 t)
    (production 1 #f always
                (lambda (env d) `(arithmetic-shift ,(sub :n t env d) ,(at :shift (integer-in -31 31)))))
    (production 2 #f always
                (lambda (env d) `(,(if (eq? t 'u32) 'u32-wrap 'i32-wrap) ,(sub :n 'int env d))))
    ;; (u32 x) and (i32 x) across the machine types, in range but for the
    ;; most negative i32, whose abs is itself.
    (production 1 #f always
                (lambda (env d)
                  (if (eq? t 'u32)
                      `(u32 (abs (i32-wrap ,(sub :x 'int env d))))
                      `(i32 (quotient (u32-wrap ,(sub :x 'int env d)) 2u)))))
    ;; On purpose, a type that does not mix: every back end must refuse it
    ;; alike.
    (production 1 #f always (lambda (env d) `(+ ,(sub :a t env d) ,(sub :b 'int env d)))))
   (control t)))

;; f32: + - * / rounded to f32, the functions that are correctly rounded
;; on every host, and (f32 x) from any number. No transcendentals: each
;; host keeps its own libm.
(define f32-productions
  (append
   (list
    (production 4 #t always (lambda (env d) (at :value (machine-literals 'f32))))
    (variable 'f32)
    (operation 6 '(+ - * / min max) 2 'f32)
    (operation 1 '(+ *) 3 'f32)
    (operation 3 '(- / abs floor ceiling round truncate sqrt square) 1 'f32)
    (production 2 #f always
                (lambda (env d) `(f32 ,(sub :x (pick '(num int u32 i32) :from) env d)))))
   (control 'f32)))

;; m31: the field's + - * /, powers of any size, and the class of an
;; integer or of a ratio.
(define m31-productions
  (append
   (list
    (production 4 #t always (lambda (env d) `(m31 ,(at :value integer))))
    (variable 'm31)
    (operation 6 '(+ - *) 2 'm31)
    (operation 1 '(+ *) 3 'm31)
    (operation 2 '(/) 2 'm31)
    (operation 2 '(- / square) 1 'm31)
    (production 1 #f always (lambda (env d) `(expt ,(sub :base 'm31 env d) ,(sub :power 'int env d))))
    (production 2 #f always (lambda (env d) `(m31 ,(sub :n 'int env d))))
    (production 1 #f always (lambda (env d) `(m31 (/ ,(sub :n 'int env d) ,(sub :d 'int env d))))))
   (control 'm31)))

(define u32-productions (machine-int-productions 'u32))
(define i32-productions (machine-int-productions 'i32))

(define (productions t)
  (case t
    ((u32) u32-productions)
    ((i32) i32-productions)
    ((f32) f32-productions)
    ((m31) m31-productions)
    ((num) num-productions)
    ((int) int-productions)
    ((bool) bool-productions)
    ((str) str-productions)
    ((data) data-productions)))

;; Any type: numbers most often, since the tower is what changes most.
(define types '(num int bool str data u32 i32 f32 m31))
(define (any-type) (list-ref types (at :type (weighted 4 2 2 1 2 1 1 2 1))))

(define-gen (expr t env depth)
  (let* ((t (if (eq? t 'any) (any-type) t))
         (ps (filter (lambda (p) (and (or (> depth 0) (cadr p)) ((caddr p) env)))
                     (productions t)))
         (i (at :form (apply weighted (map car ps)))))
    ((cadddr (list-ref ps i)) env (- depth 1))))

;;--- programs ---------------------------------------------------------------

;; One top-level form, and the binding it adds, if any: (form . binding).
(define-gen (top-form env)
  (let ((t (any-type)))
    (if (= 0 (at :kind (weighted 3 1)))
        (cons `(begin (write ,(at :expr (expr t env expression-depth))) (newline)) #f)
        (let ((g (fresh "g" env)))
          (cons `(define ,g ,(at :expr (expr t env expression-depth))) (cons g t))))))

;; A program: a list of top-level forms, each able to use what the ones
;; before it defined. Its forms are addressed 0, 1, ..., with their number
;; at :length, so the shrinker can delete them.
(define-gen (programs)
  (let ((n (at :length (integer-in 1 6))))
    (let loop ((i 0) (env '()) (forms '()))
      (if (= i n)
          (reverse forms)
          (let ((f (at i (top-form env))))
            (loop (+ i 1)
                  (if (cdr f) (cons (cdr f) env) env)
                  (cons (car f) forms)))))))
(define program (programs))
