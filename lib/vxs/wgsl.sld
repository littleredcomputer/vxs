;; The kernel compiler: Scheme to WGSL. See wgsl.scm.
(define-library (vxs wgsl)
  (export
   ;; compiling
   wgsl wgsl-compile wgsl-nested wgsl-code wgsl-type wgsl-body
   wgsl-result wgsl-type-of wgsl-stmts-of wgsl-code-of wgsl-type-name
   wgsl-number wgsl-join wgsl-underscore wgsl-reset-counter!
   with-wgsl-stage wgsl-define-terminal!
   ;; declarations and definitions
   wgsl-signatures wgsl-declare! wgsl-signature wgsl-forget-declaration!
   wgsl-fn-name wgsl-define-fn! wgsl-definitions-source wgsl-forget-definition!
   define-gpu define-dual wgsl-dual
   wgsl-fn-body wgsl-body-params wgsl-body-type wgsl-body-expr wgsl-forget-body!
   ;; shared read-only data
   shared-layout! shared-region shared-offset shared-size shared-preamble
   make-shared shared-view)
  (import (vxs base))
  (include "wgsl.scm"))
