;;----------------------------------------------------------------------
;; Layer 31: bignums
;;
;; An exact integer past the fixnum range, [-2^47, 2^47), is a bignum:
;; libtommath's digits in a heap object (src/vx_heap.h, ObjBignum), read
;; through the helpers in src/vx_vm.h. Fixnum and bignum are one type to a
;; program: the invariant is that an integer that fits is a fixnum, so a
;; result back in range comes back as one, and eqv? on integers is
;; equality of value.
;;
;; Every expected value here comes from Python's integers, which are exact
;; and whose bitwise operators are SRFI 151's: 31_bignums.py, beside this
;; file, prints everything below the definition of big. None was computed
;; by vxs.
;; Conversion to inexact is checked at ties and at the edge of the double
;; range, where Python's int-to-float is correctly rounded too.
;;
;; same? is eqv?, so exactness is checked along with value. fails? is
;; defined in layer 01.
;;----------------------------------------------------------------------

(test-suite "31_bignums: exact integers past the fixnum range")

(define (same? name expected actual)
  (assert-true name (eqv? expected actual)))

(define big (expt 2 100))

;; --- reading and writing -------------------------------------------------
(same? "a literal past 2^100" 1267650600228229401496703205376 1267650600228229401496703205376)
(same? "a negative literal" -1267650600228229401496703205377 -1267650600228229401496703205377)
(same? "a literal with a plus sign" 1267650600228229401496703205376 +1267650600228229401496703205376)
(same? "string->number" 123456789012345678901234567890 (string->number "123456789012345678901234567890"))
(same? "string->number in hex" 79228162514264337593543950335 (string->number "FFFFffffffffffffffffffff" 16))
(same? "and in binary" -1208925819614629174706176 (string->number "-100000000000000000000000000000000000000000000000000000000000000000000000000000000" 2))
(assert-false "not a number: trailing junk" (string->number "123456789012345678901234567890x"))
(assert-equal "number->string" "1267650600228229401496703205376" (number->string big))
(assert-equal "number->string in hex, lower case" "fffffffffffffffffffffffff" (number->string (- big 1) 16))
(assert-equal "and in base 36" "1pt1quqk9sm1xdxy18bb47frnkxd" (number->string (expt 7 50) 36))
(assert-equal "and negative in binary" "-10000000000000000000000000000000000000000000000000000000000000000000000" (number->string (- (expt 2 70)) 2))
(same? "write and read round-trip" 265613988875874769338781322035779626829233452653394495974574961739092490901302182994384699044001 (string->number (number->string (expt 3 200))))

;; --- the invariant: an integer that fits is a fixnum ---------------------
(same? "a bignum result back in range is a fixnum" 1 (- (+ big 1) big))
(same? "(* big 0) is the fixnum 0" 0 (* big 0))
(same? "quotient back into range" 1099511627776 (quotient big (expt 2 60)))
(same? "2^47 - 1 from bignums" 140737488355327 (- (expt 2 47) 1))
(same? "-2^47 from a bignum" -140737488355328 (- (expt 2 47)))
(same? "exact of a flonum in range" 10000000000 (exact 1e10))

