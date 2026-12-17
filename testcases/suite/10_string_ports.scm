;;----------------------------------------------------------------------
;; Layer 10: string ports and format
;;
;; The idiomatic Scheme answer to building a string incrementally, and the
;; right substrate for generating source text (WGSL, shortly). The point
;; of a string PORT rather than a StringBuilder-style object is that it
;; needs no new API: display, write, newline, write-char and any user
;; procedure that already takes a port argument work on it unchanged.
;;
;; format is deliberately four directives — ~a ~s ~% ~~ — and not Common
;; Lisp's FORMAT. The iteration directive (~{~^~}) is genuinely useful for
;; emitting comma-separated argument lists and is also the thin end of a
;; write-only mini-language; a `join` in Scheme reads better.
;;----------------------------------------------------------------------

(load "testcases/test_framework.scm")

(test-suite "10_string_ports: string ports, format, source emission")

;; --- accumulation -------------------------------------------------------

(define p (open-output-string))
(display "hello" p)
(display " " p)
(display "world" p)
(assert-equal "display accumulates into a string port"
              "hello world" (get-output-string p))

;; Reading is non-destructive and the port stays open: a caller that peeks
;; mid-build should not silently truncate what it is building.
(display "!" p)
(assert-equal "port remains writable after get-output-string"
              "hello world!" (get-output-string p))
(assert-equal "get-output-string is repeatable"
              "hello world!" (get-output-string p))

(assert-equal "a fresh string port is empty"
              "" (get-output-string (open-output-string)))

;; --- every existing writer targets it, with no new API ------------------

