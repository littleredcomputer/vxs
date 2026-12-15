;;----------------------------------------------------------------------
;; vxs Ground-Up Test Framework
;;----------------------------------------------------------------------

;; Session totals, accumulated across suite loads — so define-once, each
;; guarding itself. The *test-framework-loaded* flag existed only to guard
;; the block, which is exactly the overhead define-once removes.
(define-once *total-suites-run* 0)
(define-once *total-tests-run* 0)
(define-once *total-tests-passed* 0)
(define-once *total-tests-failed* 0)

(define *current-suite-name* "")
(define *current-suite-passed* 0)
(define *current-suite-failed* 0)

(define (test-suite name)
  (set! *current-suite-name* name)
  (set! *current-suite-passed* 0)
  (set! *current-suite-failed* 0)
  (set! *total-suites-run* (+ *total-suites-run* 1))
  (display "\n=== [TEST SUITE] ")
  (display name)
  (display " ===\n"))

(define (assert-equal name expected actual)
  (set! *total-tests-run* (+ *total-tests-run* 1))
  (if (equal? expected actual)
      (begin
        (set! *total-tests-passed* (+ *total-tests-passed* 1))
        (set! *current-suite-passed* (+ *current-suite-passed* 1))
        (display "  ✅ [PASS] ")
        (display name)
        (newline)
        #t)
      (begin
        (set! *total-tests-failed* (+ *total-tests-failed* 1))
        (set! *current-suite-failed* (+ *current-suite-failed* 1))
        (display "  ❌ [FAIL] ")
        (display name)
        (display "\n     Expected: ")
        (write expected)
        (display "\n     Actual:   ")
        (write actual)
        (newline)
        #f)))

(define (assert-true name actual)
  (assert-equal name #t (if actual #t #f)))

(define (assert-false name actual)
  (assert-equal name #f (if actual #t #f)))

;; (for-all name generator property): the property holds for every case
;; the generator makes, prop-examples of them. Built on falsify, from
;; (vxs prop), which a layer using this imports; a failure shows the case's
;; seed and number, its arguments, what went wrong, and its choices.
;;
;; @@ because this compiles before any layer has imported (vxs prop), and
;; @ would need it loaded now. @@ is resolved when it runs.
(define (for-all name gen property)
  (assert-equal name 'holds ((@@ (vxs prop) falsify) gen property)))

(define (suite-summary)
  (display "─── Suite Result: ")
  (display *current-suite-passed*)
  (display " passed, ")
  (display *current-suite-failed*)
  (display " failed ───\n"))

(define (total-summary)
  (display "\n================================================================\n")
  (display "  TOTAL TEST SUMMARY\n")
  (display "  Suites Run:   ") (display *total-suites-run*) (newline)
  (display "  Tests Run:    ") (display *total-tests-run*) (newline)
  (display "  Tests Passed: ") (display *total-tests-passed*) (newline)
  (display "  Tests Failed: ") (display *total-tests-failed*) (newline)
  (display "================================================================\n")
  (if (= *total-tests-failed* 0)
      (begin
        (display "✨ ALL GROUND-UP TESTS PASSED SUCCESSFULLY! ✨\n")
        #t)
      (begin
        (display "❌ SOME TESTS FAILED!\n")
        #f)))

;; Substring search. Lived as five identical copies across the shader
;; layers, which is how a helper announces it belongs to the framework.
(define (string-contains? haystack needle)
  (let ((hn (string-length haystack)) (nn (string-length needle)))
    (let loop ((i 0))
      (cond ((> (+ i nn) hn) #f)
            ((string=? (substring haystack i (+ i nn)) needle) #t)
            (else (loop (+ i 1)))))))
