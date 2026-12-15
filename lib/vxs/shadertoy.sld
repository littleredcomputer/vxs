;; The Shadertoy harness: see shadertoy.scm.
(define-library (vxs shadertoy)
  (export shadertoy-env shadertoy define-kernel)
  (import (vxs base) (vxs wgsl))
  (include "shadertoy.scm"))
