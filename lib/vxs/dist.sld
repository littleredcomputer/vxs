;; Distributions on the host: see dist.scm.
(define-library (vxs dist)
  (export
   ;; draws, densities and bulk fills, one family per distribution
   random-uniform logpdf-uniform fill-uniform!
   random-normal logpdf-normal fill-normal!
   random-flip logpdf-flip fill-flip!
   random-exponential logpdf-exponential fill-exponential!
   random-gamma logpdf-gamma fill-gamma!
   random-beta logpdf-beta fill-beta!
   random-laplace logpdf-laplace fill-laplace! logpdf-sum-laplace
   random-cauchy logpdf-cauchy fill-cauchy! logpdf-sum-cauchy
   random-categorical logpdf-categorical fill-categorical! logpdf-sum-categorical
   random-dirichlet logpdf-dirichlet
   fill-unit! lgamma-lanczos dist-pi
   ;; rejection-sampling failures, counted
   dist-failures dist-reset-failures!
   ;; the references the native core is checked against
   erfc-coefficients erfc/reference inv-erf/reference)
  (import (vxs base) (vxs wgsl))
  (include "dist.scm"))
