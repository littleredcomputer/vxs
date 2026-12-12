;; Map lookup cost, at sizes on both sides of the 64-key index threshold.
;; Run from the vxs directory: src/vx-scheme testcases/bench_map.scm
;;
;; Each loop turn reads one probe key and looks it up eight times. The same loop with eq? in place of map-ref
;; gives the cost of everything else, so "net" is what a lookup costs beyond a call of eq?. Each figure is the
;; best of 5 runs of 2,000,000 lookups. Keyword keys are the interned case. String keys are looked up with equal
;; strings that are other objects, so each lookup must hash and compare characters.

(define rounds 250000)
(define lookups (* 8 rounds))

(define (keyword-key i) (string->keyword (string-append "k" (number->string i))))
(define (string-key i) (string-append "key-" (number->string i)))

;; (keys n make) -> a vector of n keys.
(define (keys n make)
  (let ((v (make-vector n)))
    (do ((i 0 (+ i 1))) ((= i n) v) (vector-set! v i (make i)))))

(define (build ks)
  (let ((m {}))
    (do ((i 0 (+ i 1))) ((= i (vector-length ks)) m) (map-set! m (vector-ref ks i) i))))

;; (probe op) -> a procedure of a map and probe keys, which gives a thunk of the timed loop.
(defmacro (probe op)
  `(lambda (m probes)
     (let ((n (vector-length probes)))
       (lambda ()
         (let loop ((i 0) (j 0))
           (if (< i rounds)
               (let ((k (vector-ref probes j)))
                 (,op m k) (,op m k) (,op m k) (,op m k) (,op m k) (,op m k) (,op m k) (,op m k)
                 (loop (+ i 1) (if (= (+ j 1) n) 0 (+ j 1))))
               #t))))))

(define lookup-loop (probe map-ref))
(define baseline-loop (probe eq?))

;; (best thunk) -> the least time of 5 runs, in seconds.
(define (best thunk)
  (let loop ((run 0) (least 1e30))
    (if (= run 5) least (loop (+ run 1) (min least (car (time thunk)))))))

(define (ns seconds) (/ (round (* 10 (/ (* seconds 1e9) lookups))) 10))

(define (all-found? m probes)
  (let loop ((j 0))
    (cond ((= j (vector-length probes)) #t)
          ((map-ref m (vector-ref probes j)) (loop (+ j 1)))
          (else #f))))

(define (measure label m probes)
  (let ((gross (best (lookup-loop m probes)))
        (base (best (baseline-loop m probes))))
    (display (string-append label ": " (number->string (ns (- gross base))) " ns net, "
                            (number->string (ns gross)) " ns gross"
                            (if (all-found? m probes) "" "  (SOME KEYS NOT FOUND)") "\n"))))

(for-each
 (lambda (n)
   (let ((ks (keys n keyword-key)))
     (measure (string-append "keyword " (number->string n) " keys") (build ks) ks))
   (let ((ks (keys n string-key)))
     (measure (string-append "string  " (number->string n) " keys") (build ks) (keys n string-key))))
 '(16 256 4096 65536))

;; Insert cost. A map stores a mutable string key as an immutable copy, and shares an immutable one, so the
;; difference between the two rows is the cost of the copy. Each figure is the best of 5 builds of a new map.
(define (immutable-key i) (string->immutable-string (string-key i)))

(define (measure-build label ks)
  (let ((seconds (best (lambda () (build ks)))))
    (display (string-append label ": " (number->string (/ (round (* 10 (/ (* seconds 1e9) (vector-length ks)))) 10))
                            " ns per insert\n"))))

(for-each
 (lambda (n)
   (measure-build (string-append "insert immutable strings, " (number->string n) " keys") (keys n immutable-key))
   (measure-build (string-append "insert mutable strings,   " (number->string n) " keys") (keys n string-key)))
 '(256 4096 65536))
