;; Property testing, Hypothesis's way: see prop.scm.
(define-library (vxs prop)
  (export
   ;; settings, as parameters
   prop-examples prop-seed prop-shrink-budget
   ;; generators
   integer-in integer-between integer fixnum flonum rational number
   signed weighted one-of pick list-of tuple-of
   ;; running a property
   assume falsify)
  (import (vxs base) (vxs gen))
  (include "prop.scm"))
