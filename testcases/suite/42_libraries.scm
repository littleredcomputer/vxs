;;----------------------------------------------------------------------
;; Layer 42: libraries (R7RS define-library and import)
;;
;; (define-library (name ...) declaration ...)
;;     export, import, begin, include, include-library-declarations,
;;     cond-expand
;; (import set ...)       at top level; set is a library name, or
;;                        (only set id ...), (except set id ...),
;;                        (prefix set p), (rename set (a b) ...)
;; (@ (lib) id)           what lib exports as id
;; (@@ (lib) id)          lib's own id, exported or not
;;
;; A library sees only what it imports. (vxs base) is every built-in;
;; (scheme base) and the rest are R7RS's names for them. The fixtures
;; are in testcases/lib/test/.
;;
;; Every top-level import here is prefixed (t:, etc.), because the top
;; level's imports outlast this file, and the layers after it must see
;; the built-ins they expect.
;;----------------------------------------------------------------------

(test-suite "42_libraries: define-library, import, @ and @@")

(define (fails? thunk)
  (let ((f (future (thunk))))
    (run-fibers)
    (error-object? (touch/or-error f))))

(define (message-of thunk)
  (let ((f (future (thunk))))
    (run-fibers)
    (let ((e (touch/or-error f)))
      (if (error-object? e) (error-object-message e) 'no-error))))

;; --- a library of its own: its + is not the built-in -----------------------
(define-library (t generic)
  (export + double (rename helper public-helper) twice kind)
  (import (except (vxs base) +))
  (begin
    (define (helper x) (list 'helped x))
    (define (+ . xs) (cons 'plus xs))
    (define (double x) (+ x x))
    (define (kind x) (if (number? x) 'number 'other))
    ;; A macro's expansion is compiled where it is used; @@ reaches the
    ;; helper from there.
    (defmacro (twice e) `(list ,e ((@@ (t generic) helper) ,e)))))

(assert-equal "defining a library leaves the top level as it was" 3 (+ 1 2))
(import (prefix (t generic) t:))
(assert-equal "an imported + is the library's" '(plus 1 2) (t:+ 1 2))
(assert-equal "inside the library, + is its own" '(plus 3 3) (t:double 3))
(assert-equal "export with rename" '(helped 4) (t:public-helper 4))
(assert-equal "an exported macro, reaching a private helper by @@" '(5 (helped 5)) (t:twice 5))
(assert-equal "@ names an export" 'other ((@ (t generic) kind) 'a))
(assert-equal "@@ names a private binding" '(helped 6) ((@@ (t generic) helper) 6))
(assert-equal "the built-in + is untouched" 3 (+ 1 2))

;; --- import sets ------------------------------------------------------------
(define-library (t sets)
  (export a b c)
  (import (vxs base))
  (begin (define a 'a) (define b 'b) (define c 'c)))
(import (rename (only (t sets) a b) (a sets-a)) (prefix (except (t sets) a b) sets-))
(assert-equal "only, then rename; except, then prefix" '(a b c) (list sets-a b sets-c))
(assert-true "only and except refuse a name the set does not have"
             (and (fails? (lambda () (import (only (t sets) zzz))))
                  (fails? (lambda () (import (except (t sets) zzz))))))

;; --- a library sees only what it imports -----------------------------------
(define-library (t bare)
  (export f)
  (begin (define (f x) (car x))))
(import (prefix (t bare) bare:))
(assert-true "with no import, car is the library's own, and unbound" (fails? (lambda () (bare:f '(1)))))

(define-library (t r7)
  (export hyp)
  (import (scheme base) (scheme inexact))
  (begin (define (hyp a b) (sqrt (+ (* a a) (* b b))))))
(import (prefix (t r7) r7:))
(assert-equal "(scheme base) and (scheme inexact)" 5 (r7:hyp 3 4))

;; The prelude's macros and the compiler's own expansions name the
;; built-ins they call, so they work in a library that imported nothing
;; but them.
(define-library (t strict)
  (export run)
  (import (only (vxs base) define-record-type case-lambda parameterize make-parameter assert list * +))
  (begin
    (define-record-type pt (make-pt x) pt? (x pt-x))
    (define f (case-lambda ((a) a) ((a b) (* a b))))
    (define p (make-parameter 1))
    (define (run)
      (assert (pt? (make-pt 1)))
      (list (pt-x (make-pt 3)) (f 2) (f 2 3)
            (parameterize ((p 5)) (+ (p) 1))
            (case 2 ((1 2) 'low) (else 'high))
            `(q ,(f 7) ,(f 8 1))
            [(f 1)]))))
(import (prefix (t strict) strict:))
(assert-equal "records, case-lambda, parameterize, assert, case, quasiquote, [..]"
              '(3 2 6 6 low (q 7 8) [1]) (strict:run))

;; --- libraries in files -----------------------------------------------------
(import (prefix (test alpha) alpha:) (prefix (test beta) beta:))
(assert-equal "a library from its file, with include and imports" '(2 3) (alpha:alpha-twice 1))
(assert-equal "cond-expand: and, library, not" 'chosen alpha:expanded)
(assert-true "a library loads once: alpha's beta is the suite's beta"
             (eq? alpha:beta-stamp beta:stamp))
(assert-equal "a re-exported import keeps its binding" '(beta) alpha:beta-stamp)

;; --- what is refused ---------------------------------------------------------
(define (refused label thunk)
  (assert-true label (fails? thunk)))
(refused "a library with no file" (lambda () (import (test no-such-library))))
(refused "a file that defines another library" (lambda () (import (test misnamed))))
(refused "libraries that import each other" (lambda () (import (test cycle-a))))
(refused "an export never defined"
         (lambda () (define-library (t e1) (export nope) (import (vxs base)) (begin (define yes 1)))))
(refused "an unknown declaration" (lambda () (define-library (t e2) (exports x))))
(refused "a name that is not a list of symbols and integers"
         (lambda () (define-library (t "e3") (export))))
(refused "defining an imported name"
         (lambda () (define-library (t e4) (export) (import (scheme base)) (begin (define car 1)))))
(refused "set! on an imported name"
         (lambda () (define-library (t e5) (export) (import (scheme base)) (begin (set! car 1)))))
(refused "one name imported with two bindings"
         (lambda () (define-library (t e6) (export) (import (only (t sets) a) (rename (only (t sets) b) (b a))))))
;; @ is resolved when its form compiles, so these compile in a library body.
(refused "@ of a library not loaded"
         (lambda () (define-library (t e9) (export) (begin (@ (t never-loaded) x)))))
(refused "@ of a name not exported"
         (lambda () (define-library (t e10) (export) (begin (@ (t generic) helper)))))
(assert-true "a failed library is not left half-defined"
             (begin (fails? (lambda () (define-library (t e7) (export x) (begin (define x 1) (car '())))))
                    (fails? (lambda () (import (t e7))))))
(assert-equal "the message names the library and the name"
              "define-library: (t e8) exports nope, which it neither defines nor imports"
              (message-of (lambda () (define-library (t e8) (export nope)))))

;; --- the top level, and defining a library again ---------------------------
(define-library (t live) (export v value-of) (import (vxs base)) (begin (define v 1) (define (value-of) v)))
(import (prefix (t live) live:))
(define (read-live) (list live:v (live:value-of)))
(assert-equal "before" '(1 1) (read-live))
(define-library (t live) (export v value-of) (import (vxs base)) (begin (define v 2) (define (value-of) (* 10 v))))
(assert-equal "defining a library again updates what imported it" '(2 20) (read-live))

(import (only (t sets) c))
(define c 'mine)
(assert-equal "a top-level definition replaces a top-level import" 'mine c)

(assert-equal "library-exports: what a library gives, sorted" '(display write)
              (library-exports '(scheme write)))
(assert-equal "and for a library of one's own" '(a b c) (library-exports '(t sets)))
