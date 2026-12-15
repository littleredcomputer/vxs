;; Layer 42: imports cycle-a, which imports this.
(define-library (test cycle-b) (export b) (import (test cycle-a)) (begin (define b 2)))
