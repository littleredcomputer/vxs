;; What an AOT binary rebuilds from C++ text, and a top-level touch: make
;; test-aot compiles this and diffs it against the interpreter. Each line
;; is something testcases/test_backends.js found, or the same kind of thing.

;; Doubles: -0.0 came back as 0.0, written as the int literal -0.
(write (list -0.0 5e-324 -5e-324 2.2250738585072014e-308 1.7976931348623157e308
             0.1 +inf.0 -inf.0 +nan.0))
(newline)

(write (list 1/3 -7/2 123456789012345678901234567890 -340282366920938463463374607431768211457
             'sym :kw #\a #\space #\" #\\ "q\"b\\s" "tab\there"))
(newline)

;; Machine numbers, rebuilt from their 64 bits.
(write (list 7u 0u 4294967295u -3i32 -2147483648i32 2147483647i32
             1.5f -0f 1e-45f 3.4028235e38f 0.1f +inf.0f -inf.0f +nan.0f))
(newline)

;; An m31 element has no read syntax, so a macro makes the constant.
(defmacro (an-m31) (m31 -1))
(write (list (an-m31) (* (an-m31) (an-m31))))
(newline)

;; Constants the reader cannot write, computed by a macro: a NUL, which
;; ended the C++ literal, and bytes outside ASCII.
(defmacro (odd-string)
  (string #\a (integer->char 0) #\b (integer->char 7) (integer->char 200) #\7))
(write (map char->integer (string->list (odd-string))))
(newline)

;; A touch at top level: the binary stepped its fiber once, so it ended
;; here, printing nothing more and exiting 0.
(write (touch (future (+ 1 2))))
(newline)
(write (list (touch (future (touch (future 'nested)))) 'after))
(newline)
