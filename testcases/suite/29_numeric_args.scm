;;----------------------------------------------------------------------
;; Layer 29: numeric arguments are checked, never defaulted
;;
;; Value::as_real() used to answer 0.0, and as_int() 0, for anything that
;; was not a number. Every primitive that unboxed an argument without
;; asking first therefore turned a typo into a plausible answer: the first
;; element of a list, the origin of a canvas, a decimal string where a hex
;; one was asked for. Some sites checked for an int and fell through to
;; as_double(), which ASSERTS, so the same typo there aborted the VM.
;;
;; Now the unboxers refuse a non-number outright, and primitives read their
;; numbers through vxs_real_arg / vxs_index_arg / vxs_count_arg (vx_vm.h),
;; which report a contract violation. Those helpers are also where bignums
;; and rationals will be learned, so this layer is the safety net under the
;; numeric tower: when is_number() grows, nothing here may start defaulting.
;;
;; fails? is defined in layer 01.
;;----------------------------------------------------------------------

(test-suite "29_numeric_args: numeric arguments are checked, never defaulted")

(define an-infinity +inf.0)

;; --- lists ------------------------------------------------------------
(assert-true "list-ref refuses a symbol index (it was the first element)"
             (fails? (lambda () (list-ref '(a b c) 'k))))
(assert-true "list-ref refuses a fractional index (1.5 was 1)"
             (fails? (lambda () (list-ref '(a b c) 1.5))))
(assert-true "list-ref refuses a negative index"
             (fails? (lambda () (list-ref '(a b c) -1))))
(assert-true "list-ref refuses a whole inexact index: an index is exact (R7RS)"
             (fails? (lambda () (list-ref '(a b c) 1.0))))
(assert-true "list-tail refuses a string count (it was the whole list)"
             (fails? (lambda () (list-tail '(a b c) "x"))))
(assert-equal "list-tail still works" '(c) (list-tail '(a b c) 2))

;; --- characters -------------------------------------------------------
(assert-true "integer->char refuses a symbol (it was #\\nul)"
             (fails? (lambda () (integer->char 'a))))
(assert-true "integer->char refuses a code past 8 bits (300 wrapped to 44)"
             (fails? (lambda () (integer->char 300))))
(assert-equal "integer->char still works" #\A (integer->char 65))

;; --- vectors ----------------------------------------------------------
(define v3 (vector 1 2 3))
(assert-true "vector-ref refuses a symbol index (it was element 0)"
             (fails? (lambda () (vector-ref v3 'x))))
(assert-true "vector-ref refuses a fractional index"
             (fails? (lambda () (vector-ref v3 1.5))))
(assert-true "vector-ref refuses an infinite index"
             (fails? (lambda () (vector-ref v3 an-infinity))))
(assert-true "vector-ref refuses a whole inexact index" (fails? (lambda () (vector-ref v3 1.0))))
(assert-true "and an exact ratio" (fails? (lambda () (vector-ref v3 (/ 1 2)))))
(assert-true "make-vector refuses an inexact count" (fails? (lambda () (make-vector 2.0))))
(assert-true "vector-set! refuses a symbol index (it set element 0)"
             (fails? (lambda () (vector-set! v3 'x 9))))
(assert-equal "and element 0 is untouched" 1 (vector-ref v3 0))

;; --- strings ----------------------------------------------------------
(assert-true "string-ref refuses an index past the end (it was #\\nul)"
             (fails? (lambda () (string-ref "abc" 5))))
(assert-true "string-ref refuses a symbol index"
             (fails? (lambda () (string-ref "abc" 'x))))
(assert-true "string-ref refuses a non-string"
             (fails? (lambda () (string-ref 'abc 0))))
(assert-equal "string-ref still works" #\b (string-ref "abc" 1))
(define s3 (make-string 3 #\a))
(assert-true "string-set! refuses an index past the end (it did nothing)"
             (fails? (lambda () (string-set! s3 7 #\z))))
(assert-true "string-set! refuses a non-character (it did nothing)"
             (fails? (lambda () (string-set! s3 0 65))))
(assert-equal "and the string is untouched" "aaa" s3)
(assert-true "make-string refuses a symbol length (it was empty)"
             (fails? (lambda () (make-string 'n #\a))))
(assert-equal "make-string still works" "zz" (make-string 2 #\z))

;; --- number->string ---------------------------------------------------
(assert-true "number->string refuses a symbol radix (it answered in decimal)"
             (fails? (lambda () (number->string 255 'hex))))
(assert-true "number->string refuses radix 1"
             (fails? (lambda () (number->string 255 1))))
(assert-equal "number->string in radix 16 still works" "ff" (number->string 255 16))

;; --- byte views and records -------------------------------------------
(assert-true "bytes-view refuses a string offset (it was 0)"
             (fails? (lambda () (bytes-view (make-bytes 16) :u32 "4"))))
(assert-true "bytes-view refuses a negative stride"
             (fails? (lambda () (bytes-view (make-bytes 16) :u32 0 -4))))

;; --- random streams and reductions ------------------------------------
(assert-true "rng-make refuses a negative seed (the cast was undefined)"
             (fails? (lambda () (rng-make 0 -1 0))))
(assert-true "rng-make refuses a fractional stream"
             (fails? (lambda () (rng-make 0 1 2.5))))
(define ys4 (bytes-view (make-bytes 16) :f32))
(assert-true "rng-fill-normal! refuses a symbol start"
             (fails? (lambda () (rng-fill-normal! (rng-make 0 9 0) ys4 's 2 0.0 1.0))))
(assert-true "logsumexp refuses a string count"
             (fails? (lambda () (logsumexp ys4 0 "4"))))
(assert-true "logpdf-sum-flip refuses a symbol probability"
             (fails? (lambda () (logpdf-sum-flip ys4 0 4 'p))))

(suite-summary)
