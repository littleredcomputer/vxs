;; One cube per point: see cubes.scm.
(define-library (vxs cubes)
  (export cube-vertex-count shape-pos shape-nrm shape-counts shape-offsets
          shape-total shape-vertex-stride shape-table-bytes cubes-wgsl)
  (import (vxs base) (vxs wgsl) (vxs points) (vxs wrangle))
  (include "cubes.scm"))
