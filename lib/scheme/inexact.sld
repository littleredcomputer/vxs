;; (scheme inexact): R7RS-small's library of that name, as far as vxs
;; has it. Each name is the built-in, re-exported from (vxs base).
(define-library (scheme inexact)
  (import (vxs base))
  (export
   acos asin atan cos exp finite? infinite? log nan? sin sqrt tan))