;; --- arithmetic ----------------------------------------------------------
(same? "+" 2535301200456458802993406410753 (+ big big 1))
(same? "+ across the fixnum boundary" 422212465065981 (+ 140737488355327 140737488355327 140737488355327))
(same? "-" 633825300114114700748351602687 (- big (expt 2 99) 1))
(same? "unary -" -1267650600228229401496703205376 (- big))
(same? "*" 1606938044258990275541962092341162602522202993782792835301376 (* big big))
(same? "* of many fixnums past int64" 79228162514264337593543950336 (* 4294967296 4294967296 4294967296))
(same? "* mixed signs" 19014759003423441022450548080640 (* (- big) 3 -5))
(same? "square" 1606938044258990275541962092341162602522202993782792835301376 (square (- big)))
(same? "abs" 1267650600228229401496703205376 (abs (- big)))
(same? "expt" 265613988875874769338781322035779626829233452653394495974574961739092490901302182994384699044001 (expt 3 200))
(same? "expt of a negative base" -44567640326363195900190045974568007 (expt -7 41))
(same? "expt of a bignum base" 2037035976334486086268445688409378161051468393665936250636140449354381299763336706183397376 (expt big 3))
(same? "sqrt of an exact square is exact" 515377520732011331036461129765621272702107522001 (sqrt (expt 3 200)))
(same? "sqrt of a non-square is a flonum" 5.153775207320113e+47 (sqrt (+ (expt 3 200) 1)))
(same? "max with a flonum is inexact" 1.2676506002282294e+30 (max big 1.0))
(same? "min of exact integers" -1267650600228229401496703205376 (min big (- big) 7))
(same? "floor of a bignum is itself" 1267650600228229401496703205376 (floor big))
(same? "round of a bignum is itself" -1267650600228229401496703205376 (round (- big)))
(same? "truncate of a bignum is itself" 1267650600228229401496703205376 (truncate big))

;; --- quotient, remainder, modulo, in every sign --------------------------
(same? "quotient +/+" 422550200076076467165567735127 (quotient 1267650600228229401496703205383 3))
(same? "remainder +/+" 2 (remainder 1267650600228229401496703205383 3))
(same? "modulo +/+" 2 (modulo 1267650600228229401496703205383 3))
(same? "quotient -/+" -422550200076076467165567735127 (quotient -1267650600228229401496703205383 3))
(same? "remainder -/+" -2 (remainder -1267650600228229401496703205383 3))
(same? "modulo -/+" 1 (modulo -1267650600228229401496703205383 3))
(same? "quotient +/-" -422550200076076467165567735127 (quotient 1267650600228229401496703205383 -3))
(same? "remainder +/-" 2 (remainder 1267650600228229401496703205383 -3))
(same? "modulo +/-" -1 (modulo 1267650600228229401496703205383 -3))
(same? "quotient -/-" 422550200076076467165567735127 (quotient -1267650600228229401496703205383 -3))
(same? "remainder -/-" -2 (remainder -1267650600228229401496703205383 -3))
(same? "modulo -/-" -2 (modulo -1267650600228229401496703205383 -3))
(same? "quotient +/+ (big divisor)" 1267650600228229401496703205376 (quotient 1606938044258990275541962092341162602522202993782792835301381 1267650600228229401496703205376))
(same? "remainder +/+ (big divisor)" 5 (remainder 1606938044258990275541962092341162602522202993782792835301381 1267650600228229401496703205376))
(same? "modulo +/+ (big divisor)" 5 (modulo 1606938044258990275541962092341162602522202993782792835301381 1267650600228229401496703205376))
(same? "quotient -/+ (big divisor)" -1267650600228229401496703205376 (quotient -1606938044258990275541962092341162602522202993782792835301381 1267650600228229401496703205376))
(same? "remainder -/+ (big divisor)" -5 (remainder -1606938044258990275541962092341162602522202993782792835301381 1267650600228229401496703205376))
(same? "modulo -/+ (big divisor)" 1267650600228229401496703205371 (modulo -1606938044258990275541962092341162602522202993782792835301381 1267650600228229401496703205376))
(same? "quotient +/- (big divisor)" -1267650600228229401496703205376 (quotient 1606938044258990275541962092341162602522202993782792835301381 -1267650600228229401496703205376))
(same? "remainder +/- (big divisor)" 5 (remainder 1606938044258990275541962092341162602522202993782792835301381 -1267650600228229401496703205376))
(same? "modulo +/- (big divisor)" -1267650600228229401496703205371 (modulo 1606938044258990275541962092341162602522202993782792835301381 -1267650600228229401496703205376))
(same? "an inexact divisor gives an inexact quotient" 3.1691265005705735e+29 (quotient big 4.0))
(assert-true "quotient by zero" (fails? (lambda () (quotient big 0))))
(assert-true "modulo by an exact zero" (fails? (lambda () (modulo big 0))))

