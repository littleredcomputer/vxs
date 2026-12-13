;;----------------------------------------------------------------------
;; Layer 30: exact integers are 48-bit fixnums, integer operations take
;; integers, and eqv? tells exact from inexact
;;
;; A fixnum used to be a signed 32-bit integer, and anything wider became
;; a flonum. It now holds any integer in [-2^47, 2^47). The invariant: an
;; integer that fits is a fixnum, whatever made it. Past 2^47 the answer is
;; still a flonum, for now; the tests marked "for now" change when bignums
;; arrive.
;;
;; The integer operations used to truncate their operands, so (even? 2.5)
;; was #t, and to truncate their results to 32 bits, so (ash 1 40) was 0.
;;
;; same? is eqv?, which tells 2 from 2.0: the point here is exactness.
;; fails? is defined in layer 01.
;;----------------------------------------------------------------------

(test-suite "30_exact_integers: 48-bit fixnums, integer operations take integers")

(define (same? name expected actual)
  (assert-true name (eqv? expected actual)))

(define fix-max 140737488355327)    ; 2^47 - 1
(define fix-min -140737488355328)   ; -2^47

;; --- the range ----------------------------------------------------------
(assert-true "2^47 - 1 reads as exact" (exact? fix-max))
(assert-true "-2^47 reads as exact" (exact? fix-min))
(assert-true "2^47 reads as a flonum, for now" (inexact? 140737488355328))
(same? "(* 65536 65536) is exact (it was 4294967296.0)" 4294967296 (* 65536 65536))
(same? "a u32 above 2^31 is exact" 4294967295 (- (* 65536 65536) 1))
(same? "sum to the top of the range" fix-max (+ (- fix-max 1) 1))
(assert-true "one past the top is a flonum, for now" (inexact? (+ fix-max 1)))
(assert-true "one past the bottom is a flonum, for now" (inexact? (- fix-min 1)))
(assert-true "negating -2^47 leaves the range, for now" (inexact? (- fix-min)))
(assert-true "and so does its abs" (inexact? (abs fix-min)))
(same? "square of 46341 is exact (it passes 2^31)" 2147488281 (square 46341))
(assert-true "square past 2^63 does not wrap" (> (square fix-max) 1e28))
(same? "string->number reads 2^47 - 1 exactly" fix-max (string->number "140737488355327"))
(same? "and in hex" 281474976710655 (string->number "ffffffffffff" 16))
(assert-equal "number->string writes it back" "140737488355327" (number->string fix-max))

;; --- expt ---------------------------------------------------------------
(same? "exact base, exact power: exact (it was 1024.0)" 1024 (expt 2 10))
(same? "(expt 0 0) is exact 1, as R4RS says" 1 (expt 0 0))
(same? "(expt -3 3)" -27 (expt -3 3))
(same? "an inexact base stays inexact" 8.0 (expt 2.0 3))
(same? "a negative power is inexact, until rationals" 0.5 (expt 2 -1))
(assert-true "past the range, a flonum for now" (inexact? (expt 2 64)))

;; --- the integer division family ----------------------------------------
(same? "quotient" 3 (quotient 7 2))
(same? "remainder takes the dividend's sign" -1 (remainder -7 2))
(same? "modulo takes the divisor's sign" 1 (modulo -7 2))
(same? "an inexact operand gives an inexact result" 3.0 (quotient 7.0 2))
(same? "modulo of an inexact" 1.0 (modulo -7.0 2))
(same? "wide operands" 46912496118442 (quotient fix-max 3))
(assert-true "-2^47 / -1 leaves the range, for now" (inexact? (quotient fix-min -1)))
(assert-true "quotient refuses a fraction (7.5 was 7)" (fails? (lambda () (quotient 7.5 2))))
(assert-true "remainder refuses a fractional divisor" (fails? (lambda () (remainder 7 2.5))))
(assert-true "modulo refuses an infinity" (fails? (lambda () (modulo (/ 1.0 0.0) 2))))
(assert-true "a zero divisor is still refused" (fails? (lambda () (quotient 1 0))))
(assert-true "and an inexact zero" (fails? (lambda () (modulo 1 0.0))))

;; --- parity -------------------------------------------------------------
(assert-true "even? of a wide fixnum" (even? (- fix-max 1)))
(assert-true "odd? of a whole flonum" (odd? 3.0))
(assert-true "even? of a flonum past 2^53" (even? 1e300))
(assert-true "even? refuses 2.5 (it was #t)" (fails? (lambda () (even? 2.5))))
(assert-true "odd? refuses 2.5" (fails? (lambda () (odd? 2.5))))

;; --- gcd and lcm ---------------------------------------------------------
(same? "gcd" 6 (gcd 12 18))
(same? "gcd of nothing" 0 (gcd))
(same? "lcm" 12 (lcm 4 6))
(same? "lcm of nothing" 1 (lcm))
(same? "lcm with zero" 0 (lcm 4 0))
(same? "an inexact operand gives an inexact gcd" 6.0 (gcd 12.0 18))
(same? "gcd of wide fixnums" 8796093022208 (gcd (* 6 (expt 2 42)) (* 4 (expt 2 42))))
(assert-true "lcm past 2^63 does not wrap" (> (lcm fix-max (- fix-max 1)) 1e28))
(assert-true "gcd refuses a fraction" (fails? (lambda () (gcd 4 2.5))))

