;;----------------------------------------------------------------------
;; Layer 32: properties of the numeric tower
;;
;; Each for-all states something R7RS, or a recorded vxs decision,
;; requires of every case, and lib/vxs/prop.scm draws prop-examples cases
;; leaning toward the edges: small integers, plus or minus 2 around 2^31,
;; 2^47, 2^53 and 2^63, bignums of up to 256 bits, signed zeros, the
;; infinities, NaN and subnormals. The first property here would have found
;; (* 65536 65536 65536 65536) wrapping to 0.
;;
;; A failure shows the seed and case number, which reproduce it, the
;; arguments, and the choices that made them.
;;----------------------------------------------------------------------

(import (vxs prop))

(test-suite "32_number_properties: the numeric tower, by generated cases")

(define (fold-binary op init xs)
  (let loop ((acc init) (xs xs))
    (if (null? xs) acc (loop (op acc (car xs)) (cdr xs)))))

;; eqv?, but with any NaN the same as any other.
(define (same? a b)
  (or (eqv? a b) (and (nan? a) (nan? b))))

(define (sign x) (cond ((negative? x) -1) ((positive? x) 1) (else 0)))

;; floor of a / 2^n, written without ash.
(define (floor-shift a n)
  (let* ((p (expt 2 n)) (q (quotient a p)))
    (if (and (negative? a) (not (= (* q p) a))) (- q 1) q)))

;; --- n-ary operations are folds of the binary ones --------------------
(for-all "n-ary + is folded binary +, exactly" (list-of integer 0 6)
  (lambda (xs) (eqv? (apply + xs) (fold-binary + 0 xs))))
(for-all "n-ary * is folded binary *, exactly" (list-of integer 0 6)
  (lambda (xs) (eqv? (apply * xs) (fold-binary * 1 xs))))
(for-all "n-ary - is folded binary -, exactly" (list-of integer 2 6)
  (lambda (xs) (eqv? (apply - xs) (fold-binary - (car xs) (cdr xs)))))
(for-all "n-ary + over any numbers is a left fold" (list-of number 1 6)
  (lambda (xs) (same? (apply + xs) (fold-binary + (car xs) (cdr xs)))))
(for-all "n-ary * over any numbers is a left fold" (list-of number 1 6)
  (lambda (xs) (same? (apply * xs) (fold-binary * (car xs) (cdr xs)))))
(for-all "(+ x) and (* x) are x" number
  (lambda (x) (and (same? (+ x) x) (same? (* x) x))))

;; --- exact integers are a ring -----------------------------------------
(for-all "+ and * commute" (list integer integer)
  (lambda (a b) (and (eqv? (+ a b) (+ b a)) (eqv? (* a b) (* b a)))))
(for-all "+ and * associate" (list integer integer integer)
  (lambda (a b c)
    (and (eqv? (+ (+ a b) c) (+ a (+ b c)))
         (eqv? (* (* a b) c) (* a (* b c))))))
(for-all "* distributes over +" (list integer integer integer)
  (lambda (a b c) (eqv? (* a (+ b c)) (+ (* a b) (* a c)))))
(for-all "- undoes +, and negation is an inverse" (list integer integer)
  (lambda (a b)
    (and (eqv? (- (+ a b) b) a)
         (eqv? (+ a (- a)) 0)
         (eqv? (- a b) (+ a (- b))))))
(for-all "0 and 1 are identities, and 0 absorbs" integer
  (lambda (a) (and (eqv? (+ a 0) a) (eqv? (* a 1) a) (eqv? (* a 0) 0))))

;; --- division -----------------------------------------------------------
(for-all "quotient and remainder: a = bq + r, |r| < |b|, r has a's sign"
  (list integer integer)
  (lambda (a b)
    (assume (not (zero? b)))
    (let ((q (quotient a b)) (r (remainder a b)))
      (and (eqv? a (+ (* b q) r))
           (< (abs r) (abs b))
           (or (zero? r) (= (sign r) (sign a)))))))
(for-all "modulo has the divisor's sign, and is congruent to a"
  (list integer integer)
  (lambda (a b)
    (assume (not (zero? b)))
    (let ((m (modulo a b)))
      (and (< (abs m) (abs b))
           (or (zero? m) (= (sign m) (sign b)))
           (zero? (remainder (- a m) b))))))
