;; Layer 42: imported by alpha and by the suite. Its stamp is made once,
;; however many import it.
(define-library (test beta)
  (export inc stamp)
  (import (scheme base))
  (begin
    (define (inc x) (+ x 1))
    (define stamp (list 'beta))))
