;; The compute wrangle: see wrangle.scm.
(define-library (vxs wrangle)
  (export wrangle-env wrangle-params! wrangle-flag-preamble
          make-wrangle-params wrangle-params-view param-set! param-ref
          wrangle-stride scratch-attrs scratch-stride scratch-attributes!
          scratch-offset scratch-preamble scratch-accessors wrangle-scheme
          wrangle-shared-preamble shared-set! shared-ref make-scratch
          scratch-view scratch-set! scratch-ref wrangle-wgsl)
  (import (vxs base) (vxs wgsl) (vxs dist) (vxs points))
  (include "wrangle.scm"))
