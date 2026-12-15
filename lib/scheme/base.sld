;; (scheme base): R7RS-small's library of that name, as far as vxs
;; has it. Each name is the built-in, re-exported from (vxs base).
;;
;; Syntax the compiler gives every program and library, with no import:
;;   and begin case cond define do guard if import lambda let let*
;;   let*-values let-values letrec or quasiquote quote set! unless when
;;
;; Not yet in vxs:
;;   binary-port? boolean=? bytevector bytevector-append bytevector-copy
;;   bytevector-copy! bytevector-length bytevector-u8-ref
;;   bytevector-u8-set! bytevector? call-with-port char-ready? close-port
;;   cond-expand current-error-port define-syntax define-values
;;   dynamic-wind eof-object features file-error? floor-quotient
;;   floor-remainder floor/ get-output-bytevector include include-ci
;;   input-port-open? let-syntax letrec* letrec-syntax list-copy list-set!
;;   make-bytevector make-list open-input-bytevector
;;   open-output-bytevector output-port-open? peek-u8 raise-continuable
;;   read-bytevector read-bytevector! read-error? read-string read-u8
;;   string->utf8 string->vector string-copy! symbol=? syntax-error
;;   syntax-rules textual-port? truncate-quotient truncate-remainder
;;   truncate/ u8-ready? utf8->string vector->string vector-append
;;   vector-copy vector-copy! with-exception-handler write-bytevector
;;   write-string write-u8
(define-library (scheme base)
  (import (vxs base))
  (export
   * + - / < <= = > >= abs append apply assoc assq assv boolean? caar cadr
   call-with-current-continuation call-with-values call/cc car cdar cddr
   cdr ceiling char->integer char<=? char<? char=? char>=? char>? char?
   close-input-port close-output-port complex? cons current-input-port
   current-output-port define-record-type denominator eof-object? eq?
   equal? eqv? error error-object-irritants error-object-message
   error-object? even? exact exact-integer-sqrt exact-integer? exact? expt
   floor flush-output-port for-each gcd get-output-string inexact inexact?
   input-port? integer->char integer? lcm length list list->string
   list->vector list-ref list-tail list? make-parameter make-string
   make-vector map max member memq memv min modulo negative? newline not
   null? number->string number? numerator odd? open-input-string
   open-output-string output-port? pair? parameterize peek-char positive?
   procedure? quotient raise rational? rationalize read-char read-line
   real? remainder reverse round set-car! set-cdr! square string
   string->list string->number string->symbol string-append string-copy
   string-fill! string-for-each string-length string-map string-ref
   string-set! string<=? string<? string=? string>=? string>? string?
   substring symbol->string symbol? truncate values vector vector->list
   vector-fill! vector-for-each vector-length vector-map vector-ref
   vector-set! vector? write-char zero?))