(define q (open-output-string))
(write "quoted" q)
(newline q)
(write-char #\x q)
(display 42 q)
(assert-equal "write / newline / write-char / display all work on a port"
              "\"quoted\"\nx42" (get-output-string q))

;; --- format -------------------------------------------------------------

(assert-equal "~a displays"                "v = 42"     (format "v = ~a" 42))
(assert-equal "~s writes"                  "s = \"hi\"" (format "s = ~s" "hi"))
(assert-equal "~a renders a string bare"   "hi"         (format "~a" "hi"))
(assert-equal "~% is a newline"            "a\nb"       (format "a~%b"))
(assert-equal "~~ is a literal tilde"      "100~"       (format "100~~"))
(assert-equal "no directives is identity"  "plain"      (format "plain"))
(assert-equal "several directives in order"
              "let x = a * b;\n"
              (format "let ~a = ~a * ~a;~%" 'x 'a 'b))
;; Unknown directives and missing arguments pass through rather than
;; aborting: a half-written format string during live editing should show
;; you what you typed, not kill the fiber emitting a shader.
(assert-equal "unknown directive passes through verbatim" "~q" (format "~q"))
(assert-equal "missing arguments are skipped, not fatal"  "x=" (format "x=~a"))

(define r (open-output-string))
(format r "fn ~a() {~%" 'main)
(format r "  return ~a;~%" 42)
(format r "}~%")
(assert-equal "format writes to a leading port argument"
              "fn main() {\n  return 42;\n}\n" (get-output-string r))

;; --- rebinding the current output port ----------------------------------

(assert-equal "with-output-to-string captures default output"
              "captured 7"
              (with-output-to-string (lambda () (display "captured ") (display 7))))

(assert-equal "with-output-to-string restores the port when the thunk raises"
              'raised
              (guard (e (#t 'raised))
                (with-output-to-string (lambda () (display "x") (error "boom")))))
(assert-equal "default output still works after a raised thunk"
              "still fine"
              (with-output-to-string (lambda () (display "still fine"))))

(assert-equal "nested with-output-to-string"
              "outer[inner]"
              (with-output-to-string
                (lambda ()
                  (display "outer")
                  (display (string-append
                            "[" (with-output-to-string (lambda () (display "inner"))) "]")))))

(assert-equal "call-with-output-string"
              "3 items"
              (call-with-output-string (lambda (port) (format port "~a items" 3))))

;; --- input string ports -------------------------------------------------

(define ip (open-input-string "(a b c) 42"))
(assert-equal "read a form from a string port"  '(a b c) (read ip))
(assert-equal "read the next form"              42       (read ip))

;; --- the use this exists for --------------------------------------------

(define (emit-fn port name body-lines)
  (format port "fn ~a() {~%" name)
  (for-each (lambda (l) (format port "  ~a~%" l)) body-lines)
  (format port "}~%"))

(assert-equal "emitting a source function"
              "fn drift() {\n  let a = 1;\n  let b = 2;\n  return a + b;\n}\n"
              (call-with-output-string
                (lambda (port)
                  (emit-fn port 'drift '("let a = 1;" "let b = 2;" "return a + b;")))))

;; --- port predicates ----------------------------------------------------
;; port? is the direction-agnostic one. Only input-port? and output-port?
;; existed for a long time, so "is this a port at all" had to be spelled
;; (or (input-port? x) (output-port? x)).

(define op (open-output-string))
(assert-equal "port? accepts an output port" #t (port? op))
(assert-equal "port? accepts an input port"  #t (port? (open-input-string "x")))
(assert-equal "port? rejects a non-port"     #f (port? 42))
(assert-equal "port? rejects a string"       #f (port? "not a port"))
(assert-equal "port? accepts the current output port" #t (port? (current-output-port)))

(assert-equal "output-port? is direction-sensitive" #f
              (output-port? (open-input-string "x")))
(assert-equal "input-port? is direction-sensitive" #f (input-port? op))

;; flush-output-port is a no-op on a port that does not buffer, and must
;; not disturb what has already been written.
(define fp (open-output-string))
(display "before" fp)
(flush-output-port fp)
(display "/after" fp)
(assert-equal "flush-output-port leaves buffered content alone"
              "before/after" (get-output-string fp))

;; --- read: a long list does not cost a stack frame per element ----------
;; quote_materialize, which read applies to each datum, copied a list by
;; recursing on its cdr: one C++ frame per element. The WASM stack (64 KB)
;; overflowed on a few hundred elements; this list needs far more than the
;; native 8 MB stack under the old recursion.
(define long-list-text
  (let ((out (open-output-string)))
    (write-char #\( out)
    (do ((i 0 (+ i 1))) ((= i 200000)) (display i out) (write-char #\space out))
    (write-char #\) out)
    (get-output-string out)))
(define long-list (read (open-input-string long-list-text)))
(assert-equal "read gives back a 200,000-element list" 200000 (length long-list))
(assert-equal "with its last element in place" 199999 (list-ref long-list 199999))
;; Release both, so that later layers under --gc-stress do not mark 200,000 cells per collection.
(set! long-list #f)
(set! long-list-text #f)
;; A dotted tail that is a vector or a map literal is materialized as one.
(assert-true "a dotted vector tail is a vector" (vector? (cdr (read (open-input-string "(a . [1 2])")))))
(assert-equal "and the list before it is kept" '(a b) (let ((x (read (open-input-string "(a b . [1])")))) (list (car x) (cadr x))))

;; --- read takes one datum and no more ------------------------------------
;; It used to take in the rest of the port and seek back, which a pipe
;; cannot do; now it takes characters only until the datum is complete.
;; These are the cases where "complete" takes some knowing.
(define (read-all text)
  (let ((p (open-input-string text)))
    (let loop ((acc '()))
      (let ((x (read p)))
        (if (eof-object? x) (reverse acc) (loop (cons x acc)))))))
(assert-equal "lists, strings and chars that hold brackets, and a comment"
              '((a #\) "s)" [1 2]) b)
              (read-all "(a #\\) \"s)\" ; c)\n [1 2]) b"))
(assert-equal "quote prefixes, vectors and atoms"
              '('q `(a ,b ,@c) [1 2] x 42 "a\"b" #\A)
              (read-all "'q `(a ,b ,@c) #(1 2) x 42 \"a\\\"b\" #\\x41"))
;; Apart: equal? does not yet compare maps (decision 10).
(assert-equal "a map, and what follows it"
              '(1 next)
              (let ((xs (read-all "{:a 1}next"))) (list (map-ref (car xs) :a) (cadr xs))))
(assert-equal "an atom ends at a delimiter, which the next read starts from"
              '(foo (bar))
              (read-all "foo(bar)"))
(assert-equal "whitespace and a comment after the last datum are end of file"
              '(1)
              (read-all "1  ; nothing more\n  "))
(assert-equal "read leaves the rest of the line for read-char"
              #\space
              (let ((p (open-input-string "abc rest"))) (read p) (read-char p)))

;; --- read-line --------------------------------------------------------------
(define lines (open-input-string "one\r\ntwo\n\nlast"))
(assert-equal "read-line drops \\n and \\r\\n, keeps an empty line, and ends with eof"
              '("one" "two" "" "last" #t)
              (list (read-line lines) (read-line lines) (read-line lines) (read-line lines)
                    (eof-object? (read-line lines))))

;; --- R7RS character and string syntax --------------------------------------
(assert-equal "#\\x41 is A, by its hex code" #\A #\x41)
(assert-equal "#\\x alone is still x" 120 (char->integer #\x))
(assert-equal "R7RS's names"
              '(7 8 127 27 0 32 10 9 13)
              (map char->integer (list #\alarm #\backspace #\delete #\escape #\null
                                       #\space #\newline #\tab #\return)))
(assert-equal "a string's \\x escape is a code point, put in as UTF-8"
              '(65 206 187)
              (map char->integer (string->list "\x41;\x3bb;")))
(assert-equal "and \\a, \\b and \\|" '(7 8 124) (map char->integer (string->list "\a\b\|")))
(assert-equal "a backslash at the end of a line joins it to the next"
              "ab" "a\
                     b")
(for-each (lambda (text)
            (assert-true (string-append "reading " text " is an error")
                         (fails? (lambda () (read (open-input-string text))))))
          '("#\\ab" "#\\x100" "\"\\x41\"" "\"\\xd800;\"" "\"\\x;\""))
;; Every byte, written as a char and read back.
(assert-true "write then read gives back every char"
             (let loop ((i 0))
               (or (= i 256)
                   (let ((c (integer->char i)))
                     (and (eqv? c (read (open-input-string (call-with-output-string
                                                             (lambda (p) (write c p))))))
                          (loop (+ i 1)))))))
(assert-equal "a control char is written by name or hex code"
              "(#\\alarm #\\x1f #\\xc8)"
              (call-with-output-string
                (lambda (p) (write (list (integer->char 7) (integer->char 31) (integer->char 200)) p))))

;; display writes strings and characters as their contents wherever they
;; appear, not only at the top (R7RS 6.13.3), and machine numbers without
;; their suffix. It used to quote a string inside a list.
(define (shown x) (call-with-output-string (lambda (p) (display x p))))
(assert-equal "display of a list shows its strings bare" "(1 a b)" (shown (list 1 "a" #\b)))
(assert-equal "and of a vector" "[v c]" (shown (vector "v" #\c)))
(assert-equal "and of a map" "{:k m}" (shown {:k "m"}))
(assert-equal "nested" "((a) [b])" (shown (list (list "a") (vector "b"))))
(assert-equal "machine numbers inside lose their suffix" "(2 -3 1.5)" (shown (list 2u -3i32 1.5f)))
(assert-equal "a string's own quotes are its contents" "(say \"hi\")" (shown (list "say" "\"hi\"")))
(assert-equal "write is as before" "(1 \"a\" #\\b 2u)"
              (call-with-output-string (lambda (p) (write (list 1 "a" #\b 2u) p))))

;; --- write labels cycles, as R7RS write does -------------------------------
(define (written-cycle x) (call-with-output-string (lambda (p) (write x p))))
(define circular (list 1 2 3))
(set-cdr! (cddr circular) circular)
(assert-equal "a circular list is labelled where it starts" "#0=(1 2 3 . #0#)" (written-cycle circular))
(define holds-itself (list 'a 'b))
(set-car! (cdr holds-itself) holds-itself)
(assert-equal "a list that holds itself" "#0=(a #0#)" (written-cycle holds-itself))
(define tail-loop (list 1 2))
(set-cdr! (cdr tail-loop) (cdr tail-loop))
(assert-equal "a cycle in the tail labels the tail" "(1 . #0=(2 . #0#))" (written-cycle tail-loop))
(define v (vector 1 2))
(vector-set! v 1 v)
(assert-equal "a vector that holds itself" "#0=[1 #0#]" (written-cycle v))
(define m (make-map))
(map-set! m 'self m)
(assert-equal "a map that holds itself" "#0={self #0#}" (written-cycle m))
(define-record-type <cyclic-box> (cyclic-box x) cyclic-box? (x cyclic-box-x set-cyclic-box-x!))
(define b (cyclic-box 1))
(set-cyclic-box-x! b b)
(assert-equal "a record that holds itself" "#0=#<cyclic-box #0#>" (written-cycle b))
(define two (list 'x))
(assert-equal "sharing that is no cycle prints as often as it occurs" "((x) (x))"
              (written-cycle (list two two)))
(define pair-cycle (list (list 'a)))
(set-cdr! (car pair-cycle) pair-cycle)
(assert-equal "two cycles' labels count up" "#0=((a . #0#))" (written-cycle pair-cycle))
(define long (let loop ((i 0) (acc '())) (if (= i 200000) acc (loop (+ i 1) (cons i acc)))))
(assert-equal "a long list costs no C++ frames to look over" 200000
              (string-length (let ((s (written-cycle (list long)))) (substring s 0 200000))))

(suite-summary)
