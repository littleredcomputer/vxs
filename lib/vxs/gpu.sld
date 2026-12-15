;; The browser driver for kernel shaders: see gpu.scm.
(define-library (vxs gpu)
  (export run-kernel-loop run-points-loop make-orbiter orbit-camera!
          run-wrangle-loop run-cubes-loop)
  (import (vxs base) (vxs shadertoy) (vxs points) (vxs wrangle) (vxs cubes))
  (include "gpu.scm"))
