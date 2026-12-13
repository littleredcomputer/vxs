;;; ==========================================================
;;; Collapsed Gibbs for LDA, on the bars corpus
;;; ==========================================================
;;; The second caller written before its kernel, after mixture-gibbs.scm,
;;; and for the same reason: it says what a device sweep will be asked for.
;;;
;;; THE CORPUS is the bars problem of Griffiths and Steyvers ("Finding
;;; scientific topics", PNAS 2004): a 25-word vocabulary laid out as a 5x5
;;; grid, and ten topics that are its five rows and five columns, each
;;; uniform over its five words. A document mixes topics with Dirichlet
;;; weights. The topics ARE pictures, so recovery can be read off the screen.
;;;
;;; THE SAMPLER is their collapsed Gibbs: theta and phi are integrated out,
;;; and a token's topic is drawn from
;;;
;;;   p(z_i = k | z_-i, w)  ~  (n_dk + alpha) (n_kw + beta) / (n_k + V beta)
;;;
;;; with token i's own count removed from all three tables. It runs two
;;; ways. SEQUENTIAL is the textbook sampler: each draw sees every earlier
;;; one. SYNCHRONOUS draws every token from the counts at the start of the
;;; sweep -- AD-LDA (Newman et al., JMLR 2009) taken to one token per
;;; processor, and the only form a device sweep can take. Running both from
;;; the same start measures what the approximation costs here.
;;;
;;; THE SYNCHRONOUS SWEEP IS WRITTEN AS ITS KERNELS. Each step writes only
;;; its own cell, reads what it likes, and keeps nothing between cells --
;;; the diagonal write model -- so each is one dispatch, one thread a cell:
;;;
;;;   count-docs!    a cell per (d, k): document d's tokens with z = k
;;;   count-words!   a cell per (k, w): word w's tokens with z = k
;;;   count-topics!  a cell per k: the sum of row k of the word counts
;;;   draw-topics!   a cell per token: weigh the K topics, draw one
;;;
;;; COUNTS NEED NO SCATTER, which is the finding worth the file. A count
;;; looks like an indexed write -- n[z_i] += 1 -- which the device model
;;; refuses. But the words never change, so the tokens are grouped by word
;;; ONCE, on the host, and each (k, w) cell is then a sum over its own
;;; word's tokens: a reduction whose bounds are read from data. No atomics,
;;; deterministic, and N*K work, the same as the draw. Document counts are
;;; the same reduction over document groups, which the corpus already is.
;;;
;;; WHAT THAT ASKS OF THE IR:
;;;   - a sum-over whose bounds are data (off[w] .. off[w+1]), not a literal
;;;   - a categorical over a ROW of a table, which is the weight above
;;;   - a draw: an entry that writes a sampled index, not a score
;;; None of the three exists yet, so this file is their specification.
;;;
;;; MEASURED, from one shared random start, 500 documents of 40 tokens,
;;; snapshots every 5 sweeps (see TRACE): the sequential chain has all ten
;;; bars at sweep 95, the synchronous chain at sweep 115. Early on the lag
;;; is about double -- the first bar at 30 against 50, five bars at 45
;;; against 70 -- and then it closes. Same answer, about 20 more sweeps:
;;; stale counts cost iterations, not correctness, on this problem, and a
;;; device pays that in throughput, which is what a device has. The host
;;; pays 0.55 s a sequential sweep and 0.78 s a synchronous one, so 100
;;; sweeps run here; the figures above come from a run of 200.
;;;
;;; THE CONDITIONAL IS CHECKED BEFORE IT IS USED, on a corpus small enough
;;; to afford it: setting z_i to each k in turn and evaluating the collapsed
;;; log-joint gives the conditional as a ratio, by a route that shares no
;;; arithmetic with the formula above.

(load "lib/dist.scm")

;;--- the problem --------------------------------------------------------

(define SIDE 5)
(define V (* SIDE SIDE))
(define K (* 2 SIDE))
(define D 500)
(define L 40)
(define GEN-ALPHA 1.0)   ; the corpus's document mixtures
(define ALPHA 1.0)       ; the sampler's priors
(define BETA 0.1)
(define SWEEPS 100)
(define SEED 20261009)
(define TRACE "/tmp/lda-bars.trace")   ; every 5th sweep, both chains

;; Streams: 0 builds the corpus, 1 the starting topics, 2+s sweep s. A
;; token's draw in a sweep is addressed by (token, sweep), so it is the
;; same draw however the sweep is scheduled -- the property a device needs.
(define (draw-rng i stream) (rng-make i SEED stream))

(define (f64-view n)
  (let ((v (bytes-view (make-bytes (* n 8)) :f64)))
    (let loop ((i 0)) (if (< i n) (begin (view-set! v i 0.0) (loop (+ i 1)))))
    v))

(define (ix v i) (inexact->exact (view-ref v i)))

(define (uniform-weights)
  (let ((u (f64-view K)))
    (let loop ((k 0)) (if (< k K) (begin (view-set! u k 1.0) (loop (+ k 1)))))
    u))

;; Bar b is row b for b < SIDE, else column b - SIDE; j walks along it.
(define (bar-word b j)
  (if (< b SIDE) (+ (* b SIDE) j) (+ (* j SIDE) (- b SIDE))))

;;--- the corpus ---------------------------------------------------------
;; Tokens are document-major, so a document's tokens are a contiguous run
;; and doc-off is already the grouping count-docs! reduces over.

(define (make-corpus d l seed)
  (let* ((n (* d l))
         (r (rng-make 0 seed 0))
         (words (f64-view n)) (docs (f64-view n)) (doc-off (f64-view (+ d 1)))
         (alpha (f64-view K)) (along (f64-view SIDE)))
    (let loop ((k 0)) (if (< k K) (begin (view-set! alpha k GEN-ALPHA) (loop (+ k 1)))))
    (let loop ((j 0)) (if (< j SIDE) (begin (view-set! along j 1.0) (loop (+ j 1)))))
    (let per-doc ((di 0))
      (if (< di d)
          (let ((theta (random-dirichlet r alpha)))
            (view-set! doc-off di (* di l))
            (let per-token ((t 0))
              (if (< t l)
                  (let* ((i (+ (* di l) t))
                         (b (inexact->exact (random-categorical r theta)))
                         (j (inexact->exact (random-categorical r along))))
                    (view-set! docs i di)
                    (view-set! words i (bar-word b j))
                    (per-token (+ t 1)))))
            (per-doc (+ di 1)))))
    (view-set! doc-off d n)
    (let-values (((word-off word-tok) (group-by-word words n)))
      {:d d :n n :words words :docs docs :doc-off doc-off
       :word-off word-off :word-tok word-tok})))

;; The one scatter in the file, and it runs once, on the host: a counting
;; sort of token indices by word. Every sweep after reads it.
(define (group-by-word words n)
  (let ((off (f64-view (+ V 1))) (tok (f64-view n)) (cur (f64-view V)))
    (let loop ((i 0))
      (if (< i n)
          (let ((w (+ (ix words i) 1)))
            (view-set! off w (+ (view-ref off w) 1.0))
            (loop (+ i 1)))))
    (let loop ((w 1))
      (if (<= w V)
          (begin (view-set! off w (+ (view-ref off w) (view-ref off (- w 1))))
                 (loop (+ w 1)))))
    (let loop ((i 0))
      (if (< i n)
          (let* ((w (ix words i))
                 (at (+ (ix off w) (ix cur w))))
            (view-set! tok at i)
            (view-set! cur w (+ (view-ref cur w) 1.0))
            (loop (+ i 1)))))
    (values off tok)))

(define (make-counts c)
  {:ndk (f64-view (* (:d c) K)) :nkw (f64-view (* K V)) :nk (f64-view K)})

;;--- the kernels --------------------------------------------------------

;; Cell (d, k). Reads z over a run whose bounds come from doc-off.
(define (count-docs! c n z)
  (let ((off (:doc-off c)) (ndk (:ndk n)))
    (let per-cell ((cell 0))
      (if (< cell (* (:d c) K))
          (let* ((d (quotient cell K)) (k (modulo cell K)) (end (ix off (+ d 1))))
            (let sum ((i (ix off d)) (acc 0.0))
              (if (< i end)
                  (sum (+ i 1) (if (= (ix z i) k) (+ acc 1.0) acc))
                  (view-set! ndk cell acc)))
            (per-cell (+ cell 1)))))))

;; Cell (k, w). Reads z through word-tok -- a gather -- over word w's run.
(define (count-words! c n z)
  (let ((off (:word-off c)) (tok (:word-tok c)) (nkw (:nkw n)))
    (let per-cell ((cell 0))
      (if (< cell (* K V))
          (let* ((k (quotient cell V)) (w (modulo cell V)) (end (ix off (+ w 1))))
            (let sum ((j (ix off w)) (acc 0.0))
              (if (< j end)
                  (sum (+ j 1) (if (= (ix z (ix tok j)) k) (+ acc 1.0) acc))
                  (view-set! nkw cell acc)))
            (per-cell (+ cell 1)))))))

;; Cell k. A fixed-length reduction, which the IR already has.
(define (count-topics! n)
  (let ((nkw (:nkw n)) (nk (:nk n)))
    (let per-cell ((k 0))
      (if (< k K)
          (let sum ((w 0) (acc 0.0))
            (if (< w V)
                (sum (+ w 1) (+ acc (view-ref nkw (+ (* k V) w))))
                (begin (view-set! nk k acc) (per-cell (+ k 1)))))))))

;; The weight of topic k for token i, its own count removed. `own` is 1
;; when the counts still include token i at k, 0 when they do not, so one
;; formula serves the synchronous sweep (counts include everyone) and the
;; sequential one (the token was taken out first).
(define (topic-weight n d w k own)
  (* (+ (- (view-ref (:ndk n) (+ (* d K) k)) own) ALPHA)
     (/ (+ (- (view-ref (:nkw n) (+ (* k V) w)) own) BETA)
        (+ (- (view-ref (:nk n) k) own) (* V BETA)))))

;; Cell i. ws is K scratch floats -- registers, on a device.
(define (draw-topics! c n z znew stream ws)
  (let ((docs (:docs c)) (words (:words c)))
    (let per-token ((i 0))
      (if (< i (:n c))
          (let ((d (ix docs i)) (w (ix words i)) (zi (ix z i)))
            (let weigh ((k 0))
              (if (< k K)
                  (begin (view-set! ws k (topic-weight n d w k (if (= k zi) 1.0 0.0)))
                         (weigh (+ k 1)))))
            (view-set! znew i (random-categorical (draw-rng i stream) ws))
            (per-token (+ i 1)))))))

(define (count-all! c n z)
  (count-docs! c n z) (count-words! c n z) (count-topics! n))

;;--- the textbook sweep, for comparison ---------------------------------
;; Each token leaves the counts, is redrawn against everyone else's
;; current topic, and goes back in. Same draws by address as the kernels.

(define (bump! n d w k by)
  (let ((ndk (:ndk n)) (nkw (:nkw n)) (nk (:nk n)))
    (view-set! ndk (+ (* d K) k) (+ (view-ref ndk (+ (* d K) k)) by))
    (view-set! nkw (+ (* k V) w) (+ (view-ref nkw (+ (* k V) w)) by))
    (view-set! nk k (+ (view-ref nk k) by))))

(define (sweep-sequential! c n z stream ws)
  (let ((docs (:docs c)) (words (:words c)))
    (let per-token ((i 0))
      (if (< i (:n c))
          (let ((d (ix docs i)) (w (ix words i)))
            (bump! n d w (ix z i) -1.0)
            (let weigh ((k 0))
              (if (< k K)
                  (begin (view-set! ws k (topic-weight n d w k 0.0)) (weigh (+ k 1)))))
            (let ((k (random-categorical (draw-rng i stream) ws)))
              (view-set! z i k)
              (bump! n d w (inexact->exact k) 1.0))
            (per-token (+ i 1)))))))

;;--- the collapsed log-joint --------------------------------------------
;; log p(w | z) + log p(z), with phi and theta integrated out: a ratio of
;; Dirichlet normalisers per topic and per document.

(define (log-joint c n)
  (let ((lgb (lgamma BETA)) (lga (lgamma ALPHA)))
    (+ (let per-topic ((k 0) (acc 0.0))
         (if (< k K)
             (per-topic
              (+ k 1)
              (let per-word ((w 0) (a (+ acc (lgamma (* V BETA))
                                         (- (lgamma (+ (view-ref (:nk n) k) (* V BETA)))))))
                (if (< w V)
                    (per-word (+ w 1)
                              (+ a (lgamma (+ (view-ref (:nkw n) (+ (* k V) w)) BETA)) (- lgb)))
                    a)))
             acc))
       (let per-doc ((d 0) (acc 0.0))
         (if (< d (:d c))
             (per-doc
              (+ d 1)
              (let ((len (- (view-ref (:doc-off c) (+ d 1)) (view-ref (:doc-off c) d))))
                (let per-k ((k 0) (a (+ acc (lgamma (* K ALPHA))
                                        (- (lgamma (+ len (* K ALPHA)))))))
                  (if (< k K)
                      (per-k (+ k 1)
                             (+ a (lgamma (+ (view-ref (:ndk n) (+ (* d K) k)) ALPHA)) (- lga)))
                      a))))
             acc)))))

;;--- the check: the conditional, against ratios of the joint ------------

(define (normalise-logs! v)
  (let ((m (let loop ((k 0) (m -inf.0))
             (if (< k K) (loop (+ k 1) (max m (view-ref v k))) m))))
    (let ((tot (let loop ((k 0) (s 0.0))
                 (if (< k K) (loop (+ k 1) (+ s (exp (- (view-ref v k) m)))) s))))
      (let loop ((k 0))
        (if (< k K)
            (begin (view-set! v k (exp (- (view-ref v k) m (log tot))))
                   (loop (+ k 1))))))))

(define (check-conditional)
  (let* ((c (make-corpus 6 8 (+ SEED 1)))
         (n (make-counts c))
         (z (f64-view (:n c)))
         (ones (uniform-weights))
         (by-joint (f64-view K))
         (by-formula (f64-view K)))
    (let loop ((i 0))
      (if (< i (:n c))
          (begin (view-set! z i (random-categorical (draw-rng i 1) ones))
                 (loop (+ i 1)))))
    (let per-token ((i 0) (worst 0.0))
      (if (< i (:n c))
          (let ((zi (view-ref z i)) (d (ix (:docs c) i)) (w (ix (:words c) i)))
            (let per-k ((k 0))
              (if (< k K)
                  (begin (view-set! z i k)
                         (count-all! c n z)
                         (view-set! by-joint k (log-joint c n))
                         (per-k (+ k 1)))))
            (view-set! z i zi)
            (count-all! c n z)
            (let per-k ((k 0))
              (if (< k K)
                  (let ((own (if (= k (inexact->exact zi)) 1.0 0.0)))
                    (view-set! by-formula k (log (topic-weight n d w k own)))
                    (per-k (+ k 1)))))
            (normalise-logs! by-joint)
            (normalise-logs! by-formula)
            (per-token (+ i 1)
                       (let worse ((k 0) (m worst))
                         (if (< k K)
                             (worse (+ k 1) (max m (abs (- (view-ref by-joint k)
                                                            (view-ref by-formula k)))))
                             m))))
          worst))))

;;--- reading the result -------------------------------------------------

(define (phi n k w)
  (/ (+ (view-ref (:nkw n) (+ (* k V) w)) BETA) (+ (view-ref (:nk n) k) (* V BETA))))

;; For bar b, the topic holding the most of its mass, and how much.
(define (best-topic n b)
  (let loop ((k 0) (best 0) (mass -1.0))
    (if (< k K)
        (let ((m (let sum ((j 0) (s 0.0))
                   (if (< j SIDE) (sum (+ j 1) (+ s (phi n k (bar-word b j)))) s))))
          (if (> m mass) (loop (+ k 1) k m) (loop (+ k 1) best mass)))
        (cons best mass))))

;; A bar counts as found when one topic puts 90% of its mass on it.
(define (bars-found n)
  (let loop ((b 0) (found 0) (least 1.0))
    (if (< b K)
        (let ((m (cdr (best-topic n b))))
          (loop (+ b 1) (if (> m 0.9) (+ found 1) found) (min least m)))
        (cons found least))))

(define SHADES " .:+#@")

;; The learned topics as 5x5 pictures, in bar order, side by side.
(define (show-topics n)
  (let ((order (let loop ((b (- K 1)) (acc '()))
                 (if (< b 0) acc (loop (- b 1) (cons (car (best-topic n b)) acc))))))
    (let per-row ((row 0))
      (if (< row SIDE)
          (begin
            (display "  ")
            (for-each
             (lambda (k)
               (let ((top (let loop ((w 0) (m 0.0))
                            (if (< w V) (loop (+ w 1) (max m (phi n k w))) m))))
                 (let per-col ((col 0))
                   (if (< col SIDE)
                       (let* ((p (/ (phi n k (+ (* row SIDE) col)) top))
                              (s (min 5 (inexact->exact (floor (* p 5.999))))))
                         (display (string-ref SHADES s))
                         (per-col (+ col 1)))))
                 (display "  ")))
             order)
            (newline)
            (per-row (+ row 1)))))))

(define (r3 x) (/ (round (* 1000.0 x)) 1000.0))
(define (pad s n)
  (let ((t (if (string? s) s (number->string s))))
    (if (< (string-length t) n) (pad (string-append " " t) n) t)))

;;--- run ----------------------------------------------------------------

(display "LDA on bars: ") (display K) (display " topics, ") (display V)
(display " words, ") (display D) (display " documents of ") (display L)
(display " tokens") (newline)
(display "sampler alpha ") (display ALPHA) (display ", beta ") (display BETA) (newline)

(let ((worst (check-conditional)))
  (display "conditional vs ratio of joints, worst |difference|: ")
  (display worst) (newline)
  (if (> worst 1e-9)
      (error 'lda "the conditional disagrees with the joint" worst)))
(newline)

(define corpus (make-corpus D L SEED))
(define N (:n corpus))
(define ws (f64-view K))

;; One random start, shared, so the two chains differ only in schedule.
(define z0 (f64-view N))
(define ones (uniform-weights))
(let loop ((i 0))
  (if (< i N)
      (begin (view-set! z0 i (random-categorical (draw-rng i 1) ones)) (loop (+ i 1)))))

(define (copy-view v n)
  (let ((out (f64-view n)))
    (let loop ((i 0)) (if (< i n) (begin (view-set! out i (view-ref v i)) (loop (+ i 1)))))
    out))

(define z-seq (copy-view z0 N))
(define n-seq (make-counts corpus))
(count-all! corpus n-seq z-seq)

(define z-syn (copy-view z0 N))
(define z-next (f64-view N))
(define n-syn (make-counts corpus))

(define t-seq 0.0)
(define t-count 0.0)
(define t-draw 0.0)
(define (seconds thunk) (car (time thunk)))

;; A snapshot is one line: chain, sweep, log-joint, then phi row-major --
;; K topics of V words -- so a plotting script needs no reader for it.
(define snapshots '())
(define (snapshot! chain s n)
  (set! snapshots
        (cons (cons (list chain s (log-joint corpus n))
                    (let loop ((cell (- (* K V) 1)) (acc '()))
                      (if (< cell 0)
                          acc
                          (loop (- cell 1)
                                (cons (phi n (quotient cell V) (modulo cell V)) acc)))))
              snapshots)))

(display "sweep   sequential   synchronous") (newline)
(let sweep ((s 0))
  (if (<= s SWEEPS)
      (begin
        (if (> s 0)
            (let ((stream (+ 2 s)))
              (set! t-seq (+ t-seq (seconds (lambda ()
                (sweep-sequential! corpus n-seq z-seq stream ws)))))
              (set! t-draw (+ t-draw (seconds (lambda ()
                (draw-topics! corpus n-syn z-syn z-next stream ws)))))
              (let ((tmp z-syn)) (set! z-syn z-next) (set! z-next tmp))))
        (set! t-count (+ t-count (seconds (lambda () (count-all! corpus n-syn z-syn)))))
        (if (= 0 (modulo s 5))
            (begin (snapshot! "sequential" s n-seq)
                   (snapshot! "synchronous" s n-syn)
                   (display (pad s 5))
                   (display (pad (r3 (log-joint corpus n-seq)) 13))
                   (display (pad (r3 (log-joint corpus n-syn)) 14))
                   (newline)))
        (sweep (+ s 1)))))

(newline)
(let ((fs (bars-found n-seq)) (fy (bars-found n-syn)))
  (display "bars found, sequential:  ") (display (car fs)) (display "/") (display K)
  (display "   weakest bar's mass ") (display (r3 (cdr fs))) (newline)
  (display "bars found, synchronous: ") (display (car fy)) (display "/") (display K)
  (display "   weakest bar's mass ") (display (r3 (cdr fy))) (newline))
(newline)
(display "synchronous topics, in bar order:") (newline)
(show-topics n-syn)
(newline)
(display "host seconds per sweep: sequential ")
(display (r3 (/ t-seq SWEEPS)))
(display ", synchronous ") (display (r3 (/ (+ t-count t-draw) (+ SWEEPS 1))))
(display " (counts ") (display (r3 (/ t-count (+ SWEEPS 1))))
(display ", draw ") (display (r3 (/ t-draw SWEEPS))) (display ")") (newline)
(display "per synchronous sweep a device would do ") (display (* N K))
(display " weights and ") (display (* 2 N K)) (display " count reads, in four dispatches")
(newline)

(call-with-output-file TRACE
  (lambda (p)
    (for-each (lambda (snap)
                (for-each (lambda (x) (display x p) (display " " p))
                          (append (car snap) (cdr snap)))
                (newline p))
              (reverse snapshots))))
(display "wrote ") (display TRACE) (newline)
