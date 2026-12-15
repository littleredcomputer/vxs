;; A curve family's posterior, drawn by the GPU: see curveplot.scm.
(define-library (vxs curveplot)
  (export curveplot-scalars plot-posterior! plot-runner)
  (import (vxs base) (vxs stage) (vxs gen) (vxs wgsl) (vxs gpu) (vxs shadertoy))
  (include "curveplot.scm"))