;; --- exact and inexact ----------------------------------------------------
(same? "exact of a whole flonum" 3 (exact 3.0))
(same? "inexact->exact is the same procedure" -42 (inexact->exact -42.0))
(same? "exact of an exact integer is itself" 7 (exact 7))
(same? "inexact" 3.0 (inexact 3))
(same? "exact->inexact is the same" 3.0 (exact->inexact 3))
(assert-true "exact refuses 2.5 until rationals (it was 2)" (fails? (lambda () (exact 2.5))))
(assert-true "exact refuses an infinity" (fails? (lambda () (exact (/ 1.0 0.0)))))
(assert-true "exact refuses a NaN" (fails? (lambda () (exact (- (/ 1.0 0.0) (/ 1.0 0.0))))))
(assert-true "exact refuses a symbol" (fails? (lambda () (exact 'x))))

;; --- the bitwise family and ash (SRFI 151: no 32-bit wrap) -----------------
(same? "xor above 2^31 stays positive (it was -2147483647)" 2147483649 (bitwise-xor 2147483648 1))
(same? "and of wide values" 4294967296 (bitwise-and (+ 4294967296 255) 4294967296))
(same? "ior of wide values" 8589934591 (bitwise-ior 4294967296 4294967295))
(same? "not is two's complement" -4294967297 (bitwise-not 4294967296))
(same? "bitwise-and of nothing is -1" -1 (bitwise-and))
(same? "a whole flonum is taken as its integer" 1 (bitwise-and 3.0 5))
(assert-true "a fraction is refused" (fails? (lambda () (bitwise-and 1.5 1))))
(same? "(ash 1 31) is positive (it was -2147483648)" 2147483648 (ash 1 31))
(same? "(ash 1 40) (it was 0)" 1099511627776 (ash 1 40))
(same? "(ash 1 46)" 70368744177664 (ash 1 46))
(assert-true "(ash 1 47) leaves the range, for now" (inexact? (ash 1 47)))
(assert-true "(ash 1 100) does not wrap or crash" (= (ash 1 100) (expt 2.0 100)))
(same? "a right shift rounds toward negative infinity" -3 (ash -5 -1))
(same? "a long right shift of a positive is 0" 0 (ash 5 -100))
(same? "a long right shift of a negative is -1" -1 (ash -5 -100))
(same? "arithmetic-shift is the same procedure" 4096 (arithmetic-shift 1 12))
(assert-true "ash refuses a fractional count" (fails? (lambda () (ash 1 1.5))))

;; --- the u32 family: every u32 is now a fixnum ---------------------------
(same? "u32 of -1 is exact" 4294967295 (u32 -1))
(same? "u32+ wraps to an exact result" 4 (u32+ 4294967295 5))
(assert-true "u32-xor above 2^31 is exact" (exact? (u32-xor 2147483648 1)))

;; --- a vector as a procedure: vector-ref's index rule -----------------------
(same? "a fixnum index" 20 ([10 20 30] 1))
(same? "a whole flonum index, as vector-ref takes" 20 ([10 20 30] 1.0))
(same? "a fractional index gives the default" 'none ([10 20 30] 1.5 'none))
(same? "an index past the end gives the default" 'none ([10 20 30] 3 'none))

;; --- eqv?, equal? and the lookups (R7RS 6.1) ---------------------------
;; eqv? is true when no program can tell its arguments apart: exact? tells
;; 2 from 2.0, and (/ 1 x) tells 0.0 from -0.0. = compares by value. memv,
;; assv, member and assoc used to compare a fixnum and a flonum by value,
;; each in its own copy, so (memv 2 '(2.0)) found 2.0 while (eqv? 2 2.0)
;; was #f.
(assert-false "eqv? tells 2 from 2.0" (eqv? 2 2.0))
(assert-true "= does not" (= 2 2.0))
(assert-false "eqv? tells 0.0 from -0.0" (eqv? 0.0 -0.0))
(assert-true "= does not" (= 0.0 -0.0))
(assert-true "eqv? of two wide fixnums" (eqv? fix-max (+ (- fix-max 1) 1)))
(assert-true "eqv? of a NaN with itself" (let ((n (- (/ 1.0 0.0) (/ 1.0 0.0)))) (eqv? n n)))
(assert-false "equal? tells 1 from 1.0 (it said #t)" (equal? 1 1.0))
(assert-false "and inside a list" (equal? '(1 2) '(1 2.0)))
(assert-false "and inside a vector" (equal? (vector 1) (vector 1.0)))
(assert-true "equal? still compares structure" (equal? (list 1 "a" (vector 2.5)) (list 1 "a" (vector 2.5))))
(assert-true "equal? compares bytevectors" (equal? (make-bytes 3) (make-bytes 3)))
(assert-true "equal? on a long list costs no C++ frames"
             (let loop ((i 0) (a '()) (b '()))
               (if (= i 200000) (equal? a b) (loop (+ i 1) (cons i a) (cons i b)))))
(assert-false "memv does not find 2.0 for 2 (it did)" (memv 2 (list 2.0)))
(assert-true "memv finds 2" (pair? (memv 2 (list 1 2 3))))
(assert-false "assv does not find 2.0 for 2" (assv 2 (list (cons 2.0 'x))))
(assert-false "member does not find 2.0 for 2" (member 2 (list 2.0)))
(assert-false "assoc does not find (2.0) for (2)" (assoc '(2) (list (cons '(2.0) 'x))))
(assert-true "assoc finds an equal key" (pair? (assoc '(2) (list (cons '(2) 'x)))))
(assert-equal "case uses eqv?, so 2.0 does not match 2" 'other
              (case 2.0 ((2) 'two) (else 'other)))

(suite-summary)
