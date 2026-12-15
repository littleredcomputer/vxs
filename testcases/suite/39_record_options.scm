;;----------------------------------------------------------------------
;; Layer 39: record types that can be called and that choose their print
;;
;; define-record-type takes two options after its fields:
;;   :apply proc   an instance can be called: (s x ...) is (proc s x ...)
;;   :write proc   an instance prints as the datum (proc s) gives
;; Both belong to the type. A record type is itself a record, its
;; descriptor, which prints as #<record-type <name>>.
;;----------------------------------------------------------------------

(test-suite "39_record_options: :apply and :write")

(define (fails? thunk)
  (let ((f (future (thunk))))
    (run-fibers)
    (error-object? (touch/or-error f))))
(define (written x) (let ((s (open-output-string))) (write x s) (get-output-string s)))
(define (displayed x) (let ((s (open-output-string))) (display x s) (get-output-string s)))

;; up, as Emmy has it: a tuple that applies its components to the arguments.
(define-record-type <up>
  (make-up v) up?
  (v up-components)
  :apply (lambda (s . args)
           (make-up (vector-map (lambda (f) (apply f args)) (up-components s))))
  :write (lambda (s) (cons 'up (vector->list (up-components s)))))
(define (up . xs) (make-up (list->vector xs)))
(define path (up (lambda (t) (* 2 t)) square))

;; --- calling --------------------------------------------------------------
(assert-equal "an instance is called with itself first" "(up 6 9)" (written (path 3)))
(assert-true "procedure? says so" (procedure? path))
(assert-true "but not of a type without :apply"
             (let () (define-record-type <pt> (make-pt x) pt? (x pt-x)) (not (procedure? (make-pt 1)))))
(assert-equal "apply" "(up 10 25)" (written (apply path '(5))))
(assert-equal "map" "((up 2 1) (up 4 4))" (written (map path '(1 2))))
(assert-equal "vector-map" "(up 2 1)" (written (vector-ref (vector-map path #(1)) 0)))
(define (count-down s n) (if (= n 0) (s 1) (count-down s (- n 1))))
(assert-equal "a tail call, a hundred thousand deep" "(up 2 1)" (written (count-down path 100000)))
(define (in-tail s) (s 2))
(assert-equal "a call in tail position" "(up 4 4)" (written (in-tail path)))
(assert-equal "with several arguments"
              "(up 3 5)" (written ((up + (lambda (a b) (+ a (* 2 b)))) 1 2)))
(assert-true "a type without :apply cannot be called"
             (let () (define-record-type <pt> (make-pt x) pt? (x pt-x))
               (fails? (lambda () ((make-pt 1) 2)))))

;; --- printing --------------------------------------------------------------
(assert-equal "write gives the datum" "(up 1 \"a\")" (written (up 1 "a")))
(assert-equal "nested instances print by their own procedures"
              "(up (up 1 2) 3)" (written (up (up 1 2) 3)))
(assert-equal "inside other data too" "((up 1) [up 2])"
              (written (list (up 1) (vector 'up 2))))
(assert-equal "a type without :write prints its fields"
              "#<pt 3 4>" (let () (define-record-type <pt> (make-pt x y) pt? (x pt-x) (y pt-y))
                            (written (make-pt 3 4))))
(assert-equal "a record type prints as the type" "#<record-type <up>>" (written <up>))
(define-record-type <direct> (make-direct x) direct? (x direct-x) :write direct-x)
(assert-equal "an option may name the form's own accessor" "hello" (written (make-direct 'hello)))
(define-record-type <broken> (make-broken) broken? :write (lambda (s) (car '())))
(assert-equal "a write procedure that fails leaves the record printed raw" "#<broken>"
              (written (make-broken)))
(assert-equal "and the program running" 'running (begin (written (make-broken)) 'running))
(define-record-type <selfish> (make-selfish) selfish? :write (lambda (s) s))
(assert-equal "one that answers with a record does too" "#<selfish>" (written (make-selfish)))
(define (contains-raw? s)
  (let ((k (string-length "#<loop>")))
    (let scan ((i 0))
      (and (<= (+ i k) (string-length s))
           (or (string=? (substring s i (+ i k)) "#<loop>") (scan (+ i 1)))))))
(define-record-type <loop> (make-loop) loop? :write (lambda (s) (list s)))
(assert-true "one whose datum holds its own record stops, printed raw at the bottom"
             (contains-raw? (written (make-loop))))

(define-record-type <said> (make-said s) said? (s said-s)
  :write (lambda (r) (list 'said (said-s r) (number->string 7u)
                           (call-with-output-string (lambda (p) (write "w" p))))))
(assert-equal "display shows the datum's strings bare" "(said x 7u \"w\")" (displayed (make-said "x")))
(assert-equal "while the write procedure's own write and number->string are write's"
              "(said \"x\" \"7u\" \"\\\"w\\\"\")" (written (make-said "x")))

;; --- what the options refuse ------------------------------------------------
(assert-true ":apply takes a procedure"
             (fails? (lambda () (eval '(define-record-type <x> (make-x) x? :apply 3)))))
(assert-true "an unknown option is refused"
             (fails? (lambda () (eval '(define-record-type <x> (make-x) x? :call car)))))
(assert-true "the predicate and accessors are as before"
             (and (up? path) (not (up? 1)) (vector? (up-components path))))
