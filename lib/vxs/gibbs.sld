;; Conjugate Gibbs updates read off the staged IR: see gibbs.scm.
(define-library (vxs gibbs)
  (export gibbs-structure gibbs-posterior gibbs-posterior-by-probe
          ir-mentions? ir-affine)
  (import (vxs base) (vxs stage) (vxs wgsl))
  (include "gibbs.scm"))
