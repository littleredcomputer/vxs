;; A fiber per agent: see actors.scm.
(define-library (vxs actors)
  (export make-point-pool pool-bytes pool-view pool-live pool-capacity
          pool-claim! pool-release! pool-write! pool-write-heat! actor-yield)
  (import (vxs base) (vxs points) (vxs colour))
  (include "actors.scm"))
