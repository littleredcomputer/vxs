;; Metropolis-Hastings on the device: see mh.scm.
(define-library (vxs mh)
  (export staged-logjoint-fn! staged-mh-body mh-sweep mh-run)
  (import (vxs base) (vxs dist) (vxs stage) (vxs wgsl))
  (include "mh.scm"))
