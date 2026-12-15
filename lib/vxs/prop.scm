;;; Property testing over generative functions.
;;;
;;; A generator is an ordinary generative function (lib/vxs/gen.scm): it makes
;;; its random choices with `at`, and the trace that records them is the
;;; whole test case. That is Hypothesis's design, in Gen's terms: Hypothesis
;;; records the sequence of choices a generator made and shrinks THAT,
;;; rather than the value (MacIver and Donaldson, "Test-Case Reduction via
;;; Test-Case Generation", ECOOP 2020). Here the choices are addressed, so a
;;; shrinker (still to come) edits a trace and replays it, and every case it
;;; reaches is one the generator could have made.
;;;
;;; Two things matter more than shrinking for finding bugs, and both are
;;; here now:
;;;
;;; - The generators lean toward the edges, as Hypothesis's do. Uniformly
;;;   random 64-bit integers would almost never find a product that wraps
;;;   only past its third factor; integers near 2^31, 2^47, 2^53 and 2^63
;;;   find it at once.
;;; - Each case runs in its own fiber, so a contract violation (which guard
;;;   cannot catch: MANUAL section 3) is reported as a failure of the
;;;   property rather than ending the run.
;;;
;;; (falsify gen property) runs the cases and returns 'holds, or a record of
;;; the first case that failed. testcases/test_framework.scm builds for-all
;;; on it.


;;--- settings -----------------------------------------------------------
;; Hypothesis's max_examples, and a seed. Each case draws from the Threefry
;; stream (seed, case number), so a failure is reproduced by its seed and
;; case number alone. Parameters, so a driver sets them around what it
;; runs: (parameterize ((prop-seed 3) (prop-examples 2000)) ...).

(define prop-examples (make-parameter 100))
(define prop-seed (make-parameter 0))

;;--- exact distributions ------------------------------------------------
;; lib/vxs/dist.scm's families are real-valued, most of them f32 duals for the
;; device. These two are exact and host-only, so they have neither fill
;; nor sum.

;; The number of bits in n >= 0. vxs has no integer-length yet.
(define (bit-length n)
  (let loop ((n n) (b 0))
    (if (= n 0) b (loop (ash n -1) (+ b 1)))))

;; Uniform on [0, n) for an exact n >= 1 of any size: enough 32-bit words
;; for n's bits, masked, and redrawn while out of range (fewer than half
;; the draws, since the mask is under 2n).
(define (random-below k n)
  (let* ((bits (bit-length (- n 1)))
         (words (quotient (+ bits 31) 32))
         (mask (- (ash 1 bits) 1)))
    (let retry ()
      (let gather ((i 0) (acc 0))
        (if (< i words)
            (gather (+ i 1) (+ (ash acc 32) (rng-u32! k)))
            (let ((x (bitwise-and acc mask)))
              (if (< x n) x (retry))))))))

