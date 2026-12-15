;;----------------------------------------------------------------------
;; The property layers at length: make test-props
;;
;; run_suite.scm runs each property on prop-examples = 100 cases under
;; seed 0, which keeps `make test` quick and repeatable. This runs them on
;; 2000 cases under each of five more seeds. A failure names its seed and
;; case number; to reproduce it, parameterize prop-seed (and prop-examples)
;; to those around loading the layer, as below.
;;----------------------------------------------------------------------

(import (only (vxs prop) prop-examples prop-seed))

(load "testcases/test_framework.scm")

(let loop ((seed 1))
  (if (<= seed 5)
      (begin
        (display "\n--- seed ") (display seed) (newline)
        (parameterize ((prop-seed seed) (prop-examples 2000))
          (load "testcases/suite/32_number_properties.scm"))
        (loop (+ seed 1)))))

(if (total-summary)
    (display "\n>>> ALL PROPERTY RUNS COMPLETED WITH ZERO ERRORS.\n\n")
    (begin
      (display "\n>>> PROPERTY RUN FAILED!\n\n")
      (exit 1)))