;; --- gcd, lcm, parity ----------------------------------------------------
(same? "gcd" 1099511627776 (gcd big (expt 6 40)))
(same? "gcd of a negative" 1099511627776 (gcd (- big) (expt 10 40)))
(same? "lcm" 847544348798892439652940749688313000363032576 (lcm (expt 2 70) (expt 3 50)))
(same? "gcd with an inexact operand is inexact" 2.0 (gcd big 6.0))
(assert-true "even?" (even? big))
(assert-true "odd?" (odd? (+ big 1)))
(assert-false "even? of an odd negative" (even? (- -1 big)))

;; --- conversion to inexact rounds to nearest, ties to even ---------------
(same? "2^53 + 1 rounds to even, down" 9007199254740992.0 (inexact (+ (expt 2 53) 1)))
(same? "2^53 + 3 rounds to even, up" 9007199254740996.0 (inexact (+ (expt 2 53) 3)))
(same? "2^54 + 3 rounds up" 1.8014398509481988e+16 (inexact (+ (expt 2 54) 3)))
(same? "past the halfway point by a far bit (sticky)" 1.2676506002282297e+30 (inexact (+ (expt 2 100) (expt 2 47) 1)))
(same? "exactly halfway, odd mantissa: up" 1.26765060022823e+30 (inexact (+ (expt 2 100) (expt 2 47) (expt 2 48))))
(same? "a negative bignum" -9007199254740996.0 (inexact (- (+ (expt 2 53) 3))))
(same? "the largest double" 1.7976931348623157e+308 (inexact (- (expt 2 1024) (expt 2 971))))
(same? "halfway above the largest double rounds to infinity" (/ 1.0 0.0) (inexact (- (expt 2 1024) (expt 2 970))))
(same? "exact of 1e300 is its exact value" 1000000000000000052504760255204420248704468581108159154915854115511802457988908195786371375080447864043704443832883878176942523235360430575644792184786706982848387200926575803737830233794788090059368953234970799945081119038967640880074652742780142494579258788820056842838115669472196386865459400540160 (exact 1e300))
(same? "exact of -2^80 as a flonum" -1208925819614629174706176 (exact (- (expt 2.0 80))))
(same? "+ with a flonum is inexact" 1.2676506002282294e+30 (+ big 0.5))
(same? "* with a flonum is inexact" 1.901475900342344e+30 (* 1.5 big))

;; --- comparison is exact, so = and < are transitive (R7RS 6.2.6) ---------
(assert-true "the R7RS example: (- (inexact big) 1) = (inexact big), in floating point" (= (- (inexact (expt 2 1000)) 1) (inexact (expt 2 1000))))
(assert-false "but (inexact big) is not = (+ big 1)" (= (inexact (expt 2 1000)) (+ (expt 2 1000) 1)))
(assert-true "(inexact big) = big" (= (inexact (expt 2 1000)) (expt 2 1000)))
(assert-true "< against a flonum just below" (< (inexact (expt 2 100)) (+ (expt 2 100) 1)))
(assert-false "a bignum is not = to a flonum with a fraction" (= (expt 2 48) 281474976710656.5))
(assert-true "and is < it" (< (expt 2 48) 281474976710656.5))
(assert-true "and the next bignum is > it" (> (+ (expt 2 48) 1) 281474976710656.5))
(assert-true "negative: < the flonum just above" (< (- (+ (expt 2 48) 1)) -281474976710656.5))
(assert-true "a bignum < +inf.0" (< big (/ 1.0 0.0)))
(assert-true "a negative bignum > -inf.0" (> (- big) (/ -1.0 0.0)))
(assert-false "nothing is = to a NaN" (= big (- (/ 1.0 0.0) (/ 1.0 0.0))))
(assert-true "a chain" (< -1e300 (- big) -5 0 5 big 1e300))
(assert-true "<= with equal bignums" (<= big (expt 2 100) (+ big 1)))

