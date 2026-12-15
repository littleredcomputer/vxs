;; make test-gc-stress: the whole suite, collecting at every allocation.
;; The property layers run 10 cases a property here, not 100: what this
;; run looks for is a value the collector frees while it is still in use,
;; which a few cases exercise as well as many, and at 100 the property
;; layer alone doubled the run. make test-props is the long property run.
(import (only (vxs prop) prop-examples))
(parameterize ((prop-examples 10))
  (load "testcases/run_suite.scm"))
