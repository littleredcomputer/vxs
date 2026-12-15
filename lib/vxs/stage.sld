;; Staging a generative function to a device kernel: see stage.scm.
(define-library (vxs stage)
  (export
   stage staged-export staged-logpdf staged-value staged-kernel
   ;; strict f32 rounding and blocked sums, as parameters
   staged-f32? with-staged-f32 sf32
   staged-blocked? with-staged-blocked)
  (import (vxs base) (vxs gen) (vxs wgsl))
  (include "stage.scm"))