;; --- equivalence and lookup: bignums by value ----------------------------
(assert-true "eqv? of equal bignums" (eqv? big (expt 2 100)))
(assert-false "eqv? of a bignum and its flonum" (eqv? big (inexact big)))
(assert-true "equal? inside lists" (equal? (list big 1) (list (expt 2 100) 1)))
(assert-true "memv" (pair? (memv (expt 2 100) (list 1 big 2))))
(assert-true "assv" (pair? (assv (expt 2 100) (list (cons big 'x)))))
(assert-equal "case matches a bignum" 'found (case (expt 2 100) ((1267650600228229401496703205376) 'found) (else 'not)))
(define bm (map-copy {}))
(map-set! bm (expt 2 100) 'a)
(assert-equal "a map finds a bignum key by value" 'a (map-ref bm (* (expt 2 50) (expt 2 50)) 'missing))
(assert-equal "and not its negation" 'missing (map-ref bm (- (expt 2 100)) 'missing))
(define bm2 (map-copy {}))
(let loop ((i 0)) (if (< i 100) (begin (map-set! bm2 (+ (expt 2 80) i) i) (loop (+ i 1)))))
(assert-equal "and once the map is indexed" 57 (map-ref bm2 (+ (expt 2 80) 57) 'missing))
(map-set! bm2 (+ (expt 2 80) 57) 'again)
(assert-equal "setting an equal key replaces, not adds" 100 (map-count bm2))

;; --- the bitwise family and ash (SRFI 151: two's complement, any width) ----
(same? "and" 0 (bitwise-and big (- big 1)))
(same? "and with a negative" 1329226728134315644674405563577139200 (bitwise-and (- big) (- (expt 2 120) 1)))
(same? "ior" 1267650600228229401496703217721 (bitwise-ior big 12345))
(same? "xor of a negative" -1267650600228229401496703205375 (bitwise-xor (- big) 1))
(same? "xor of two negatives" 2502796715308036305194908971943975 (bitwise-xor (- big) (- (expt 3 70))))
(same? "not" -1267650600228229401496703205377 (bitwise-not big))
(same? "ash left" 4820814132776970826625886277023487807566608981348378505904128 (ash 3 200))
(same? "ash right" 4 (ash big -98))
(same? "ash right of a negative floors" -3 (ash (- (+ big 1)) -99))
(same? "ash right past every bit of a negative" -1 (ash (- big) -500))
(same? "ash by a huge negative count" 0 (ash big (- (expt 2 40))))
(same? "u32-wrap takes the low 32 bits" 5u (u32-wrap (+ big 5)))
(same? "u32-wrap of a negative bignum" 0u (u32-wrap (- big)))

;; --- predicates ----------------------------------------------------------
(assert-true "number?" (number? big))
(assert-true "integer?" (integer? big))
(assert-true "exact?" (exact? big))
(assert-true "exact-integer?" (exact-integer? big))
(assert-true "rational?" (rational? big))
(assert-false "inexact?" (inexact? big))
(assert-true "finite?" (finite? big))
(assert-false "zero?" (zero? big))
(assert-true "negative?" (negative? (- big)))

;; --- the math library takes a bignum as a real ---------------------------
(assert-true "log of a bignum past the double range is finite" (< (abs (- (log (expt 10 400)) (* 400 (log 10)))) 1e-9))
(assert-true "sin of a bignum is a number" (real? (sin big)))
(assert-true "exp of a small bignum's log" (< (abs (- (exp (log big)) (inexact big))) (* 1e-12 (inexact big))))

;; --- sizes vxs refuses rather than attempts ------------------------------
(assert-true "expt past 2^27 bits" (fails? (lambda () (expt 3 (expt 2 30)))))
(assert-true "expt to a bignum power" (fails? (lambda () (expt 2 big))))
(assert-true "ash left past 2^27 bits" (fails? (lambda () (ash 1 (expt 2 40)))))
(assert-equal "0, 1 and -1 to a bignum power need no digits" '(0 1 -1) (list (expt 0 big) (expt 1 big) (expt -1 (+ big 1))))

(suite-summary)
