;; This harness once picked its reference-output directory (good/,
;; vx-good/, c-good/, w32-good/) by probing scheme-implementation-type/
;; -platform — a relic of targeting SCM, VxWorks, and Win32 builds
;; alongside our own. One engine, one set of reference files now.
(define gf-prefix "good/")

;; some of our testcases use notation like 'bitwise-and' for 'logand';
;; we supply the needed bindings

(define bitwise-and logand)
(define bitwise-not lognot)

;; The lines of an open file, each without spaces or tabs at its end, and with no empty lines at the end of
;; the file. The repository's hooks trim the reference files, and some programs print a space at the end
;; of a line, so the comparison ignores both.
(define (trimmed-lines port)
  (define (trim chars)                          ; chars is the line, last char first
    (let loop ((cs chars))
      (if (and (pair? cs) (memv (car cs) '(#\space #\tab #\return)))
          (loop (cdr cs))
          (list->string (reverse cs)))))
  (let loop ((line '()) (lines '()))
    (let ((c (read-char port)))
      (cond ((eof-object? c)
             (let drop ((ls (cons (trim line) lines)))
               (if (and (pair? ls) (string=? (car ls) "")) (drop (cdr ls)) (reverse ls))))
            ((char=? c #\newline) (loop '() (cons (trim line) lines)))
            (else (loop (cons c line) lines))))))

(define (file=? f1 f2)                          ; compare two open files, line by line
  (equal? (trimmed-lines f1) (trimmed-lines f2)))

(define testcases '("r4rstest" "pi" "scheme" "dynamic" "earley" "maze"
                    "dderiv" "boyer" "puzzle" "ack" "sieve" "cf" "series"
                    "amb"))

(define (run-testcase t)                        ; run one testcase
  (gc)                                          ; give each test a clean start
  (let* ((infile   (string-append t ".scm"))
	 (outfile  (string-append t ".out"))
	 (goodfile (string-append gf-prefix t ".good"))
	 (result
	  (time (lambda ()
		  (with-output-to-file outfile
		    (lambda () (load infile))))))
	 (ok (file=? (open-input-file outfile)   ; compare it with good output
		     (open-input-file goodfile))))
    (cons ok (car result))))                     ; return (pass? . elapsed time)

(let ((total-time 0.0)
      (any-failed? #f))
  (for-each                                       ; run all testcases
   (lambda (testcase)
     (let ((result (run-testcase testcase)))
       (if (car result)
	   (begin
	     (display "PASS: ")
	     (display (cdr result))
	     (display " ")
	     (set! total-time (+ total-time (cdr result))))
	   (begin
	     (display "FAIL: ")
	     (set! any-failed? #t)))
       (display testcase)
       (newline)))
   testcases)
  (display "total time: ")
  (display total-time)
  (newline)
  ;; A nonzero exit is what lets `make test` (or any other CI-shaped
  ;; caller) actually notice a regression here — PASS/FAIL lines alone
  ;; are only useful to a human watching the terminal.
  (if any-failed? (exit 1)))
