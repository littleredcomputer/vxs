;; (scheme read): R7RS-small's library of that name, as far as vxs
;; has it. Each name is the built-in, re-exported from (vxs base).
(define-library (scheme read)
  (import (vxs base))
  (export
   read))
