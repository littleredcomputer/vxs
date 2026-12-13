;;----------------------------------------------------------------------
;; The property layers at length: make test-props
;;
;; run_suite.scm runs each property on prop-examples = 100 cases under
;; seed 0, which keeps `make test` quick and repeatable. This runs them on
;; 2000 cases under each of five more seeds. A failure names its seed and
;; case number; to reproduce it, define prop-seed (and prop-examples) to
;; those before loading the layer, as below.
;;----------------------------------------------------------------------

(define prop-examples 2000)
(define prop-seed 1)

(load "testcases/test_framework.scm")

(let loop ((seed 1))
  (if (<= seed 5)
      (begin
        (set! prop-seed seed)
        (display "\n--- seed ") (display seed) (newline)
        (load "testcases/suite/32_number_properties.scm")
        (loop (+ seed 1)))))

(if (total-summary)
    (display "\n>>> ALL PROPERTY RUNS COMPLETED WITH ZERO ERRORS.\n\n")
    (begin
      (display "\n>>> PROPERTY RUN FAILED!\n\n")
      (exit 1)))
