;; Generative functions on fibers: see gen.scm.
(define-library (vxs gen)
  (export
   ;; distributions as values
   distribution distribution? make-dist dist-form unsupported
   d:sample d:score d:fill! d:sum
   normal uniform flip exponential gamma beta laplace cauchy
   categorical dirichlet
   batch batch-i scan-i
   ;; generative functions
   define-gen gf generative-function? gf-args gf-source gf-params at
   make-stepper gf-driver
   ;; inference
   sample assess importance importance-probs! probs-ess weighted-mean)
  (import (vxs base) (vxs dist))
  (include "gen.scm"))
