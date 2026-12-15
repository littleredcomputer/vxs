;;----------------------------------------------------------------------
;; Do the interpreter, AOT and wasm agree? The Scheme half of
;; testcases/test_backends.js, which starts this and runs the back ends.
;;
;; This side generates the programs (testcases/programs.scm) and shrinks a
;; failing one, with lib/vxs/prop.scm's falsify; node runs each program three
;; ways and says whether they agreed. They talk over this process's stdin
;; and stdout, a line at a time:
;;
;;   node: (path seed examples)     once, first
;;   us:   run                      the program is in the file at path
;;   node: #t | rejected | "why"    agreed; timed out; or what differed
;;   us:   final                    the shrunk program is in the file
;;   node: #t
;;   us:   done <falsify's result>
;;
;; A program goes through a file, not a line, because write puts a string's
;; newlines into it as they are.
;;----------------------------------------------------------------------

(load "testcases/programs.scm")

(define (ask! message)
  (display message) (newline) (flush-output-port)
  (let ((reply (read)))
    (if (eof-object? reply) (exit 2))
    reply))

(define config (ask! "ready"))
(define program-path (car config))

(define (text x) (call-with-output-string (lambda (p) (write x p))))

(define (read-all path)
  (call-with-input-file path
    (lambda (p)
      (let loop ((acc '()))
        (let ((x (read p)))
          (if (eof-object? x) (reverse acc) (loop (cons x acc))))))))

(define (save! forms)
  (with-output-to-file program-path
    (lambda () (for-each (lambda (f) (write f) (newline)) forms))))

;; The property. Every back end reads the program from the text written
;; here, so that text must read back as the forms it was written from, or
;; they would all agree about some other program.
(define (agree? forms)
  (save! forms)
  (if (not (string=? (text forms) (text (read-all program-path))))
      (error "write then read changed the program"))
  (let ((verdict (ask! "run")))
    (cond ((eq? verdict #t) #t)
          ((eq? verdict 'rejected) (assume #f))
          (else (error (string-append "back ends differ: " verdict))))))

(define result
  (parameterize ((prop-seed (cadr config))
                 (prop-examples (caddr config))
                 (prop-shrink-budget 300))   ; each call is an AOT compile, ~0.5 s
    (falsify program agree?)))

(if (and (pair? result) (eq? (car result) 'falsified))
    (begin
      (save! (cadr (assq 'args (cdr result))))
      (ask! "final")))

(display "done ")
(write result)
(newline)
(flush-output-port)