;; (integer-in lo hi): an exact integer, uniform on [lo, hi].
(define (integer-in lo hi)
  (let ((n (+ (- hi lo) 1))
        (form (list 'integer-in lo hi)))
    (make-dist form
               (lambda (k) (+ lo (random-below k n)))
               (lambda (v) (if (and (exact-integer? v) (<= lo v hi)) (- (log n)) -inf.0))
               (unsupported 'fill form)
               (unsupported 'sum form))))

;; (weighted w ...): the index i with probability w_i / (sum of the w).
;; The weights are exact positive integers.
(define (weighted . ws)
  (let ((total (apply + ws))
        (form (cons 'weighted ws)))
    (make-dist form
               (lambda (k)
                 (let pick ((r (random-below k total)) (i 0) (ws ws))
                   (if (< r (car ws)) i (pick (- r (car ws)) (+ i 1) (cdr ws)))))
               (lambda (v)
                 (if (and (exact-integer? v) (<= 0 v) (< v (length ws)))
                     (- (log (list-ref ws v)) (log total))
                     -inf.0))
               (unsupported 'fill form)
               (unsupported 'sum form))))

;; (integer-between lo hi): an exact integer in [lo, hi] that leans toward
;; the edges, Hypothesis's integers(min_value, max_value). The lean is in
;; the sampler, not in the shape of the trace: the value is one choice, so
;; a shrinker moves it straight toward the simplest value (the one nearest
;; 0) by binary search, wherever the sampler found it. A family chosen
;; first, then a value within it, cannot shrink from one family's case to
;; another's.
;;
;; The sampler is a mixture: values near 0; values within 2 of lo, of hi,
;; and of plus or minus a boundary power of two; and uniform values over
;; [-2^b, 2^b] for several b, and over [lo, hi]. The score is the mixture's
;; exact log-probability.

;; Exponents where a representation changes: byte, 16 and 32 bits, the
;; fixnum's 48, a double's 53-bit mantissa, int64, and past them.
(define boundary-exponents '(7 8 15 16 31 32 47 48 52 53 54 62 63 64 65 100 127 128))
(define scale-exponents '(16 31 47 64 128 256))

(define (integer-between lo hi)
  (let* ((in? (lambda (v) (<= lo v hi)))
         (small (filter in? (let loop ((i -10) (acc '())) (if (> i 10) acc (loop (+ i 1) (cons i acc))))))
         (edges (filter in? (append
                             (map (lambda (j) (+ lo j)) '(0 1 2))
                             (map (lambda (j) (- hi j)) '(0 1 2))
                             (apply append
                                    (map (lambda (e)
                                           (let ((p (expt 2 e)))
                                             (apply append (map (lambda (j) (list (+ p j) (- j p))) '(-2 -1 0 1 2)))))
                                         boundary-exponents)))))
         (ranges (filter (lambda (r) (<= (car r) (cdr r)))
                         (cons (cons lo hi)
                               (map (lambda (e) (cons (max lo (- (expt 2 e))) (min hi (expt 2 e))))
                                    scale-exponents))))
         ;; (weight . component): a component is a list of values or a range.
         (parts (append (if (null? small) '() (list (cons 3 small)))
                        (if (null? edges) '() (list (cons 3 edges)))
                        (map (lambda (r) (cons 1 r)) ranges)))
         (total (apply + (map car parts)))
         (form (list 'integer-between lo hi)))
    (define (part-probability part v)
      (let ((c (cdr part)))
        (if (list? c)
            (/ (inexact (length (filter (lambda (x) (= x v)) c))) (length c))
            (if (<= (car c) v (cdr c)) (/ 1.0 (inexact (+ (- (cdr c) (car c)) 1))) 0.0))))
    (make-dist form
               (lambda (k)
                 (let pick ((r (random-below k total)) (ps parts))
                   (if (< r (car (car ps)))
                       (let ((c (cdr (car ps))))
                         (if (list? c)
                             (list-ref c (random-below k (length c)))
                             (+ (car c) (random-below k (+ (- (cdr c) (car c)) 1)))))
                       (pick (- r (car (car ps))) (cdr ps)))))
               (lambda (v)
                 (if (and (exact-integer? v) (in? v))
                     (log (/ (apply + (map (lambda (p) (* (car p) (part-probability p v))) parts))
                             total))
                     -inf.0))
               (unsupported 'fill form)
               (unsupported 'sum form))))

(define fixnum-min (- (expt 2 47)))
(define fixnum-max (- (expt 2 47) 1))

;; An exact integer, of up to 256 bits.
(define integer (integer-between (- (expt 2 256)) (expt 2 256)))
;; An exact integer within the fixnum range.
(define fixnum (integer-between fixnum-min fixnum-max))

;; (one-of x ...): one of the given values, the first being the simplest.
(define-gen (one-of . xs)
  (list-ref xs (at :index (integer-in 0 (- (length xs) 1)))))

(define (pick xs address)
  (list-ref xs (at address (integer-in 0 (- (length xs) 1)))))

(define (signed negative? n) (if negative? (- n) n))

(define (negative-choice) (= 1 (at :sign (integer-in 0 1))))

;; Doubles that have broken numeric code before: signed zeros, the
;; infinities and NaN, the smallest subnormal, the largest subnormal and the
;; smallest normal, the largest finite, the edges of exact integers in a
;; double, a half past 2^52, and the fixnum and 32-bit edges.
(define flonum-specials
  (list 0.0 -0.0 1.0 -1.0 0.5 -0.5 +inf.0 -inf.0 +nan.0
        5e-324 -5e-324 2.225073858507201e-308 2.2250738585072014e-308
        1.7976931348623157e308 -1.7976931348623157e308
        9007199254740992.0 9007199254740994.0 -9007199254740992.0
        4503599627370496.5 0.1 0.30000000000000004 1e-300 1e300
        140737488355328.0 -140737488355328.0 4294967296.0 2147483648.0))

;; A double: a special; an integer's inexact value; any finite double
;; (sign, exponent and mantissa uniform); or a multiple of 1/8, for
;; rounding at halves.
(define-gen (flonums)
  (case (at :family (weighted 3 2 3 2))
    ((0) (pick flonum-specials :special))
    ((1) (inexact (at :integer integer)))
    ((2) (let* ((negative (negative-choice))
                (e (at :exponent (integer-in -1074 1023)))
                (m (at :mantissa (integer-in 0 (- (expt 2 52) 1))))
                ;; [1, 2), exactly; then scaled, rounding only if subnormal.
                (x (* (* (inexact (+ (expt 2 52) m)) (expt 2.0 -52)) (expt 2.0 e))))
           (signed negative x)))
    (else (* 0.125 (inexact (at :eighths (integer-in -1000 1000)))))))
(define flonum (flonums))

;; An exact rational: an integer over a positive integer, reduced, so an
;; integer about as often as its denominator shrinks to 1.
(define-gen (rationals)
  (/ (at :numerator integer) (at :denominator (integer-between 1 (expt 2 128)))))
(define rational (rationals))

;; A number: an exact integer, an exact rational or a double.
(define-gen (numbers)
  (case (at :family (weighted 1 1 1))
    ((0) (at :integer integer))
    ((1) (at :rational rational))
    (else (at :flonum flonum))))
(define number (numbers))

;; (list-of g lo hi): a list of lo to hi values from g.
(define-gen (list-of g lo hi)
  (let ((n (at :length (integer-in lo hi))))
    (let loop ((i 0) (acc '()))
      (if (= i n)
          (reverse acc)
          (loop (+ i 1) (cons (at i g) acc))))))

;; Several generators as one, whose value is the list of their values.
(define-gen (tuple-of gens)
  (let loop ((gs gens) (i 0) (acc '()))
    (if (null? gs)
        (reverse acc)
        (loop (cdr gs) (+ i 1) (cons (at i (car gs)) acc)))))

;;--- running a property -------------------------------------------------

;; Hypothesis's assume: a case that fails it is discarded, not failed.
(define prop-rejected (list 'prop-rejected))
(define (assume ok) (if (not ok) (raise prop-rejected)) #t)

;; 'holds, 'rejected, or why the property failed. In a fiber, because a
;; contract violation is not catchable by guard; the guard is for assume,
;; whose raise would otherwise reach touch/or-error as a message only.
(define (prop-outcome property args)
  (let ((f (future (guard (e ((eq? e prop-rejected) 'rejected))
                     (if (apply property args) 'holds '(returned #f))))))
    (run-fibers)
    (let ((r (touch/or-error f)))
      (if (error-object? r) (list 'raised (error-object-message r)) r))))

;;--- traces ---------------------------------------------------------------
;; A trace maps each address to a choice, or to the trace of a nested
;; generator, and :retval to the generator's value. A choice keeps its
;; distribution's form, so that a shrinker knows what simpler means for it.
;; It is a record, not a map: as the map {:form f :retval v}, it could not
;; be told from the trace of a generator that had a choice at :form.

(define-record-type <choice>
  (make-choice form value) choice?
  (form choice-form)
  (value choice-value))

;; Whether d can produce v at all.
(define (possible? d v)
  (let ((s (d:score d v)))
    (and (= s s) (> s -inf.0))))

;; The stepper behind every case, drawing and replaying alike. At each
;; address it takes the value `choices` holds there, if d can produce it;
;; failing that, the simplest value d has when `simplify` is set (a shrinker
;; replaying an edited trace); failing that, a fresh draw from k. A nested
;; generator gets its own stream, by rng-split! as in lib/vxs/gen.scm, and the
;; choices recorded under its address.
(define (prop-stepper choices k simplify)
  (let ((tr (map-copy {})))
    (make-stepper
     (lambda (d)
       (let* ((address (car d))
              (thing (cadr d))
              (old (if (map-has? choices address) (map-ref choices address) #f)))
         (cond
          ((distribution? thing)
           (let* ((form (dist-form thing))
                  (v (cond ((and (choice? old) (possible? thing (choice-value old)))
                            (choice-value old))
                           ((and simplify (simplest form)) (simplest form))
                           (else (d:sample thing k)))))
             (map-set! tr address (make-choice form v))
             v))
          ((generative-function? thing)
           (let ((sub (gf-driver thing
                                 (prop-stepper (if (and old (not (choice? old))) old (map-copy {}))
                                               (rng-split! k) simplify))))
             (map-set! tr address sub)
             (map-ref sub :retval)))
          (else (raise `(prop: not a distribution or generator ,d))))))
     (lambda (d)
       (map-set! tr :retval d)
       tr))))

;; One case: its trace, drawn from stream (seed, i).
(define (prop-case gen seed i)
  (gf-driver gen (prop-stepper (map-copy {}) (rng-make 0 seed i) #f)))

;; A trace's choices as (path form value) lists, in the order made.
(define (trace-choices tr)
  (let walk ((tr tr) (path '()) (acc '()))
    (let loop ((keys (map-keys tr)) (acc acc))
      (cond
       ((null? keys) acc)
       ((eq? (car keys) :retval) (loop (cdr keys) acc))
       (else
        (let ((v (map-ref tr (car keys)))
              (p (append path (list (car keys)))))
          (loop (cdr keys)
                (if (choice? v)
                    (append acc (list (list p (choice-form v) (choice-value v))))
                    (walk v p acc)))))))))

;;--- shrinking --------------------------------------------------------------
;; A failing trace is edited and replayed, and an edit is kept when the
;; property still fails and the trace got smaller. Smaller is Hypothesis's
;; shortlex order on the choices: fewer of them, then, choice by choice in
;; the order they were made, nearer their simplest values. A replay can
;; reach only cases the generator could have made, so a shrunk case is
;; always a valid one.

;; The simplest value a distribution can take, by its form, or #f if it has
;; none worth moving toward (a real-valued draw is left as it is).
(define (simplest form)
  (case (car form)
    ((integer-in integer-between) (max (cadr form) (min (caddr form) 0)))
    ((weighted) 0)
    (else #f)))

;; How far a choice is from its simplest value: what shortlex compares.
(define (distance form v)
  (let ((s (simplest form)))
    (if (and s (exact-integer? v)) (abs (- v s)) 0)))

(define (trace-size tr)
  (map (lambda (c) (distance (cadr c) (caddr c))) (trace-choices tr)))

(define (shortlex<? a b)
  (cond ((< (length a) (length b)) #t)
        ((> (length a) (length b)) #f)
        (else (let loop ((a a) (b b))
                (cond ((null? a) #f)
                      ((< (car a) (car b)) #t)
                      ((> (car a) (car b)) #f)
                      (else (loop (cdr a) (cdr b))))))))

;; A copy of tr with the node at path replaced by (f node).
(define (trace-update tr path f)
  (if (null? path)
      (f tr)
      (let ((c (map-copy tr)))
        (map-set! c (car path) (trace-update (map-ref tr (car path)) (cdr path) f))
        c)))

;; Node minus its integer address i, the ones after it moved down by one:
;; deleting an element of a list-of, or of any generator that addresses
;; its parts 0, 1, 2, ... A choice beside them whose value is their number
;; (list-of's :length) is taken to be their count and lowered with them;
;; otherwise the replay would refill the gap with a simplest element.
(define (without node i)
  (let ((c (map-copy node))
        (n (let count ((j 0)) (if (map-has? node j) (count (+ j 1)) j))))
    (map-delete! c i)
    (let loop ((j (+ i 1)))
      (if (map-has? c j)
          (begin (map-set! c (- j 1) (map-ref c j))
                 (map-delete! c j)
                 (loop (+ j 1)))))
    (for-each (lambda (key)
                (let ((v (map-ref c key)))
                  (if (and (not (exact-integer? key)) (choice? v) (eqv? (choice-value v) n))
                      (map-set! c key (make-choice (choice-form v) (- n 1))))))
              (map-keys c))
    c))

;; Every node of tr with integer addresses, as (path . count).
(define (indexed-nodes tr)
  (let walk ((tr tr) (path '()) (acc '()))
    (let loop ((keys (map-keys tr)) (acc acc))
      (cond
       ((null? keys)
        (let ((n (let count ((i 0)) (if (map-has? tr i) (count (+ i 1)) i))))
          (if (> n 0) (cons (cons path n) acc) acc)))
       ((eq? (car keys) :retval) (loop (cdr keys) acc))
       (else
        (let ((v (map-ref tr (car keys))))
          (loop (cdr keys)
                (if (choice? v) acc (walk v (append path (list (car keys))) acc)))))))))

(define prop-shrink-budget (make-parameter 5000))  ; property calls, at most, per failure

;; (shrink g tr outcome make-k property many): the smallest failing trace
;; reachable from tr, and its outcome, as (trace . outcome). make-k gives
;; each replay the case's stream afresh, since drawing changes a stream.
(define (shrink g tr outcome make-k property many)
  (let ((best tr) (best-outcome outcome) (calls 0))
    ;; Replay an edited trace; keep it if it fails and is smaller.
    (define (try! edited)
      (and (< calls (prop-shrink-budget))
           (begin
             (set! calls (+ calls 1))
             (let* ((t (gf-driver g (prop-stepper edited (make-k) #t)))
                    (v (map-ref t :retval))
                    (o (prop-outcome property (if many v (list v)))))
               (and (not (memq o '(holds rejected)))
                    (shortlex<? (trace-size t) (trace-size best))
                    (begin (set! best t) (set! best-outcome o) #t))))))
    ;; Delete elements, last first, so that the indices still to try stay put.
    (define (delete-pass!)
      (let ((improved #f))
        (for-each
         (lambda (node)
           (let loop ((i (- (cdr node) 1)))
             (if (>= i 0)
                 (begin
                   ;; trace-at*: an earlier deletion may have taken this
                   ;; node with it, when it was nested in what went.
                   (if (and (let ((n (trace-at* best (car node))))
                              (and (map? n) (not (choice? n)) (map-has? n i)))
                            (try! (trace-update best (car node) (lambda (n) (without n i)))))
                       (set! improved #t))
                   (loop (- i 1))))))
         (indexed-nodes best))
        improved))
    ;; Move each choice toward its simplest value: straight there if that
    ;; still fails, else by binary search between it and where it is.
    (define (minimize-pass!)
      (let ((improved #f))
        (for-each
         (lambda (c)
           ;; Read afresh: an earlier edit in this pass may have changed it.
           (let* ((path (car c))
                  (leaf (trace-at* best path)))
             (if (choice? leaf)
                 (let* ((form (choice-form leaf))
                        (s (simplest form))
                        (v (choice-value leaf)))
                   (define (set-to w) (trace-update best path (lambda (l) (make-choice form w))))
                   (if (and s (exact-integer? v) (not (= v s)))
                       (if (try! (set-to s))
                           (set! improved #t)
                           ;; lo passes, hi fails; both measured from s.
                           (let search ((lo 0) (hi (abs (- v s))))
                             (if (> (- hi lo) 1)
                                 (let* ((mid (quotient (+ lo hi) 2))
                                        (w (if (< v s) (- s mid) (+ s mid))))
                                   (if (try! (set-to w))
                                       (begin (set! improved #t) (search lo mid))
                                       (search mid hi)))))))))))
         (trace-choices best))
        improved))
    (let loop ()
      (if (and (< calls (prop-shrink-budget))
               (let* ((d (delete-pass!)) (m (minimize-pass!))) (or d m)))
          (loop)))
    (cons best best-outcome)))

(define (trace-at tr path)
  (if (null? path) tr (trace-at (map-ref tr (car path)) (cdr path))))

;; trace-at, or #f where the path no longer leads anywhere.
(define (trace-at* tr path)
  (cond ((null? path) tr)
        ((and (map? tr) (map-has? tr (car path))) (trace-at* (map-ref tr (car path)) (cdr path)))
        (else #f)))

;;--- running a property -----------------------------------------------------

;; (falsify gen property): 'holds, or the first failing case, shrunk. gen
;; is a generative function, whose value is passed to property, or a list
;; of them, whose values are passed as separate arguments.
(define (falsify gen property)
  (let* ((many (list? gen))
         (g (cond (many (tuple-of gen))
                  ((distribution? gen) ((gf (lambda () (at :value gen)))))
                  (else gen))))
    (let loop ((i 0) (passed 0) (rejected 0))
      (cond
       ((>= passed (prop-examples)) 'holds)
       ;; Hypothesis's filter_too_much health check.
       ((> rejected (* 10 (prop-examples)))
        (list 'too-many-rejected (list 'passed passed) (list 'rejected rejected)))
       (else
        (let* ((tr (prop-case g (prop-seed) i))
               (v (map-ref tr :retval))
               (args (if many v (list v)))
               (outcome (prop-outcome property args)))
          (case outcome
            ((holds) (loop (+ i 1) (+ passed 1) rejected))
            ((rejected) (loop (+ i 1) passed (+ rejected 1)))
            (else
             (let* ((small (shrink g tr outcome (lambda () (rng-make 0 (prop-seed) i)) property many))
                    (sv (map-ref (car small) :retval)))
               (list 'falsified
                     (list 'seed (prop-seed) 'case i)
                     (cons 'args (if many sv (list sv)))
                     (cdr small)
                     (cons 'unshrunk args)
                     (cons 'choices (map (lambda (c) (list (car c) (caddr c)))
                                         (trace-choices (car small))))))))))))))