(for-all "gcd divides both, and gcd times lcm is |ab|" (list integer integer)
  (lambda (a b)
    (let ((g (gcd a b)))
      (and (exact? g) (>= g 0)
           (or (zero? g) (and (zero? (remainder a g)) (zero? (remainder b g))))
           (eqv? (* g (lcm a b)) (abs (* a b)))))))

;; --- the bitwise family is two's complement, of any width ----------------
(for-all "bitwise-not is -1 - a" integer
  (lambda (a) (eqv? (bitwise-not a) (- -1 a))))
(for-all "and plus ior is the sum; xor is ior minus and" (list integer integer)
  (lambda (a b)
    (and (eqv? (+ (bitwise-and a b) (bitwise-ior a b)) (+ a b))
         (eqv? (bitwise-xor a b) (- (bitwise-ior a b) (bitwise-and a b)))
         (eqv? (bitwise-xor (bitwise-xor a b) b) a))))
(for-all "ash is multiplication by 2^n, and floor division" (list integer (integer-between 0 130))
  (lambda (a n)
    (and (eqv? (ash a n) (* a (expt 2 n)))
         (eqv? (ash a (- n)) (floor-shift a n)))))

;; --- comparison ---------------------------------------------------------
(for-all "exactly one of <, = and > holds" (list number number)
  (lambda (a b)
    (assume (not (or (nan? a) (nan? b))))
    (= 1 (length (filter (lambda (x) x) (list (< a b) (= a b) (> a b)))))))
(for-all "< and > are converses, <= is not >" (list number number)
  (lambda (a b)
    (assume (not (or (nan? a) (nan? b))))
    (and (eq? (< a b) (> b a)) (eq? (<= a b) (not (> a b))))))
(for-all "= is transitive across exactness (R7RS 6.2.6)" integer
  (lambda (a)
    (let ((b (inexact a)))
      (assume (finite? b))
      ;; c is b's exact value, so b = c; then a = b exactly when a = c.
      (let ((c (exact b)))
        (and (= b c) (eq? (= a b) (= a c)))))))
(for-all "<= is transitive" (list number number number)
  (lambda (a b c)
    (assume (and (<= a b) (<= b c)))
    (<= a c)))
(for-all "max and min pick one, and are inexact if either is" (list number number)
  (lambda (a b)
    (assume (not (or (nan? a) (nan? b))))
    ;; The one picked, made inexact if either is: (max big 1.0) is
    ;; (inexact big), which need not be = to big.
    (let* ((hi (max a b)) (lo (min a b))
           (contagion (if (or (inexact? a) (inexact? b)) inexact (lambda (x) x))))
      (and (= hi (contagion (if (< a b) b a)))
           (= lo (contagion (if (< a b) a b)))
           (eq? (inexact? hi) (or (inexact? a) (inexact? b)))
           (eq? (inexact? lo) (or (inexact? a) (inexact? b)))))))

;; --- text -----------------------------------------------------------------
(for-all "an exact integer survives number->string in any radix"
  (list integer (one-of 10 2 8 16 36))
  (lambda (a r) (eqv? (string->number (number->string a r) r) a)))
(for-all "a double survives number->string" flonum
  (lambda (x) (same? (string->number (number->string x)) x)))
(for-all "an exact rational survives number->string in any radix"
  (list rational (one-of 10 2 8 16 36))
  (lambda (q r) (eqv? (string->number (number->string q r) r) q)))
(for-all "any number, infinities and NaN too, survives write and read" number
  (lambda (x)
    (let ((p (open-output-string)))
      (write x p)
      (eqv? (read (open-input-string (get-output-string p))) x))))

;; --- exactness ------------------------------------------------------------
(for-all "exact undoes inexact up to 2^53" integer
  (lambda (a)
    (assume (<= (abs a) (expt 2 53)))
    (eqv? (exact (inexact a)) a)))
(for-all "inexact is monotonic" (list integer integer)
  (lambda (a b)
    (assume (<= a b))
    (<= (inexact a) (inexact b))))
(for-all "inexact undoes exact on a whole double" flonum
  (lambda (x)
    (assume (and (finite? x) (= x (floor x))))
    (and (= (exact x) x)
         (or (zero? x) (eqv? (inexact (exact x)) x)))))

;; --- square, abs, sqrt, expt ------------------------------------------------
(for-all "square is x times x" number
  (lambda (x) (same? (square x) (* x x))))
