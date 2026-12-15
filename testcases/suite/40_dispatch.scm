;;----------------------------------------------------------------------
;; Layer 40: the dispatch support generic arithmetic is built on
;;
;; (kind-of x)             what x is, in one step: a record's record type,
;;                         else a symbol naming a built-in kind
;; (make-generic-operator name fast fallback)
;;                         a procedure calling fast when every argument
;;                         is a built-in number, fallback otherwise
;; (procedure-arity f)     (min . max), max #f when unbounded
;;----------------------------------------------------------------------

(test-suite "40_dispatch: kind-of, generic operators, procedure-arity")

(define (fails? thunk)
  (let ((f (future (thunk))))
    (run-fibers)
    (error-object? (touch/or-error f))))
(define (written x) (let ((s (open-output-string))) (write x s) (get-output-string s)))

;; --- kind-of ---------------------------------------------------------------
(assert-equal "the numbers name their meaning, not their storage"
              '(exact-integer exact-integer ratio flonum)
              (map kind-of (list 1 (expt 10 30) 1/2 1.5)))
(assert-equal "machine numbers and m31"
              '(u32 i32 f32 m31) (map kind-of (list 1u -1i32 1f (m31 1))))
(assert-equal "the other immediates"
              '(boolean char null keyword symbol eof-object)
              (map kind-of (list #t #\a '() :k 'sym (read (open-input-string "")))))
(assert-equal "the heap kinds"
              '(string pair vector map procedure procedure bytes)
              (map kind-of (list "s" '(1) #(1) {:a 1} car (lambda () 1) (make-bytes 1))))
(define-record-type <pt> (make-pt x) pt? (x pt-x))
(assert-true "a record's kind is its record type" (eq? (kind-of (make-pt 1)) <pt>))
(assert-true "two records of one type share it" (eq? (kind-of (make-pt 1)) (kind-of (make-pt 2))))

;; --- generic operators ---------------------------------------------------------
(define (fallback . args) (cons 'expr (cons '+ args)))
(define g+ (make-generic-operator '+ + fallback))
(assert-equal "numbers take the fast procedure" 3 (g+ 1 2))
(assert-equal "of any kind in the tower" 1.0 (g+ 1/2 0.5))
(assert-equal "with none, too" 0 (g+))
(assert-equal "machine numbers and m31 are built-in numbers" "(3u #<m31 3>)"
              (written (list (g+ 1u 2u) (g+ (m31 1) (m31 2)))))
(assert-true "a mix the fast procedure refuses is its error, not the fallback's"
             (fails? (lambda () (g+ 1u 1))))
(assert-equal "anything else takes the fallback" '(expr + x 1) (g+ 'x 1))
(assert-equal "with all its arguments" '(expr + 1 "a" 2) (g+ 1 "a" 2))
(assert-equal "as a value: map" '(3 (expr + x 3)) (map g+ '(1 x) '(2 3)))
(assert-equal "and apply" 6 (apply g+ '(1 2 3)))
(define g-count (make-generic-operator 'count #f (lambda (n) (if (= n 0) 'done (g-count (- n 1))))))
(assert-equal "without a fast procedure every call falls back" 'done (g-count 3))
(assert-equal "and a fallback's tail call is a tail call, a hundred thousand deep"
              'done (g-count 100000))
(define g-yield (make-generic-operator 'yielding #f (lambda (x) (yield) (list 'after x))))
(assert-equal "a fallback may yield, being a proper call"
              '(after 1) (let ((f (future (g-yield 1)))) (run-fibers) (touch f)))
(assert-true "it is a procedure" (procedure? g+))
(assert-true "and a generic operator" (and (generic-operator? g+) (not (generic-operator? +))))
(assert-equal "with a name" '+ (generic-operator-name g+))
(assert-equal "by which it prints" "#<generic-operator +>" (written g+))
(assert-true "its kind is the generic operators' record type"
             (eq? (kind-of g+) (kind-of g-count)))
(assert-true "the name is a symbol" (fails? (lambda () (make-generic-operator "+" + fallback))))
(assert-true "fast is a procedure or #f" (fails? (lambda () (make-generic-operator '+ 3 fallback))))
(assert-true "fallback is a procedure" (fails? (lambda () (make-generic-operator '+ + #f))))

;; --- procedure-arity ---------------------------------------------------------
(assert-equal "a primitive" '(1 . 1) (procedure-arity car))
(assert-equal "a variadic primitive" '(0 . #f) (procedure-arity +))
(assert-equal "a closure" '(2 . 2) (procedure-arity (lambda (a b) a)))
(assert-equal "with a rest argument" '(1 . #f) (procedure-arity (lambda (a . r) a)))
(assert-equal "a keyword, a map, a vector" '((1 . 2) (1 . 2) (1 . 2))
              (map procedure-arity (list :k {:a 1} #(1))))
(define-record-type <op> (make-op f) op? (f op-f) :apply (lambda (s x) ((op-f s) x)))
(assert-equal "an applicable record: its :apply's, less the record" '(1 . 1)
              (procedure-arity (make-op car)))
(assert-equal "a generic operator: its fast procedure's" '(0 . #f) (procedure-arity g+))
(assert-equal "or its fallback's" '(1 . 1) (procedure-arity g-count))
(assert-true "not a procedure" (fails? (lambda () (procedure-arity 3))))
