;;----------------------------------------------------------------------
;; vxs prelude — the standard library that ships inside the VM
;;
;; This file is EMBEDDED into the binary at build time (the Makefile
;; generates src/vx_prelude.h from it) and evaluated at the end of
;; VM::init_primitives, once every primitive exists. That placement is
;; what makes it different from lib/*.scm: those need `load`, which the
;; wasm build does not have, so they cannot reach the browser. The
;; prelude reaches every host — native, AOT, and wasm — without one.
;;
;; It is also the alternative to baking things into the compiler in C++.
;; A form earns a place in vx_compiler.h by needing binding structure or
;; a temporary — that is where gensyms and tail-position care are needed,
;; and where the capture bugs in `case` and `or` came from. Anything that
;; is a plain rearrangement or an ordinary procedure belongs here, in
;; Scheme, where it can be read and changed without a rebuild of both the
;; native and wasm targets.
;;
;; Pass --no-prelude to run on the bare kernel: primitives and compiler
;; special forms only, nothing defined below. Useful for measuring what
;; the prelude costs at startup, and for confirming that nothing in the
;; kernel has quietly grown a dependency on it.
;;----------------------------------------------------------------------

;; THE MACROS BELOW NAME WHAT THEY CALL as (@@ (vxs base) name). A macro's
;; expansion is compiled where it is used, and a library sees only what it
;; imports: (assert x) in a library that never imported `not` would
;; otherwise call that library's `not`, or nothing. The qualified name
;; reaches the built-in from anywhere. See "Libraries" in the MANUAL.

;; `force` is deliberately NOT here. It was a bootstrap snippet in
;; init_primitives reading (if (procedure? p) (p) p), placed BEFORE the C++
;; def_global("force", ...) that then silently overrode it — so it never
;; took effect, and moving the prelude to the end of init_primitives is
;; what exposed that. It should stay overridden: `procedure?` in vxs is
;; broad (vectors, maps and keywords are callable), so the Scheme version
;; calls anything callable rather than returning it, and
;; (force (vector 1 2 3)) evaluates to () instead of the vector. The C++
;; primitive tests is_closure, which is the right question. See layer 14.

;; assert as a macro rather than a procedure so the failing EXPRESSION —
;; not just its runtime-false value — appears in the error, the way most
;; Lisps' assert does. Not an R7RS procedure (R7RS doesn't standardize one
;; at all), but common enough across Schemes to be worth having in the
;; "things people reflexively reach for" sense.
(defmacro (assert expr)
  `(if ((@@ (vxs base) not) ,expr) ((@@ (vxs base) error) 'assert "assertion failed:" ',expr)))

;;--- printing ------------------------------------------------------------
;; How many elements of a view to show. #f shows all of them.
;;
;; Truncating costs nothing, because #<...> has no read syntax: a printed
;; form that `read` cannot consume is already not a faithful transcription
;; of the object, so it is under no obligation to show every element. What
;; it IS obliged to do is not flood a REPL with a million floats.
;;
;; Named the way Common Lisp's *print-length* and Emacs's print-length are
;; named, because it is the same knob for the same reason.
(define *view-print-length* 12)

;;--- threading macros ---------------------------------------------------
;; Clojure's -> and ->>. Pure syntactic rearrangement: every subform
;; appears exactly once, in source order, evaluated once, so there is no
;; temporary to capture and nothing for hygiene to get wrong. Threading
;; into an ordinary call also means tail position falls out of the normal
;; compiler path for free.
;;
;;   (-> x (f a) (g b))   =>  (g (f x a) b)      ; thread FIRST
;;   (->> x (f a) (g b))  =>  (g b (f a x))      ; thread LAST
;;
;; A bare symbol threads as a one-argument call, so (-> x f g) is (g (f x)).
;;
;; Both expand fully in a single macro call rather than re-emitting
;; themselves one step at a time — same result, one expansion instead of n,
;; and no dependence on the expander re-walking its own output.
;;
;; Note these are not the same thing as a `pipe` combinator, and should not
;; be merged with one: `pipe` returns a PROCEDURE you can pass around and
;; switch on, which is what makes a node graph compositional. -> is syntax
;; that applies immediately.

(defmacro (-> x . forms)
  (let loop ((acc x) (fs forms))
    (if (null? fs)
        acc
        (loop (let ((f (car fs)))
                (if (pair? f)
                    (cons (car f) (cons acc (cdr f)))
                    (list f acc)))
              (cdr fs)))))

(defmacro (->> x . forms)
  (let loop ((acc x) (fs forms))
    (if (null? fs)
        acc
        (loop (let ((f (car fs)))
                (if (pair? f)
                    (append f (list acc))
                    (list f acc)))
              (cdr fs)))))

;;--- define-record-type -------------------------------------------------
;; R7RS-small. A nominal type: a constructor, a predicate, accessors, and
;; optional modifiers.
;;
;;   (define-record-type <point>
;;     (make-point x y) point?
;;     (x point-x)
;;     (y point-y set-point-y!))
;;
;; A DISTINCT HEAP TYPE (ObjRecord), not a tagged vector. It began as the
;; latter — the classic portable trick — and the leaks were real: vector?
;; said #t so a vector? branch shadowed the predicate, (vector-set! p 0 'x)
;; destroyed the type because the tag was public, and it printed as
;; [(record-type <point>) 3 4]. The second is what decided it: a type you
;; can dismantle with an ordinary vector write is not a floor to build on.
;;
;; The type is a fresh descriptor per definition (itself a record, which
;; nothing outside the VM can take apart), so identity is by eq? and two
;; record types sharing a name stay distinct. Fields are fixed indices, so
;; an accessor is one indexed read rather than the linear scan a map
;; lookup would be.
;;
;; Fields omitted from the constructor are #f rather than unspecified,
;; which R7RS permits (it leaves them unspecified) and which is easier to
;; recognise when one has been forgotten.
;;
;; Explicit gensyms, for the same reason case-lambda needs them: the
;; accessors are built by a nested backquote, and sym# would rewrite per
;; template rather than consistently across them.
(defmacro (define-record-type type-name ctor-spec pred . specs)
  (let* ((field-specs (let take ((s specs))
                        (if (and (pair? s) (pair? (car s))) (cons (car s) (take (cdr s))) '())))
         ;; After the fields, options: :apply proc makes an instance
         ;; callable, (s x ...) being (proc s x ...); :write proc gives the
         ;; datum printed in an instance's place.
         (options (list-tail specs (length field-specs)))
         (option (lambda (k)
                   (let find ((o options))
                     (cond ((null? o) #f)
                           ((and (memq (car o) '(:apply :write)) (pair? (cdr o)))
                            (if (eq? (car o) k) (cadr o) (find (cddr o))))
                           (else (error "define-record-type: expected :apply or :write and a procedure, got"
                                        o))))))
         (_options (begin (option :apply) #t))
         (ctor-name   (car ctor-spec))
         (ctor-args   (cdr ctor-spec))
         (field-names (map car field-specs))
         ;; R7RS's constructor spec is a PROPER list of field names. A rest
         ;; argument silently produced a constructor whose extra arguments
         ;; went nowhere — (make-gf f . args) accepted (make-gf m 1 2) and
         ;; left args as #f — so it is refused rather than half-supported.
         (_ (let check ((a ctor-args))
              (cond ((null? a) #t)
                    ((not (pair? a))
                     (error "define-record-type: constructor takes a proper list of field names, not a rest argument"
                            ctor-spec))
                    (else (check (cdr a))))))
         ;; And every constructor argument must BE a declared field, or it
         ;; would be accepted as a parameter and then dropped on the floor.
         (__ (for-each (lambda (a)
                         (if (not (memq a field-names))
                             (error "define-record-type: constructor names a field that was not declared"
                                    a)))
                       ctor-args))
         (r (gensym)) (v (gensym))
         (index-of (lambda (f)
                     (let loop ((fs field-names) (i 0))
                       (cond ((null? fs) (error "define-record-type: unknown field" f))
                             ((eq? (car fs) f) i)
                             (else (loop (cdr fs) (+ i 1))))))))
    `(begin
       (define (,pred ,r) ((@@ (vxs base) %record-is?) ,r ,type-name))
       (define (,ctor-name ,@ctor-args)
         ((@@ (vxs base) %record) ,type-name ',type-name
                  ,@(map (lambda (f) (if (memq f ctor-args) f #f)) field-names)))
       ,@(apply append
          (map (lambda (spec)
                 (let* ((fname (car spec)) (acc (cadr spec))
                        (mod (if (pair? (cddr spec)) (caddr spec) #f))
                        (i (index-of fname)))
                   (cons `(define (,acc ,r)
                            (if ((@@ (vxs base) not) (,pred ,r))
                                ((@@ (vxs base) error) ,(string-append (symbol->string acc) ": wrong type") ,r))
                            ((@@ (vxs base) %record-ref) ,r ,i))
                         (if mod
                             (list `(define (,mod ,r ,v)
                                      (if ((@@ (vxs base) not) (,pred ,r))
                                          ((@@ (vxs base) error) ,(string-append (symbol->string mod) ": wrong type") ,r))
                                      ((@@ (vxs base) %record-set!) ,r ,i ,v)))
                             '()))))
               field-specs))
       ;; A fresh descriptor per definition, so identity is by eq? and two
       ;; record types sharing a name stay distinct. Defined last, so that
       ;; an option may name this form's own accessors; the procedures
       ;; above look the type up only when called.
       (define ,type-name ((@@ (vxs base) %make-record-type) ',type-name ,(option :apply) ,(option :write))))))

;;--- case-lambda --------------------------------------------------------
;; R7RS-small (originally SRFI 16, also in R6RS). A procedure with several
;; declared arities, dispatching on how many arguments it was given.
;;
;; The reason to want it over a rest argument is that a rest argument is
;; PERMISSIVE: (lambda (op . rest) ...) accepts anything and silently
;; ignores the extras. case-lambda names the shapes it accepts and refuses
;; the rest, which is the difference between an interface and a suggestion.
;;
;; Clauses are tried in order, so put the specific ones first — a clause
;; with a rest argument accepts every larger count and would shadow
;; anything after it.
;;
;; EXPLICIT GENSYMS rather than the sym# convention, and it is not a
;; stylistic choice: auto-gensym rewrites within ONE backquote template,
;; and the clause tests below are built by a second, nested one. Written
;; as n#, the binding and the references would land on different symbols —
;; which fails as an unbound-variable error at expansion, loudly, but only
;; once someone calls the macro.
(defmacro (case-lambda . clauses)
  (let ((args (gensym)) (n (gensym)))
    `(lambda ,args
       (let ((,n ((@@ (vxs base) length) ,args)))
         (cond
           ,@(map (lambda (clause)
                    (let* ((formals (car clause))
                           (body    (cdr clause))
                           ;; (a b) accepts exactly 2; (a . r) accepts 1 or
                           ;; more; a bare symbol accepts anything.
                           (spec (let loop ((f formals) (k 0))
                                   (cond ((null? f)   (list '(@@ (vxs base) =) k))
                                         ((symbol? f) (list '(@@ (vxs base) >=) k))
                                         (else (loop (cdr f) (+ k 1)))))))
                      (list (list (car spec) n (cadr spec))
                            (list '(@@ (vxs base) apply) (cons 'lambda (cons formals body)) args))))
                  clauses)
           (else ((@@ (vxs base) error) "case-lambda: no clause accepts this many arguments" ,n)))))))

;;--- define-once ---------------------------------------------------------
;; Common Lisp's defvar, under a name that says what it does: bind only
;; if unbound, so re-running the file preserves the value.
;;
;; The problem it names: `load` is textual inclusion with re-execution,
;; and the load graph is a diamond — a shared file runs once per PATH
;; through it. A top-level binding therefore has two possible lifetimes,
;; "this run of the file" and "the accumulated session", and a bare
;; define expresses only the first. For ordinary definitions the re-run
;; is harmlessly idempotent; for an ACCUMULATOR it is destructive: the
;; second visit's (define table {}) discards what other files registered
;; after the first. (A library loads once, so inside one a plain define
;; already has the longer lifetime.)
;;
;; WHEN TO REACH FOR IT: when the value's contents come from OUTSIDE the
;; defining file — a registry other files write into. If the file itself
;; computes everything in the value, use define, because a re-load should
;; refresh it. The function spelling is refused to keep that guidance
;; structural: a function is file-owned by definition, so there is
;; nothing a once-only function could protect.
;;
;; The cost, inherited from defvar: editing the INITIALIZER of a
;; define-once does not take on a re-load. Restart the session to see it.
(defmacro (define-once name init)
  (if (not (symbol? name))
      (error "define-once: takes a plain name — a function is file-owned, and a re-load should refresh it"
             name))
  `(if ((@@ (vxs base) not) ((@@ (vxs base) defined?) ',name)) (begin (define ,name ,init))))

;;--- file and string port wrappers --------------------------------------
;; These are Scheme rather than C++ subrs because unwind-protect provides
;; exactly the restore-on-every-exit guarantee they need, so the C++-RAII
;; version of that guarantee (ScopedOutPortRebind/ScopedPortCloser) could
;; go: the language has the feature natively. open-*-file still returns #f
;; on failure; these friendly wrappers signal a clear error instead of
;; silently returning unspecified, per the "no silent failures" policy.

(define (with-output-to-file filename thunk)
  (let ((port (open-output-file filename)))
    (if (not port)
        (error 'with-output-to-file "could not open file:" filename)
        (let ((prev (current-output-port)))
          (%set-current-output-port! port)
          (unwind-protect (thunk)
            (%set-current-output-port! prev)
            (close-output-port port))))))

;; Same shape as with-output-to-file: rebind, run, restore under
;; unwind-protect so an escape or a raise still restores the port. No close
;; needed — a string port owns no OS resource.
(define (with-output-to-string thunk)
  (let ((port (open-output-string))
        (prev (current-output-port)))
    (%set-current-output-port! port)
    (unwind-protect (begin (thunk) (get-output-string port))
      (%set-current-output-port! prev))))

;; --- Parameters (R7RS 4.2.6) ------------------------------------------
;; (make-parameter init [converter]) makes a procedure of no arguments
;; whose value parameterize can rebind for the extent of a body. The
;; bindings are per fiber: a fiber starts with its parent's, and nothing
;; it rebinds is seen by its parent or its siblings (Fiber::params).
;;
;; A parameter is a closure over its key, a pair holding its value
;; outside any parameterize and its converter. Asked with the private tag,
;; it hands parameterize that key. Its value is the innermost binding of
;; the key in %parameter-bindings, an alist, or the key's own.
(define %parameter-tag (list 'parameter))

(define (make-parameter init . converter)
  (let* ((convert (if (pair? converter) (car converter) (lambda (x) x)))
         (key (cons (convert init) convert)))
    (lambda args
      (cond ((null? args)
             (let ((b (assq key (%parameter-bindings))))
               (if b (cdr b) (car key))))
            ((eq? (car args) %parameter-tag) key)
            (else (error "a parameter takes no arguments" args))))))

;; The ports are R7RS parameters too, so (parameterize
;; ((current-output-port p)) ...) redirects. They keep their own per-fiber
;; slots, which display and friends read directly.
(define (%port-setter p)
  (cond ((eq? p current-output-port) %set-current-output-port!)
        ((eq? p current-input-port) %set-current-input-port!)
        (else #f)))

;; Bind each (parameter . value), converted, and answer what to restore:
;; the bindings before, and the ports before. Every value is converted
;; before anything is bound, so a converter that raises leaves nothing
;; changed.
(define (%parameterize! pairs)
  (let* ((before (list (%parameter-bindings) (current-output-port) (current-input-port)))
         (converted
          (map (lambda (pv)
                 (let ((set (%port-setter (car pv))))
                   (if set
                       (cons set (cdr pv))
                       (let ((key ((car pv) %parameter-tag)))
                         (cons key ((cdr key) (cdr pv)))))))
               pairs)))
    (let loop ((cs converted) (bindings (car before)))
      (cond ((null? cs) (%set-parameter-bindings! bindings))
            ((procedure? (caar cs)) ((caar cs) (cdar cs)) (loop (cdr cs) bindings))
            (else (loop (cdr cs) (cons (car cs) bindings)))))
    before))

(define (%unparameterize! before)
  (%set-parameter-bindings! (car before))
  (%set-current-output-port! (cadr before))
  (%set-current-input-port! (caddr before)))

;; The body is not in tail position: the restore must follow it, on a
;; normal exit, an escape or a raise alike (unwind-protect).
(defmacro (parameterize bindings . body)
  (let ((before (gensym)))
    `(let ((,before ((@@ (vxs base) %parameterize!)
                     ((@@ (vxs base) list) ,@(map (lambda (b) `((@@ (vxs base) cons) ,(car b) ,(cadr b))) bindings)))))
       (unwind-protect (let () ,@body)
         ((@@ (vxs base) %unparameterize!) ,before)))))

(define (call-with-output-string proc)
  (let ((port (open-output-string)))
    (proc port)
    (get-output-string port)))

(define (call-with-input-file filename proc)
  (let ((port (open-input-file filename)))
    (if (not port)
        (error 'call-with-input-file "could not open file:" filename)
        (unwind-protect (proc port) (close-input-port port)))))

(define (call-with-output-file filename proc)
  (let ((port (open-output-file filename)))
    (if (not port)
        (error 'call-with-output-file "could not open file:" filename)
        (unwind-protect (proc port) (close-output-port port)))))