(for-all "sqrt of an exact square is exactly abs" integer
  (lambda (a) (eqv? (sqrt (square a)) (abs a))))
(for-all "abs is never negative and keeps exactness" number
  (lambda (x)
    (assume (not (nan? x)))
    (and (not (negative? (abs x)))
         (= (abs x) (if (negative? x) (- x) x))
         (eq? (exact? (abs x)) (exact? x)))))
(for-all "expt to a small power is repeated *" (list integer (integer-between 0 12))
  (lambda (a n)
    (eqv? (expt a n) (let loop ((i 0) (acc 1)) (if (= i n) acc (loop (+ i 1) (* acc a)))))))

;; --- rounding doubles -------------------------------------------------------
(for-all "floor <= x <= ceiling, and round is within 1/2" flonum
  (lambda (x)
    (assume (finite? x))
    (and (<= (floor x) x (ceiling x))
         (integer? (round x))
         (<= (abs (- (round x) x)) 0.5)
         (<= (abs (truncate x)) (abs x)))))
;; Built, not filtered: a generated double is rarely an exact half.
(for-all "round takes a half to even" integer
  (lambda (n)
    (assume (< (abs n) (expt 2 52)))
    (let ((x (+ (inexact n) 0.5)))
      (and (even? (round x)) (= (abs (- (round x) x)) 0.5)))))

;; --- exact rationals -----------------------------------------------------
(for-all "rationals are a field" (list rational rational rational)
  (lambda (a b c)
    (and (eqv? (+ a b) (+ b a)) (eqv? (* a b) (* b a))
         (eqv? (* a (+ b c)) (+ (* a b) (* a c)))
         (eqv? (- (+ a b) b) a)
         (or (zero? b) (and (eqv? (* (/ a b) b) a) (eqv? (/ a b) (* a (/ b))))))))
(for-all "a rational is in lowest terms, its denominator positive" rational
  (lambda (q)
    (let ((n (numerator q)) (d (denominator q)))
      (and (exact-integer? n) (exact-integer? d) (positive? d)
           (= 1 (gcd n d)) (eqv? (/ n d) q)
           (eq? (integer? q) (= d 1))))))
(for-all "inexact is within half a unit in the last place" rational
  (lambda (q)
    (let ((x (inexact q)))
      (assume (and (finite? x) (> (abs x) 2.2250738585072014e-308)))
      (<= (abs (- q (exact x))) (* (abs (exact x)) (expt 2 -53))))))
(for-all "exact then inexact gives back any finite double" flonum
  (lambda (x)
    (assume (and (finite? x) (not (eqv? x -0.0))))
    (eqv? (inexact (exact x)) x)))
(for-all "floor, ceiling, round and truncate of a rational" rational
  (lambda (q)
    (let ((f (floor q)) (c (ceiling q)) (r (round q)) (t (truncate q)))
      (and (exact-integer? f) (exact-integer? c) (exact-integer? r) (exact-integer? t)
           (<= f q) (< q (+ f 1)) (<= (- c 1) q) (<= q c)
           (<= (abs (- r q)) (/ 1 2))
           (or (not (= (abs (- r q)) (/ 1 2))) (even? r))
           (<= (abs t) (abs q)) (< (abs (- q t)) 1)))))

;; --- found by the properties above, and kept ----------------------------
;; Each was a wrong answer before this layer existed. Plain assertions, so
;; they run whatever the seed: Hypothesis keeps a database of failing
;; examples for the same reason.

;; (+ x) is x. + used to sum from 0.0, and 0.0 + -0.0 is 0.0.
(assert-true "(+ -0.0) is -0.0" (eqv? (+ -0.0) -0.0))
(assert-true "and so is (+ -0.0 -0.0)" (eqv? (+ -0.0 -0.0) -0.0))
;; mp_lcm divides by the gcd: (lcm 0 0) aborted vxs.
(assert-true "(lcm 0 0) is 0" (eqv? (lcm 0 0) 0))
;; A mix of fixnums and a flonum used to be multiplied in double from the
;; start, rounding the product of the fixnums twice; as a left fold it is
;; exact until the flonum, and rounds once.
(assert-true "a product rounds once, at the flonum"
             (eqv? (* 51427573 48906404 40414780 54856774 1.5)
                   (* (* (* (* 51427573 48906404) 40414780) 54856774) 1.5)))

(suite-summary)
