;;; Property testing over generative functions.
;;;
;;; A generator is an ordinary generative function (lib/gen.scm): it makes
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

(load "lib/gen.scm")

;;--- settings -----------------------------------------------------------
;; Hypothesis's max_examples, and a seed. Each case draws from the Threefry
;; stream (seed, case number), so a failure is reproduced by its seed and
;; case number alone.

(define-once prop-examples 100)
(define-once prop-seed 0)

;;--- exact distributions ------------------------------------------------
;; lib/dist.scm's families are real-valued, most of them f32 duals for the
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
               (lambda (v) (if (and (exact-integer? v) (<= lo v hi)) (- (log n)) -inf))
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
                     -inf))
               (unsupported 'fill form)
               (unsupported 'sum form))))

;;--- generators ---------------------------------------------------------
;; Each generator's first family is its simplest, so a shrinker moving
;; choices toward 0 moves cases toward small, ordinary values.

;; (one-of x ...): one of the given values, the first being the simplest.
(define-gen (one-of . xs)
  (list-ref xs (at :index (integer-in 0 (- (length xs) 1)))))

(define (pick xs address)
  (list-ref xs (at address (integer-in 0 (- (length xs) 1)))))

(define (signed negative? n) (if negative? (- n) n))

(define (negative-choice) (= 1 (at :sign (integer-in 0 1))))

;; Exponents where a representation changes: byte, 16 and 32 bits, the
;; fixnum's 48, a double's 53-bit mantissa, int64, and past them.
(define boundary-exponents '(7 8 15 16 31 32 47 48 52 53 54 62 63 64 65 100 127 128))
(define fixnum-exponents '(7 8 15 16 31 32 46 47))

(define fixnum-min (- (expt 2 47)))
(define fixnum-max (- (expt 2 47) 1))

;; An exact integer: small; within 2 of plus or minus a boundary power of
;; two; uniform over 32 or 48 bits; or a bignum of 48 to 256 bits.
(define-gen (integers)
  (case (at :family (weighted 3 3 1 1 2))
    ((0) (at :small (integer-in -10 10)))
    ((1) (let* ((p (expt 2 (pick boundary-exponents :exponent)))
                (negative (negative-choice)))
           (+ (signed negative p) (at :offset (integer-in -2 2)))))
    ((2) (at :int32 (integer-in (- (expt 2 31)) (expt 2 31))))
    ((3) (at :fixnum (integer-in fixnum-min fixnum-max)))
    (else (let* ((bits (at :bits (integer-in 48 256)))
                 (m (at :magnitude (integer-in 0 (expt 2 bits)))))
            (signed (negative-choice) m)))))
(define integer (integers))

;; An exact integer within the fixnum range, leaning toward its edges.
(define-gen (fixnums)
  (case (at :family (weighted 3 3 1))
    ((0) (at :small (integer-in -10 10)))
    ((1) (let* ((p (expt 2 (pick fixnum-exponents :exponent)))
                (negative (negative-choice)))
           (max fixnum-min (min fixnum-max (+ (signed negative p) (at :offset (integer-in -2 2)))))))
    (else (at :fixnum (integer-in fixnum-min fixnum-max)))))
(define fixnum (fixnums))

;; Spelled out: the reader takes +inf and nan for numbers (strtod reads
;; them), so they cannot be names. Reader decision 11 is still open.
(define positive-infinity (/ 1.0 0.0))
(define not-a-number (- positive-infinity positive-infinity))

;; Doubles that have broken numeric code before: signed zeros, the
;; infinities and NaN, the smallest subnormal, the largest subnormal and the
;; smallest normal, the largest finite, the edges of exact integers in a
;; double, a half past 2^52, and the fixnum and 32-bit edges.
(define flonum-specials
  (list 0.0 -0.0 1.0 -1.0 0.5 -0.5 positive-infinity (- positive-infinity) not-a-number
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

;; (integer-between lo hi): an exact integer in [lo, hi], leaning toward
;; the ends: Hypothesis's integers(min_value, max_value).
(define-gen (integer-between lo hi)
  (case (at :family (weighted 2 1 1))
    ((0) (at :uniform (integer-in lo hi)))
    ((1) (min hi (+ lo (at :above-lo (integer-in 0 2)))))
    (else (max lo (- hi (at :below-hi (integer-in 0 2)))))))

;; A number: an exact integer or a double, equally often.
(define-gen (numbers)
  (if (= 0 (at :family (weighted 1 1)))
      (at :integer integer)
      (at :flonum flonum)))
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

;; One case: its trace, drawn from stream (seed, i).
(define (prop-case gen seed i)
  (gf-driver gen (sample-stepper (rng-make 0 seed i))))

;; A trace's choices as (path value) lists, in the order they were made. A
;; choice is a map holding just :score and :retval; anything else at an
;; address is a nested generator's trace.
(define (trace-choices tr)
  (let walk ((tr tr) (path '()) (acc '()))
    (let loop ((keys (map-keys tr)) (acc acc))
      (cond
       ((null? keys) acc)
       ((memq (car keys) '(:score :retval)) (loop (cdr keys) acc))
       (else
        (let ((v (map-ref tr (car keys)))
              (p (append path (list (car keys)))))
          (loop (cdr keys)
                (if (= (map-count v) 2)
                    (append acc (list (list p (map-ref v :retval))))
                    (walk v p acc)))))))))

;; (falsify gen property): 'holds, or the first failing case. gen is a
;; generative function, whose value is passed to property, or a list of
;; them, whose values are passed as separate arguments.
(define (falsify gen property)
  (let* ((many (list? gen))
         (g (if many (tuple-of gen) gen)))
    (let loop ((i 0) (passed 0) (rejected 0))
      (cond
       ((>= passed prop-examples) 'holds)
       ;; Hypothesis's filter_too_much health check.
       ((> rejected (* 10 prop-examples))
        (list 'too-many-rejected (list 'passed passed) (list 'rejected rejected)))
       (else
        (let* ((tr (prop-case g prop-seed i))
               (v (map-ref tr :retval))
               (args (if many v (list v)))
               (outcome (prop-outcome property args)))
          (case outcome
            ((holds) (loop (+ i 1) (+ passed 1) rejected))
            ((rejected) (loop (+ i 1) passed (+ rejected 1)))
            (else
             (list 'falsified
                   (list 'seed prop-seed 'case i)
                   (cons 'args args)
                   outcome
                   (cons 'choices (trace-choices tr)))))))))))
