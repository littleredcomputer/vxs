;; Gradient noise, host side: see noise.scm.
(define-library (vxs noise)
  (export perlin3)
  (import (vxs base) (vxs threefry))
  (include "noise.scm"))
