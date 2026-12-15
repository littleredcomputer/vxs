;; Layer 42: imports cycle-b, which imports this.
(define-library (test cycle-a) (export a) (import (test cycle-b)) (begin (define a 1)))
