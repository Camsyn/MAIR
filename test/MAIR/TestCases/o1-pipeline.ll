; RUN: mair-opt -O1 %s | FileCheck %s
; RUN: mair-opt -O1 --disable-output %s
; RUN: mair-opt -O1 %s > %t.o1
; RUN: mair-opt -passes="default<O1>" %s > %t.default
; RUN: diff -u %t.o1 %t.default
; RUN: not mair-opt -O1 -passes=simplifygraph %s 2>&1 | FileCheck %s --check-prefix=CONFLICT

; CONFLICT: -Og/-O1 cannot be combined with -passes

; default<O1> runs LocationMerge before CommonObservationMotion: on the right
; branch, `read %p, 4` and `read %p+4, 4` merge into `read %p, 8` first, so COM
; does not split that coalesced 8-byte check back into two 4-byte checks.
define void @o1_common_before_location_merge(ptr %p, ptr %q, i1 %cond) {
; CHECK-LABEL: mair graph of fn @o1_common_before_location_merge {
; CHECK:       pp4: preds=
; CHECK-NEXT:    o: read ptr %p, 4
; CHECK-NEXT:    o: read ptr %q, 4
; CHECK:       pp8: preds=
; CHECK-NEXT:    o: read ptr %p, 8
entry:
  br i1 %cond, label %left, label %right

left:
  %left.common = load i32, ptr %p, align 4
  %left.private = load i32, ptr %q, align 4
  ret void

right:
  %right.common = load i32, ptr %p, align 4
  %p4 = getelementptr i8, ptr %p, i64 4
  %right.private = load i32, ptr %p4, align 4
  ret void
}

define void @o1_location_merge_after_motion(ptr %p) {
; CHECK-LABEL: mair graph of fn @o1_location_merge_after_motion {
; CHECK:       pp3: preds=
; CHECK-NEXT:    o: read ptr %p, 4
; CHECK-NEXT:    o: write ptr %p + 4, 4
; CHECK-NEXT:    o: read ptr %p + 8, 4
entry:
  %p8 = getelementptr i8, ptr %p, i64 8
  %v8 = load i32, ptr %p8, align 4
  %v0 = load i32, ptr %p, align 4
  %p4 = getelementptr i8, ptr %p, i64 4
  store i32 %v0, ptr %p4, align 4
  ret void
}

define void @o1_loop_periodic_combine(ptr %p) {
; CHECK-LABEL: mair graph of fn @o1_loop_periodic_combine {
; CHECK:       pp8: loop-exit=%header, preds=
; CHECK-NEXT:    o: read ptr %p, 4
; CHECK-LABEL: mair graph of fn @o1_loop_periodic_combine of loop %header {
; CHECK:       pp3: preds=
; CHECK-EMPTY:
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %next, %header ]
  %pi = getelementptr i8, ptr %p, i64 %i
  %v = load i8, ptr %pi, align 1
  %next = add i64 %i, 1
  %done = icmp eq i64 %next, 4
  br i1 %done, label %exit, label %header

exit:
  ret void
}

; LocationMerge runs in the loop body before periodic combination: p[2i] and
; p[2i+1] become one 8-byte access with an 8-byte step, which LPOC turns into
; one contiguous range. Combining first would leave two 4-byte accesses with an
; 8-byte step, which only form a periodic region.
define void @o1_location_merge_before_periodic_combine(ptr %p) {
; CHECK-LABEL: mair graph of fn @o1_location_merge_before_periodic_combine {
; CHECK:       loop-exit=%header, preds=
; CHECK-NEXT:    o: write ptr %p, 32
; CHECK-NOT:     o:
; CHECK:       }
; CHECK-LABEL: mair graph of fn @o1_location_merge_before_periodic_combine of loop %header {
; CHECK-NOT:     o:
; CHECK:       }
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %next, %header ]
  %i.8 = shl nuw nsw i64 %i, 3
  %lo = getelementptr inbounds i8, ptr %p, i64 %i.8
  %hi = getelementptr inbounds i8, ptr %lo, i64 4
  store i32 0, ptr %lo, align 4
  store i32 1, ptr %hi, align 4
  %next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %next, 4
  br i1 %done, label %exit, label %header

exit:
  ret void
}

define void @o1_loop_invariant_motion(ptr %p, i32 %n) {
; CHECK-LABEL: mair graph of fn @o1_loop_invariant_motion {
; CHECK:       pp9: loop-preheader=%header, preds=
; CHECK-NEXT:    o: read ptr %p, 4
; CHECK-LABEL: mair graph of fn @o1_loop_invariant_motion of loop %header {
; CHECK:       pp3: preds=
; CHECK-EMPTY:
entry:
  br label %header

header:
  %i = phi i32 [ 0, %entry ], [ %next, %body ]
  %v = load i32, ptr %p, align 4
  %more = icmp slt i32 %i, %n
  br i1 %more, label %body, label %exit

body:
  %next = add i32 %i, 1
  br label %header

exit:
  ret void
}

define void @o1_redundant_cross_bb(ptr %p) {
; CHECK-LABEL: mair graph of fn @o1_redundant_cross_bb {
; CHECK:       pp1: preds=
; CHECK-NEXT:    o: read ptr %p, 8
; CHECK:       pp6: preds=
; CHECK-NOT:     o: read ptr %p, 4
entry:
  %wide = load i64, ptr %p, align 8
  br label %empty

empty:
  br label %tail

tail:
  %narrow = load i32, ptr %p, align 4
  ret void
}

define i32 @o1_hoist_synthesized_inner_range(ptr %p, i32 %n) {
; CHECK-LABEL: mair graph of fn @o1_hoist_synthesized_inner_range {
; CHECK:       loop-preheader=%outer.header,
; CHECK-NEXT:    o: read ptr %p, 128
; CHECK-LABEL: mair graph of fn @o1_hoist_synthesized_inner_range of loop %outer.header {
; CHECK-NOT:   o:
; CHECK:       loop-exit=%inner.header,
; CHECK-NOT:   o:
; CHECK:       }
; CHECK-LABEL: mair graph of fn @o1_hoist_synthesized_inner_range of loop %inner.header {
; CHECK-NOT:   o:
; CHECK:       }
entry:
  %enter = icmp sgt i32 %n, 0
  br i1 %enter, label %outer.header, label %exit

outer.header:
  %i = phi i32 [ 0, %entry ], [ %inext, %outer.latch ]
  %s.outer = phi i32 [ 0, %entry ], [ %s.exit, %outer.latch ]
  br label %inner.header

inner.header:
  %j = phi i32 [ 0, %outer.header ], [ %jnext, %inner.header ]
  %s.inner = phi i32 [ %s.outer, %outer.header ], [ %s.next, %inner.header ]
  %j64 = sext i32 %j to i64
  %addr = getelementptr inbounds i32, ptr %p, i64 %j64
  %v = load i32, ptr %addr, align 4
  %s.next = add i32 %s.inner, %v
  %jnext = add i32 %j, 1
  %inner.done = icmp eq i32 %jnext, 32
  br i1 %inner.done, label %outer.latch, label %inner.header

outer.latch:
  %s.exit = phi i32 [ %s.next, %inner.header ]
  %inext = add i32 %i, 1
  %outer.done = icmp eq i32 %inext, %n
  br i1 %outer.done, label %exit, label %outer.header

exit:
  %s.ret = phi i32 [ 0, %entry ], [ %s.exit, %outer.latch ]
  ret i32 %s.ret
}
