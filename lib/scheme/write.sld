;; (scheme write): R7RS-small's library of that name, as far as vxs
;; has it. Each name is the built-in, re-exported from (vxs base).
;;
;; Not yet in vxs:
;;   write-shared write-simple
(define-library (scheme write)
  (import (vxs base))
  (export
   display write))
