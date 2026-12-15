;; (scheme char): R7RS-small's library of that name, as far as vxs
;; has it. Each name is the built-in, re-exported from (vxs base).
;;
;; Not yet in vxs:
;;   char-foldcase digit-value string-downcase string-foldcase
;;   string-upcase
(define-library (scheme char)
  (import (vxs base))
  (export
   char-alphabetic? char-ci<=? char-ci<? char-ci=? char-ci>=? char-ci>?
   char-downcase char-lower-case? char-numeric? char-upcase
   char-upper-case? char-whitespace? string-ci<=? string-ci<? string-ci=?
   string-ci>=? string-ci>?))
