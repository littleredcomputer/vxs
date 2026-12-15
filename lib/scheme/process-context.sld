;; (scheme process-context): R7RS-small's library of that name, as far as vxs
;; has it. Each name is the built-in, re-exported from (vxs base).
;;
;; Not yet in vxs:
;;   command-line emergency-exit get-environment-variable
;;   get-environment-variables
(define-library (scheme process-context)
  (import (vxs base))
  (export
   exit))
