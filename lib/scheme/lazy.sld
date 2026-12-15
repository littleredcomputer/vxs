;; (scheme lazy): R7RS-small's library of that name, as far as vxs
;; has it. Each name is the built-in, re-exported from (vxs base).
;;
;; Syntax the compiler gives every program and library, with no import:
;;   delay
;;
;; Not yet in vxs:
;;   delay-force make-promise
(define-library (scheme lazy)
  (import (vxs base))
  (export
   force promise?))
