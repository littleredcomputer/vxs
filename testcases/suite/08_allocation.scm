;;----------------------------------------------------------------------
;; Layer 08: allocation invariants
;;
;; These are PERFORMANCE regressions expressed as tests. They exist
;; because the costs they guard were invisible until (vm-stats) made
;; them countable — at which point a twenty-year-old decision to compile
;; `let` as an immediately-applied lambda turned out to be the single
;; largest allocation source in ordinary Scheme code (the particle-fiber
;; demo was burning 735 objects and ~2.3 MB per frame; it is now zero).
;;
;; The property worth protecting is narrow and valuable: a steady-state
;; animation loop that builds no aggregates allocates NOTHING, so the
;; collector never runs during animation. Every zero below is part of
;; that guarantee. If one turns non-zero, some form quietly started
;; heap-allocating again and frame-time jitter follows.
;;
;; Only ZERO is asserted, never an exact non-zero count — an optimization
;; that lowers a cost should not fail its own test.
;;----------------------------------------------------------------------

(load "testcases/test_framework.scm")

(test-suite "08_allocation: zero-allocation invariants")

(define (objects-allocated)
  (cdr (assq 'total-objects-allocated (vm-stats))))

;; Objects attributable to ONE iteration. Run at two sizes and difference
;; them so the harness's own cost (vm-stats builds an alist) and any
;; one-time setup cancel exactly. Cumulative counters never decrease, so
;; a GC landing mid-measurement cannot perturb this.
(define (alloc-per-iter run n)
  (run 50)                                   ; warm / force lazy init
  (let* ((a0 (objects-allocated)) (r1 (run n))       (a1 (objects-allocated))
         (b0 (objects-allocated)) (r2 (run (* 2 n))) (b1 (objects-allocated)))
    (/ (- (- b1 b0) (- a1 a0)) n)))

(define ITERS 2000)
;; Zero by =, not equal?: / gives a flonum until exact division lands, and
;; equal? (R7RS) tells 0 from 0.0. A non-zero count still shows as itself.
(define (zero-alloc name run)
  (let ((per (alloc-per-iter run ITERS)))
    (assert-equal name 0 (if (= per 0) 0 per))))

;; --- binding forms ------------------------------------------------------

(define (p-let x)  (let ((a (* x 2.0))) a))
(define (p-let3 x) (let ((a (* x 2.0)) (b (* x 3.0)) (c (* x 4.0))) (+ a b c)))
(define (p-let* x) (let* ((a (* x 2.0)) (b (+ a 1.0)) (c (+ b 1.0))) c))
(define (p-let-if x k)
  (let ((a (if (= k 0) 0.5 0.0)) (b (if (= k 1) 0.5 0.0))) (+ x a b)))

(define (r-bare n)   (let loop ((i 0) (a 0.0)) (if (= i n) a (loop (+ i 1) a))))
(define (r-let n)    (let loop ((i 0) (a 0.0)) (if (= i n) a (loop (+ i 1) (+ a (p-let 1.5))))))
(define (r-let3 n)   (let loop ((i 0) (a 0.0)) (if (= i n) a (loop (+ i 1) (+ a (p-let3 1.5))))))
(define (r-let* n)   (let loop ((i 0) (a 0.0)) (if (= i n) a (loop (+ i 1) (+ a (p-let* 1.5))))))
(define (r-let-if n) (let loop ((i 0) (a 0.0)) (if (= i n) a (loop (+ i 1) (+ a (p-let-if 1.5 1))))))

(zero-alloc "named-let loop iteration allocates nothing" r-bare)
(zero-alloc "(let) with 1 binding allocates nothing"     r-let)
(zero-alloc "(let) with 3 bindings allocates nothing"    r-let3)
(zero-alloc "(let*) with 3 bindings allocates nothing"   r-let*)
(zero-alloc "(let) with if-valued bindings allocates nothing" r-let-if)

;; --- calls --------------------------------------------------------------

(define (f3 a b c) (+ a b c))
(define (apply2 g x) (g x))
(define (dbl x) (* 2.0 x))
(define (sum-down k) (if (= k 0) 0 (+ k (sum-down (- k 1)))))

(define (r-call n)  (let loop ((i 0) (a 0.0)) (if (= i n) a (loop (+ i 1) (+ a (f3 1.0 2.0 3.0))))))
(define (r-subr n)  (let loop ((i 0) (a 0.0)) (if (= i n) a (loop (+ i 1) (+ a (sqrt 4.0))))))
(define (r-vsubr n) (let loop ((i 0) (a 0.0)) (if (= i n) a (loop (+ i 1) (+ a 1.0 2.0 3.0 4.0 5.0)))))
(define (r-hof n)   (let loop ((i 0) (a 0.0)) (if (= i n) a (loop (+ i 1) (+ a (apply2 dbl 1.5))))))
(define (r-deep n)  (let loop ((i 0) (a 0))   (if (= i n) a (loop (+ i 1) (+ a (sum-down 20))))))

(zero-alloc "fixed-arity closure call allocates nothing"   r-call)
(zero-alloc "native subr call allocates nothing"           r-subr)
(zero-alloc "variable-arity SUBR call allocates nothing"   r-vsubr)
(zero-alloc "higher-order call allocates nothing"          r-hof)
;; Frames live on a deque, not the heap — so ordinary (non-tail) recursion
;; is allocation-free too. This is separate from TCO, which saves depth.
(zero-alloc "non-tail recursion 20 deep allocates nothing" r-deep)

;; --- data access --------------------------------------------------------

(define scratch (make-vector 32 0.5))
(define (r-vref n) (let loop ((i 0) (a 0.0)) (if (= i n) a (loop (+ i 1) (+ a (vector-ref scratch 7))))))
(define (r-vset n) (let loop ((i 0) (a 0.0)) (if (= i n) a (begin (vector-set! scratch 7 0.5) (loop (+ i 1) a)))))
(define (r-arith n) (let loop ((i 0) (a 0.0)) (if (= i n) a (loop (+ i 1) (+ a (* 1.5 (sin 0.5)) (- 2.0 1.0))))))

(zero-alloc "vector-ref allocates nothing"  r-vref)
(zero-alloc "vector-set! allocates nothing" r-vset)
;; Numbers are NaN-boxed inline, so float arithmetic never reaches the heap.
(zero-alloc "float arithmetic allocates nothing" r-arith)

;; --- the composite property this all exists for -------------------------
;; A frame-loop body doing real work over an existing buffer, touching no
;; aggregates: this is the shape that must stay at zero forever.

(define pts (make-vector 64 0.0))
(define (frame-body n)
  (let loop ((i 0) (acc 0.0))
    (if (= i n)
        acc
        (let* ((slot (modulo i 64))
               (x (vector-ref pts slot))
               (nx (+ x (* 0.01 (sin (* i 0.01))))))
          (vector-set! pts slot nx)
          (loop (+ i 1) (+ acc nx))))))
(zero-alloc "steady-state frame loop over a buffer allocates nothing" frame-body)

;; --- string building ----------------------------------------------------
;; A string port's buffer grows in C++ storage, not the Scheme heap, so
;; emitting a page of source text costs a CONSTANT number of heap objects
;; regardless of length. string-append accumulation costs one object per
;; append and copies quadratically. This is the difference between shader
;; codegen being invisible to the collector and being a GC event.

(define (append-build n)
  (let loop ((i 0) (s ""))
    (if (= i n) (string-length s) (loop (+ i 1) (string-append s "line;\n")))))

(define (port-build n)
  (let ((p (open-output-string)))
    (let loop ((i 0))
      (if (= i n)
          (string-length (get-output-string p))
          (begin (display "line;\n" p) (loop (+ i 1)))))))

(define (objects-for f n)
  (f 20)                                     ; warm
  (let* ((a0 (objects-allocated)) (r (f n)) (a1 (objects-allocated)))
    (- a1 a0)))

;; The invariant is that the port's cost does not GROW with output size —
;; asserted as a comparison rather than an exact count, so an unrelated
;; change in how many objects a port needs cannot make this brittle.
(assert-equal "a string port's object cost is flat in output size"
              #t
              (= (objects-for port-build 400) (objects-for port-build 1600)))
(assert-equal "string-append's object cost grows with output size"
              #t
              (> (objects-for append-build 1600) (objects-for append-build 400)))

;; --- the documented exception -------------------------------------------
;; Variadic CLOSURES cons their rest list (one cons per rest arg); variadic
;; subrs do not, because they receive a Value* into the stack instead. This
;; asymmetry is deliberate and known — asserted loosely so that eliminating
;; it later is an improvement, not a failure.

(define (fvar . args) (car args))
(define (r-var n) (let loop ((i 0) (a 0.0)) (if (= i n) a (loop (+ i 1) (+ a (fvar 1.0 2.0 3.0))))))
(assert-equal "variadic closure conses its rest list (known, deliberate)"
              #t
              (> (alloc-per-iter r-var ITERS) 0))

;;--- the byte counter must not underflow ---------------------------------
;; bytes_allocated is UNSIGNED, and the sweep used to decrement it once per
;; corpse. That is wrong for any object whose storage arrives after the
;; object does: make-bytes allocates an empty ObjBytes and then sizes its
;; vector, so allocation charged for the header alone while the sweep
;; credited back the header PLUS the data. A one-megabyte buffer added
;; 1,248 bytes to the counter and removed 1,001,248 of them, and the
;; difference wrapped.
;;
;; It surfaced as a heap of 4,187,859 KB in the browser — 32-bit wasm, so it
;; wrapped at 2^32 — while only 622 objects were live. The sweep now
;; recomputes from the survivors instead, which cannot underflow and is
;; exact rather than cumulative. ObjMap had the identical shape.

(define (live-bytes) (cdr (assq 'live-bytes (vm-stats))))

(define alloc-baseline (begin (gc) (live-bytes)))
(define big (make-bytes 1000000))
(assert-true "a large buffer is actually charged for"
             (> (- (live-bytes) alloc-baseline) 900000))
(set! big #f)
(gc)
(define alloc-after (live-bytes))
;; The load-bearing assertion: an underflowed counter is enormous, so any
;; sane upper bound catches it.
(assert-true "the counter does not underflow when the buffer is collected"
             (< alloc-after (+ alloc-baseline 100000)))
(assert-true "and the space is actually reclaimed"
             (< alloc-after (+ alloc-baseline 50000)))

;; A map grows its entries vector long after the object exists — same shape.
(define m {})
(let fill ((i 0))
  (if (< i 2000) (begin (map-set! m i i) (fill (+ i 1)))))
(set! m #f)
(gc)
(assert-true "nor when a grown map is collected"
             (< (live-bytes) (+ alloc-baseline 100000)))
;; A record keeps its fields in a vector that %record fills after allocate()
;; has charged for the empty record. The sweep counts the fields, so the
;; running counter must too, or a record-heavy program runs past the
;; collection threshold. Survivors must cost at least what the sweep says.
(define-record-type <wide> (make-wide a b c d e f g h) wide?
  (a wide-a) (b wide-b) (c wide-c) (d wide-d) (e wide-e) (f wide-f) (g wide-g) (h wide-h))
(gc)
(define wides (let fill ((i 0) (acc '())) (if (< i 10000) (fill (+ i 1) (cons (make-wide i i i i i i i i) acc)) acc)))
(define charged (live-bytes))
(gc)
;; Without the charge the counter falls 640,000 bytes short (10,000 × 8 fields
;; × 8 bytes); the margin allows for small growth that is charged at the sweep.
(assert-true "a record is charged for its fields when it is made" (>= charged (- (live-bytes) 100000)))
(set! wides #f)


;;--- what a missing key gives back -------------------------------------
;; #f, not '(), and the reason is Scheme's truthiness: only #f is false,
;; so '() is TRUE and (if (map-ref m k) ...) — the obvious idiom — took
;; the PRESENT branch for an absent key. Borrowed from Clojure, where
;; (:y m) is nil and nil is falsy, so the shorthand is safe there; the
;; spelling came across without the truthiness that made it work.

(define mm {:x 1 :k #f})
(assert-equal "a missing key is #f, not '()" #f (map-ref mm :y))
(assert-equal "and through the keyword shorthand too" #f (:y mm))
(assert-equal "so the obvious test now behaves"
              'absent (if (map-ref mm :y) 'present 'absent))
(assert-equal "a present key is unaffected" 1 (map-ref mm :x))
(assert-equal "and so is the keyword form"   1 (:x mm))

;; An explicit default still wins, which is the way to be unambiguous
;; without map-has?.
(assert-equal "an explicit default overrides it"
              'MISSING (map-ref mm :y 'MISSING))
(assert-equal "including through the keyword form"
              'MISSING (:y mm 'MISSING))

;; ⚠️ This does NOT disambiguate, and the test says so: a key whose stored
;; value IS #f is indistinguishable from an absent one. Nothing can fix
;; that but map-has?, which is why it exists.
(assert-equal "a stored #f still looks missing" #f (map-ref mm :k))
(assert-equal "and only map-has? can tell them apart"
              '(#t #f) (list (map-has? mm :k) (map-has? mm :y)))

;;--- an ordered hash map, on both sides of the index threshold ---------
;; A map indexes itself at 64 keys and scans below that. Everything a map
;; promises must hold identically on both sides, so each property is
;; checked at a size under the threshold and at one well past it.
(define (build-map n)
  (let ((m {}))
    (let fill ((i 0)) (if (< i n) (begin (map-set! m i (* i 10)) (fill (+ i 1)))))
    m))

(define (ordered? m n)
  (equal? (map-keys m) (let loop ((i (- n 1)) (acc '())) (if (< i 0) acc (loop (- i 1) (cons i acc))))))

(for-each
 (lambda (n)
   (let ((m (build-map n))
         (tag (string-append " (" (number->string n) " keys)")))
     (assert-true (string-append "lookups find every key" tag)
                  (let loop ((i 0)) (cond ((= i n) #t) ((= (map-ref m i) (* i 10)) (loop (+ i 1))) (else #f))))
     (assert-equal (string-append "an absent key is #f" tag) #f (map-ref m n))
     (assert-true (string-append "keys come back in insertion order" tag) (ordered? m n))
     ;; Replacing a value keeps the key where it was.
     (map-set! m 0 'first)
     (assert-true (string-append "replacing a value does not move its key" tag)
                  (and (eq? (map-ref m 0) 'first) (ordered? m n) (= (map-count m) n)))
     ;; Deleting keeps the others' order and their lookups correct — the
     ;; index is rebuilt, and a stale one would answer with a shifted value.
     (map-delete! m 1)
     (assert-true (string-append "after a delete, the rest still resolve" tag)
                  (and (not (map-has? m 1))
                       (= (map-ref m (- n 1)) (* (- n 1) 10))
                       (= (map-count m) (- n 1))
                       (equal? (list-tail (map-keys m) 1)
                               (let loop ((i (- n 1)) (acc '())) (if (< i 2) acc (loop (- i 1) (cons i acc)))))))
     ;; A copy is independent and fully looked-up, index and all.
     (let ((c (map-copy m)))
       (map-set! c (- n 1) 'changed)
       (assert-true (string-append "a copy resolves its own keys and leaves the original" tag)
                    (and (eq? (map-ref c (- n 1)) 'changed)
                         (= (map-ref m (- n 1)) (* (- n 1) 10))
                         (= (map-ref c 2) 20)))))
   )
 '(10 300))

;; A repeated key in a literal is ONE entry, the last value winning at the
;; first position — JS Map's rule. It used to store both, count two, and
;; answer with the first; with an index, which answer came back would have
;; depended on which side of the threshold the map sat.
(define dup {:a 1 :b 2 :a 3})
(assert-equal "a repeated literal key is one entry" 2 (map-count dup))
(assert-equal "the last value wins" 3 (map-ref dup :a))
(assert-equal "at the first key's position" '(:a :b) (map-keys dup))

;;--- an unpaired key is refused, not dropped -----------------------------
;; {:a 1 :b} used to read as {:a 1}. The reader now refuses the literal
;; with its line and column — a read error, which guard cannot see (MANUAL
;; section 3), so it is verified by hand:
;;
;;   {:a 1 :b}
;;   read error at line 1, column 1: '{' needs key/value pairs, and the
;;   last key has no value
;;
;; A direct call to the reserved constructor is a contract violation, and
;; that one is catchable.
(assert-equal "the map constructor refuses an odd count"
              'refused (guard (e (#t 'refused)) (%brace-map :a 1 :b)))

;;--- map-copy and map-delete! -------------------------------------------
;; Scheme's convention is that aggregates are mutable and you copy
;; explicitly — vector-copy, string-copy, list-copy. Maps had no -copy,
;; which meant handing a map out of a structure handed out the structure's
;; own storage: an edit to what looked like a candidate silently edited
;; the original.

(define original {:x 1 :y 2})
(define candidate (map-copy original))
(map-set! candidate :x 99)
(map-delete! candidate :y)
(assert-equal "the copy can be edited freely" '(99 #f)
              (list (map-ref candidate :x) (map-has? candidate :y)))
(assert-equal "and the original is untouched" '(1 #t)
              (list (map-ref original :x) (map-has? original :y)))

(assert-equal "a copy is a different object" #f (eq? original (map-copy original)))
(assert-equal "with the same contents"
              '(1 2) (let ((c (map-copy original))) (list (map-ref c :x) (map-ref c :y))))

(assert-equal "deleting an absent key does nothing"
              1 (let ((m {:a 1})) (map-delete! m :nope) (map-count m)))
(assert-equal "deleting the last key leaves an empty map"
              0 (let ((m {:a 1})) (map-delete! m :a) (map-count m)))
(assert-equal "and the key is really gone"
              #f (let ((m {:a 1 :b 2})) (map-delete! m :a) (map-has? m :a)))

;;--- string keys compare by value -----------------------------------------
;; A string key compares by its characters, as string=? does: R7RS-large's
;; default comparator, JavaScript's Map and Clojure agree. Every other key
;; compares by identity, because a keyword or a symbol is interned. Strings
;; used to compare by identity too, so {"a" 1 "a" 2} held two entries, and
;; no string built at run time found a key.
(define sk {"a" 1 "b" 2 "a" 3})
(assert-equal "a repeated string key is one entry" 2 (map-count sk))
(assert-equal "the last value wins, at the first position"
              '(3 ("a" "b")) (list (map-ref sk "a") (map-keys sk)))
(assert-equal "a built string finds its key" 3 (map-ref sk (string #\a)))
(assert-equal "a string, a symbol and a keyword are three keys"
              '(3 1 2 3) (let ((m {}))
                           (map-set! m "a" 1) (map-set! m 'a 2) (map-set! m :a 3)
                           (list (map-count m) (map-ref m (string #\a)) (map-ref m 'a) (map-ref m :a))))

(define (skey i) (string-append "k" (number->string i)))
(for-each
 (lambda (n)
   (let ((m {})
         (tag (string-append " (" (number->string n) " string keys)")))
     (do ((i 0 (+ i 1))) ((= i n)) (map-set! m (skey i) i))
     (assert-true (string-append "built strings find every key" tag)
                  (let loop ((i 0)) (cond ((= i n) #t) ((eqv? (map-ref m (skey i)) i) (loop (+ i 1))) (else #f))))
     (map-set! m (skey 0) 'first)
     (assert-true (string-append "an equal string replaces the value in place" tag)
                  (and (eq? (map-ref m "k0") 'first) (= (map-count m) n) (equal? (car (map-keys m)) "k0")))
     (map-delete! m (skey 1))
     (assert-true (string-append "an equal string deletes the key" tag)
                  (and (not (map-has? m "k1")) (= (map-count m) (- n 1)) (eqv? (map-ref m (skey (- n 1))) (- n 1))))
     (assert-true (string-append "a copy finds its string keys" tag)
                  (eqv? (map-ref (map-copy m) (skey 2)) 2))))
 '(10 300))

;; A map owns its string keys: it stores a mutable string key as an immutable
;; copy, and shares an immutable one. The caller's string stays mutable, and
;; a change to it does not touch the map. A contract violation is not
;; catchable by guard (MANUAL section 3), so it is observed across a fiber.
(define (refused? thunk)
  (let ((f (future (thunk))))
    (run-fibers)
    (error-object? (touch/or-error f))))
(define fk (string-copy "key"))
(define fm {})
(map-set! fm fk 1)
(assert-equal "a mutable string stays mutable after it goes in as a key"
              "xey" (begin (string-set! fk 0 #\x) fk))
(assert-equal "and the change does not touch the map"
              '(1 #f) (list (map-ref fm "key") (map-has? fm "xey")))
(assert-equal "the map holds a copy" #f (eq? fk (car (map-keys fm))))
(assert-equal "and the copy is immutable"
              #t (refused? (lambda () (string-set! (car (map-keys fm)) 0 #\z))))
(assert-equal "a map literal copies a mutable key too"
              '("xb" 1) (let* ((s (string-append "a" "b")) (m {s 1}))
                          (string-set! s 0 #\x) (list s (map-ref m "ab"))))
(assert-equal "a literal key is shared, not copied"
              #t (let* ((k "lit") (m {})) (map-set! m k 1) (eq? k (car (map-keys m)))))
(assert-equal "so is a string of string->immutable-string"
              #t (let* ((k (string->immutable-string (string-copy "imm"))) (m {})) (map-set! m k 1) (eq? k (car (map-keys m)))))
(assert-equal "a new value for a key that is there already keeps the key"
              #t (let ((k0 (car (map-keys fm))) (s (string-copy "key")))
                   (map-set! fm s 2) (and (= (map-ref fm "key") 2) (eq? k0 (car (map-keys fm))))))
(assert-equal "a deleted key leaves the caller's string as it was"
              "yel" (let* ((s (string-copy "del")) (m {})) (map-set! m s 1) (map-delete! m "del")
                      (string-set! s 0 #\y) s))
(assert-equal "while its neighbours survive"
              2 (let ((m {:a 1 :b 2})) (map-delete! m :a) (map-ref m :b)))

;; SHALLOW, like every other -copy in Scheme. Worth pinning rather than
;; assuming, because a structure of nested maps — the obvious shape for
;; anything hierarchical — is only protected one level deep, and the
;; sharing is invisible until something writes through it.
(define outer {:inner {:v 1}})
(define shallow (map-copy outer))
(map-set! (map-ref shallow :inner) :v 42)
(assert-equal "map-copy is shallow: a nested map is shared"
              42 (map-ref (map-ref outer :inner) :v))

(assert-equal "map-copy refuses a non-map"
              'raised (guard (e (#t 'raised)) (map-copy 5)))

(suite-summary)
