; white_fs: a fragment function of opaque white, for the inside of CoreAnimation's rounded rectangles (metal/plugin/render.m)
source_filename = "white_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

define <4 x half> @white_fs() {
  ret <4 x half> <half 0xH3C00, half 0xH3C00, half 0xH3C00, half 0xH3C00>
}

!air.fragment = !{!0}
!air.version = !{!4}
!0 = !{ptr @white_fs, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4", !"air.arg_name", !"color0"}
!3 = !{}
!4 = !{i32 2, i32 4, i32 0}
