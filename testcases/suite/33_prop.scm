;;----------------------------------------------------------------------
;; Layer 33: the property-testing engine itself (lib/vxs/prop.scm)
;;
;; That a failing case is found, reported and shrunk to the smallest
;; failing case the shrinker can reach, deterministically; that assume
;; discards cases; and that integer-between is a distribution whose score
;; covers its support. These set prop-examples themselves, since a driver
;; may have lowered it (the GC stress run does): the tests run inside a
;; parameterize.
;;----------------------------------------------------------------------

(import (vxs prop) (vxs gen))

(test-suite "33_prop: property testing over generative functions")

(parameterize ((prop-examples 200))

  ;; The record's parts, by tag.
  (define (part tag record) (cdr (assq tag (cdr record))))
  (define (args-of record) (part 'args record))

  (assert-equal "a true property holds" 'holds
                (falsify (list integer integer) (lambda (a b) (eqv? (+ a b) (+ b a)))))

  (define r1 (falsify integer (lambda (a) (< a 1000))))
  (assert-equal "a false one is falsified" 'falsified (car r1))
  (assert-equal "and shrunk to the boundary" '(1000) (args-of r1))
  (assert-true "the unshrunk case is reported too" (pair? (part 'unshrunk r1)))
  (assert-equal "the same seed gives the same result" r1
                (falsify integer (lambda (a) (< a 1000))))

  (assert-equal "a list shrinks to the one element that matters" '((7))
                (args-of (falsify (list-of integer 0 8) (lambda (xs) (not (memv 7 xs))))))
  (assert-equal "and to the shortest length that fails" '((0 0 0))
                (args-of (falsify (list-of integer 0 8) (lambda (xs) (< (length xs) 3)))))
  (assert-equal "two arguments shrink together" '(50 0)
                (args-of (falsify (list integer integer) (lambda (a b) (< (+ a b) 50)))))
  (assert-equal "a negative boundary shrinks toward 0" '(-100)
                (args-of (falsify integer (lambda (a) (> a -100)))))

  (define r2 (falsify integer (lambda (a) (car a))))
  (assert-equal "a contract violation fails the property" 'raised (car (list-ref r2 3)))
  (assert-equal "and shrinks like any failure" '(0) (args-of r2))

  (assert-equal "assume discards a case, not fails it" 'holds
                (falsify integer (lambda (a) (assume (positive? a)) (positive? (* a a)))))
  (assert-equal "a property that discards nearly everything fails" 'too-many-rejected
                (car (falsify integer (lambda (a) (assume (= a 123456789)) #t))))

  ;; --- integer-between ------------------------------------------------------
  (define d (integer-between -5 1000))
  (assert-true "its score is finite across its support"
               (let loop ((v -5)) (or (> v 1000) (and (finite? (d:score d v)) (loop (+ v 1))))))
  (assert-true "and -inf outside it"
               (and (= (d:score d -6) -inf.0) (= (d:score d 1001) -inf.0)
                    (= (d:score d 2.0) -inf.0)))
  (assert-true "its probabilities sum to 1"
               (< (abs (- 1.0 (let loop ((v -5) (acc 0.0)) (if (> v 1000) acc (loop (+ v 1) (+ acc (exp (d:score d v))))))))
                  1e-9))
  (for-all "it draws only from its support" (integer-between -5 1000)
    (lambda (v) (and (exact-integer? v) (<= -5 v 1000))))
  (for-all "fixnum stays in the fixnum range" fixnum
    (lambda (v) (and (exact-integer? v) (<= (- (expt 2 47)) v (- (expt 2 47) 1))))))

(suite-summary)
