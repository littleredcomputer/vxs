;; (scheme load): R7RS-small's library of that name, as far as vxs
;; has it. Each name is the built-in, re-exported from (vxs base).
(define-library (scheme load)
  (import (vxs base))
  (export
   load))
