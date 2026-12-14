;;----------------------------------------------------------------------
;; Layer 35: R7RS's number syntax, for the reader and string->number
;;
;; One parser (vxs_parse_number) decides what text is a number, for the
;; reader and for string->number alike: R7RS 7.1.1's grammar for the real
;; numbers. Before, the reader took decimal integers itself and handed any
;; other token to strtod, so inf, nan, -inf and 0x10 were numbers and
;; #x10 and 1/3 were symbols; and 1e500 read as an infinity.
;;
;; Three outcomes: a number; no number, so the reader makes a symbol and
;; string->number gives #f; or a number by the grammar with no value vxs
;; can hold (1e500, 1/0, #e+inf.0), a read error, and #f from
;; string->number, which is asked rather than told.
;;
;; same? is eqv?, so exactness is checked along with value.
;;----------------------------------------------------------------------

(test-suite "35_number_syntax: R7RS's number grammar")

(define (same? name expected actual)
  (assert-true name (eqv? expected actual)))
(define (reads text) (read (open-input-string text)))

;; --- integers and ratios: exact -----------------------------------------
(same? "a ratio literal" (/ 1 3) 1/3)
(same? "is reduced" (/ 3 2) 6/4)
(same? "to an integer when it can be" 2 4/2)
(same? "the sign goes on the numerator" (- (/ 3 2)) -6/4)
(same? "a ratio past the fixnums" (/ (expt 2 100) 3) 1267650600228229401496703205376/3)
(assert-true "1/-2 is no number" (symbol? '1/-2))
(assert-true "nor is 1/2/3" (symbol? '1/2/3))
(assert-true "nor /2" (symbol? '/2))

;; --- prefixes ----------------------------------------------------------
(same? "#x" 255 #xff)
(same? "#X and upper-case digits" 255 #XFF)
(same? "#b" -5 #b-101)
(same? "#o" 15 #o17)
(same? "#d" 10 #d10)
(same? "a hex ratio" (/ 3 16) #x3/10)
(same? "#e#x" 16 #e#x10)
(same? "#x#e: either order" 16 #x#e10)
(same? "#i of an integer" 5.0 #i5)
(same? "#i of a ratio, the nearest double" 0.1 #i1/10)
(same? "#i#x of a ratio: a binary fraction exactly" 0.1875 #i#x3/10)
(same? "#e of a decimal is the decimal written, 11/10" 11/10 #e1.1)
(same? "not the double nearest 1.1" #f (eqv? #e1.1 (exact 1.1)))
(same? "#e with an exponent" 3/2000 #e1.5e-3)
(same? "#e of a large exponent" (expt 10 30) #e1e30)
(same? "#e-0.0 is exact 0" 0 #e-0.0)

;; --- decimals: inexact, radix 10 only ------------------------------------
(same? "a leading point" 0.5 .5)
(same? "signed" -0.5 -.5)
(same? "a trailing point" 1.0 1.)
(same? "with an exponent" 100.0 1.e2)
(same? "upper-case E" 6.02e23 6.02E23)
(same? "negative zero" -0.0 -0.0)
(same? "underflow rounds to zero, the nearest double" 0.0 1e-400)
(same? "the smallest subnormal" 5e-324 4.9406564584124654e-324)
(same? "the largest double" (inexact (- (expt 2 1024) (expt 2 971))) 1.7976931348623157e308)

;; --- infinities and NaN ---------------------------------------------------
(same? "+inf.0" (/ 1.0 0.0) +inf.0)
(same? "-inf.0" (/ -1.0 0.0) -inf.0)
(assert-true "+nan.0" (nan? +nan.0))
(assert-true "-nan.0 is a NaN too" (nan? -nan.0))
(assert-equal "they print as they read" "(+inf.0 -inf.0 +nan.0)"
              (let ((p (open-output-string))) (write (list +inf.0 -inf.0 +nan.0) p) (get-output-string p)))
(assert-equal "number->string writes them so" "-inf.0" (number->string -inf.0))

;; --- what strtod read and R7RS does not: symbols now ----------------------
(for-each (lambda (text)
            (assert-true (string-append text " is a symbol") (symbol? (reads text))))
          '("inf" "-inf" "+inf" "nan" "+nan" "infinity" "0x10" "1e" "1e+" "1+" "+5a"
            "-inf.0x" "+inf.1" "-" "+" "..." "->x" ".e1" "+.e1"))

;; --- a number with no value: an error -------------------------------------
(for-each (lambda (text)
            (assert-true (string-append "reading " text " is an error") (fails? (lambda () (reads text))))
            (assert-false (string-append "while (string->number \"" text "\") is #f")
                          (string->number text)))
          '("1e500" "-1e309" "1/0" "#x-1/0" "#e+inf.0" "#e-nan.0" "#i1e400" "#e1e100000000"))
(for-each (lambda (text)
            (assert-true (string-append "reading " text " is an error") (fails? (lambda () (reads text))))
            (assert-false (string-append "while (string->number \"" text "\") is #f") (string->number text)))
          '("#xZZ" "#e" "#x1.5" "#x#x1" "#e#i1"))
(assert-equal "a read error takes the bad datum, and the next read goes on after it"
              'after
              (let ((p (open-input-string "1e500 after")))
                (and (fails? (lambda () (read p))) (read p))))

;; --- string->number -----------------------------------------------------------
(same? "a radix argument is the default" 255 (string->number "ff" 16))
(same? "which a prefix overrides" 10 (string->number "#d10" 16))
(same? "a ratio" 1/3 (string->number "1/3"))
(same? "a hex ratio" 255/16 (string->number "ff/10" 16))
(same? "#e of a decimal" 5/4 (string->number "#e1.25"))
(same? "an infinity" -inf.0 (string->number "-inf.0"))
(for-each (lambda (text)
            (assert-false (string-append "(string->number \"" text "\") is #f") (string->number text)))
          '("" "." "inf" "nan" "0x10" " 1" "1 " "1.5e" "abc"))
(assert-false "a decimal in radix 16 is #f" (string->number "1.5" 16))

(suite-summary)
