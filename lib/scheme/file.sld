;; (scheme file): R7RS-small's library of that name, as far as vxs
;; has it. Each name is the built-in, re-exported from (vxs base).
;;
;; Not yet in vxs:
;;   delete-file file-exists? open-binary-input-file
;;   open-binary-output-file with-input-from-file
(define-library (scheme file)
  (import (vxs base))
  (export
   call-with-input-file call-with-output-file open-input-file
   open-output-file with-output-to-file))
