;; Threefry-4x32, counter-based random numbers: see threefry.scm.
(define-library (vxs threefry)
  (export threefry4x32 threefry4x32/rounds threefry4x32-unit
          threefry-default-rounds u32->unit)
  (import (vxs base))
  (include "threefry.scm"))
