;;----------------------------------------------------------------------
;; Layer 41: maps whose keys compare by equal?
;;
;; (make-map)          an empty map with the default key rule, as {}
;; (make-map equal?)   an empty map whose keys compare by equal?, as
;;                     SRFI 125's (make-hash-table equal?): two lists or
;;                     vectors with the same contents are one key
;;
;; Every map-* procedure works on either. Each check runs below and above
;; the size at which a map builds its index (64 keys), since the two find
;; a key by different paths.
;;----------------------------------------------------------------------

(test-suite "41_equal_maps: make-map and the equal? key rule")

(define (fails? thunk)
  (let ((f (future (thunk))))
    (run-fibers)
    (error-object? (touch/or-error f))))

(define (first-n xs n) (if (= n 0) '() (cons (car xs) (first-n (cdr xs) (- n 1)))))
(define (count-up n) (let loop ((i (- n 1)) (acc '())) (if (< i 0) acc (loop (- i 1) (cons i acc)))))

(define (expr i) (list '+ (list '* 'x i) (vector i "s" (expt 2 (+ 64 i))) (/ i 7) 1.5))

;; An equal? map holding n expression keys, each built fresh.
(define (filled n)
  (let ((m (make-map equal?)))
    (do ((i 0 (+ i 1))) ((= i n) m) (map-set! m (expr i) i))))

(define small (filled 10))
(define large (filled 200))

(for-each
 (lambda (m)
   (let ((n (map-count m))
         (label (lambda (s) (string-append s (if (< (map-count m) 64) " (scan)" " (index)")))))
     (assert-equal (label "a key built afresh finds its entry") 7 (map-ref m (expr 7)))
     (assert-equal (label "map-has? agrees") #t (map-has? m (expr 3)))
     (assert-equal (label "a key that is not there") 'none (map-ref m (expr n) 'none))
     (map-set! m (expr 5) 'five)
     (assert-equal (label "setting an equal key replaces, not adds") (list n 'five)
                   (list (map-count m) (map-ref m (expr 5))))
     (map-delete! m (expr 2))
     (assert-equal (label "delete by an equal key") (list (- n 1) 'gone)
                   (list (map-count m) (map-ref m (expr 2) 'gone)))
     (assert-equal (label "the entries after a delete are still found") 9 (map-ref m (expr 9)))
     (let ((c (map-copy m)))
       (map-set! c (expr 1) 'one)
       (assert-equal (label "map-copy keeps the key rule") 'one (map-ref c (list '+ (list '* 'x 1) (vector 1 "s" (expt 2 65)) 1/7 1.5)))
       (assert-equal (label "and is a copy") 1 (map-ref m (expr 1))))))
 (list small large))

(assert-equal "insertion order, as in every map"
              (list (expr 0) (expr 1) (expr 3)) (first-n (map-keys small) 3))

;; --- what equal? does and does not identify ------------------------------
(define e (make-map equal?))
(map-set! e 1 'exact)
(map-set! e 1.0 'inexact)
(map-set! e '(1) 'list-exact)
(map-set! e '(1.0) 'list-inexact)
(map-set! e "abc" 'string)
(map-set! e (make-bytes 3) 'bytes)
(map-set! e :k 'keyword)
(map-set! e 'k 'symbol)
(assert-equal "eqv? at the leaves: 1 and 1.0 are two keys, in a list too"
              '(exact inexact list-exact list-inexact)
              (map (lambda (k) (map-ref e k)) (list 1 1.0 (list 1) (list 1.0))))
(assert-equal "strings, bytes, keywords and symbols"
              '(string bytes keyword symbol)
              (map (lambda (k) (map-ref e k)) (list (string #\a #\b #\c) (make-bytes 3) :k 'k)))
(assert-equal "a vector is not a list" 'none (map-ref e (vector 1) 'none))

(define inner {:a 1})
(map-set! e (list inner) 'holds-map)
(assert-equal "a map inside a key compares by identity, as equal? does"
              '(holds-map none)
              (list (map-ref e (list inner)) (map-ref e (list {:a 1}) 'none)))

(let ((key (string #\m #\u #\t)))
  (map-set! e key 'mutable)
  (string-set! key 0 #\c)
  (assert-equal "a mutable string key is copied, as in every map"
                '(mutable none) (list (map-ref e "mut") (map-ref e "cut" 'none))))

;; Keys longer than the hash walks: they share a hash and equal? tells them
;; apart.
(define (long tail) (append (count-up 1000) (list tail)))
(define lm (make-map equal?))
(do ((i 0 (+ i 1))) ((= i 100)) (map-set! lm (long i) i))
(assert-equal "long keys alike in their first nodes" '(100 42 none)
              (list (map-count lm) (map-ref lm (long 42)) (map-ref lm (long 100) 'none)))

;; --- the default rule, and make-map's argument ------------------------------
(define d (make-map))
(map-set! d (list 'a) 1)
(map-set! d "s" 2)
(assert-equal "(make-map) has the default rule: a list key by identity"
              '(none 2) (list (map-ref d (list 'a) 'none) (map-ref d (string #\s))))
(assert-equal "(make-map) is an empty map" '(#t 0) (list (map? (make-map)) (map-count (make-map))))
(assert-equal "any rule but equal? is refused" '(#t #t)
              (list (fails? (lambda () (make-map eqv?)))
                    (fails? (lambda () (make-map (lambda (a b) (equal? a b)))))))
(assert-equal "an equal? map is still a map, compared by identity"
              '(#t #f) (list (map? (make-map equal?)) (equal? (make-map equal?) (make-map equal?))))
