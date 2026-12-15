;; (scheme cxr): R7RS-small's library of that name, as far as vxs
;; has it. Each name is the built-in, re-exported from (vxs base).
(define-library (scheme cxr)
  (import (vxs base))
  (export
   caaar caadr cadar caddr cdaar cdadr cddar cdddr caaaar caaadr caadar
   caaddr cadaar cadadr caddar cadddr cdaaar cdaadr cdadar cdaddr cddaar
   cddadr cdddar cddddr))
