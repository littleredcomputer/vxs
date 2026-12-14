;;----------------------------------------------------------------------
;; Layer 38: parameters (R7RS 4.2.6)
;;
;; (make-parameter init [converter]) and (parameterize ((p v) ...) body).
;; The bindings are per fiber, as the current ports are: a fiber or a
;; generator starts with its creator's bindings, and nothing it rebinds
;; is seen by its creator or its siblings. Every exit from a parameterize
;; body restores the bindings before it: a return, an escape, a raise.
;; The current ports are parameters too.
;;----------------------------------------------------------------------

(test-suite "38_parameters: make-parameter and parameterize")

(define p (make-parameter 10))
(define doubled (make-parameter 5 (lambda (x) (* x 2))))
(define (fails? thunk)
  (let ((f (future (thunk))))
    (run-fibers)
    (error-object? (touch/or-error f))))

;; --- values and bindings -----------------------------------------------------
(assert-equal "a parameter's value" 10 (p))
(assert-equal "the converter applies to the initial value" 10 (doubled))
(assert-equal "parameterize binds for its body, converted"
              '(1 4) (parameterize ((p 1) (doubled 2)) (list (p) (doubled))))
(assert-equal "and the binding ends with the body" '(10 10) (list (p) (doubled)))
(assert-equal "nested bindings shadow, and unshadow"
              '(1 2 1) (parameterize ((p 1)) (list (p) (parameterize ((p 2)) (p)) (p))))
(assert-equal "the body's last value is parameterize's" 'last (parameterize ((p 1)) 'first 'last))
(assert-equal "a body may define" 3 (parameterize ((p 1)) (define x 2) (+ x (p))))
(assert-equal "a procedure called inside sees the binding"
              11 (let ((f (lambda () (+ 1 (p))))) (parameterize ((p 10)) (f))))
(assert-equal "a closure made inside but called outside sees the binding in force then"
              10 ((parameterize ((p 1)) (lambda () (p)))))
(assert-true "a parameter takes no arguments" (fails? (lambda () (p 3))))

;; --- every exit restores ---------------------------------------------------------
(assert-equal "an escape restores"
              '(in 10) (list (call/cc (lambda (k) (parameterize ((p 'in)) (k (p))))) (p)))
(assert-equal "a raise restores, before the handler runs, as R7RS's guard requires"
              '(handler-sees 10)
              (guard (e (#t (list 'handler-sees (p)))) (parameterize ((p 'in)) (raise 'x))))
(define checked (make-parameter 0 (lambda (x) (if (number? x) x (raise 'not-a-number)))))
(assert-equal "a converter that raises binds nothing"
              '(raised 10 0)
              (guard (e (#t (list 'raised (p) (checked))))
                (parameterize ((p 'set) (checked 'no)) 'body)))

;; --- fibers --------------------------------------------------------------------
(define own (parameterize ((p 'creator)) (future (parameterize ((p 'own)) (yield) (yield) (p)))))
(define bare (future (begin (yield) (p))))
(define inherited (parameterize ((p 'creator)) (future (begin (yield) (yield) (p)))))
(run-fibers)
(assert-equal "a fiber's own binding is its own" 'own (touch own))
(assert-equal "a sibling does not see it" 10 (touch bare))
(assert-equal "a fiber starts with its creator's bindings, though they end there first"
              'creator (touch inherited))
(assert-equal "and the creator is untouched" 10 (p))
(define g (parameterize ((p 'made)) (generator (lambda () (yield (p)) (parameterize ((p 'inside)) (yield (p))) (p)))))
(assert-equal "a generator starts with its creator's bindings" 'made (resume g))
(assert-equal "its rebinding holds across a yield" 'inside (resume g))
(assert-equal "and is undone inside it" 'made (resume g))
(assert-equal "while its resumer is untouched" 10 (p))

;; --- callbacks from primitives -------------------------------------------------
(assert-equal "apply sees the binding" -1 (parameterize ((p -1)) (apply (lambda () (p)) '())))
(assert-equal "vector-map's procedure sees it"
              #(-1 -2) (parameterize ((p -1)) (vector-map (lambda (x) (* x (p))) #(1 2))))

;; --- the current ports are parameters --------------------------------------------
(assert-equal "parameterize redirects current-output-port"
              "hi" (let ((s (open-output-string)))
                     (parameterize ((current-output-port s)) (display "hi"))
                     (get-output-string s)))
(assert-equal "and restores it: what follows goes where it went before"
              '("in" "out")
              (let ((s (open-output-string)))
                (let ((after (with-output-to-string
                              (lambda ()
                                (parameterize ((current-output-port s)) (display "in"))
                                (display "out")))))
                  (list (get-output-string s) after))))
(assert-equal "current-input-port too"
              'datum (parameterize ((current-input-port (open-input-string "datum"))) (read)))
