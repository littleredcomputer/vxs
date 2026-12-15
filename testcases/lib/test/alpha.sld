;; A fixture for layer 42: a library in a file, which imports another
;; (beta), takes declarations and body from included files, and chooses
;; by cond-expand.
(define-library (test alpha)
  (include-library-declarations "alpha-exports.scm")
  (import (scheme base) (prefix (test beta) beta:))
  (include "alpha-body.scm")
  (cond-expand
   ((and r7rs vxs (library (scheme base)) (not no-such-feature))
    (begin (define expanded 'chosen)))
   (else
    (begin (define expanded 'else)))))
