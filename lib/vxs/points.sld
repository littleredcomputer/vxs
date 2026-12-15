;; Instanced points in 3D, and the orbit camera: see points.scm.
(define-library (vxs points)
  (export points-stride points-stride-wgsl make-points points-view
          point-set! point-x point-y point-z make-camera camera-yaw
          camera-pitch camera-distance camera-fov camera-yaw-set!
          camera-pitch-set! camera-distance-set! points-wgsl)
  (import (vxs base))
  (include "points.scm"))
