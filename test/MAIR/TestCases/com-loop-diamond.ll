; RUN: mair-opt -O1 %s | FileCheck %s
; RUN: mair-opt -O1 --disable-output %s

declare void @may_exit() nosync nofree

; COM hoists the branch-common `a[i]` read out of `then`/`else` into `header`,
; enabling LPOC to summarize all N iterations into a single contiguous range
; observation at the loop exit.
define i32 @loop_diamond_hoist_into_lpoc(ptr %a, i64 %n, i1 %mode) {
; CHECK-LABEL: mair graph of fn @loop_diamond_hoist_into_lpoc {
; CHECK:       loop-exit=%header,
; CHECK-NEXT:    o: read ptr %a, (4 + (4 * zext((18446744073709551615 + %n) to i67))), align 4
; CHECK-NOT:     o:
; CHECK:       }
; CHECK-LABEL: mair graph of fn @loop_diamond_hoist_into_lpoc of loop %header {
; CHECK-NOT:     o:
; CHECK:       }
entry:
  %pos = icmp ugt i64 %n, 0
  br i1 %pos, label %header, label %exit

header:
  %i = phi i64 [ 0, %entry ], [ %next, %latch ]
  %sum = phi i32 [ 0, %entry ], [ %sum.next, %latch ]
  %addr = getelementptr inbounds i32, ptr %a, i64 %i
  br i1 %mode, label %then, label %else

then:
  %v1 = load i32, ptr %addr, align 4
  br label %latch

else:
  %v2 = load i32, ptr %addr, align 4
  %v2.neg = sub i32 0, %v2
  br label %latch

latch:
  %v = phi i32 [ %v1, %then ], [ %v2.neg, %else ]
  %sum.next = add i32 %sum, %v
  %next = add nuw i64 %i, 1
  %more = icmp ult i64 %next, %n
  br i1 %more, label %header, label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %sum.next, %latch ]
  ret i32 %res
}

; Short-circuit condition prevents hoisting to `header`/`rhs`, but COM sinks the
; common `a[i]` read to `latch`, where LPOC still summarizes all N iterations!
define i32 @loop_short_circuit_sink_into_lpoc(ptr %a, i64 %n, i1 %c1, i1 %c2) {
; CHECK-LABEL: mair graph of fn @loop_short_circuit_sink_into_lpoc {
; CHECK:       loop-exit=%header,
; CHECK-NEXT:    o: read ptr %a, (4 + (4 * zext((18446744073709551615 + %n) to i67))), align 4
; CHECK-NOT:     o:
; CHECK:       }
; CHECK-LABEL: mair graph of fn @loop_short_circuit_sink_into_lpoc of loop %header {
; CHECK-NOT:     o:
; CHECK:       }
entry:
  %pos = icmp ugt i64 %n, 0
  br i1 %pos, label %header, label %exit

header:
  %i = phi i64 [ 0, %entry ], [ %next, %latch ]
  %sum = phi i32 [ 0, %entry ], [ %sum.next, %latch ]
  %addr = getelementptr inbounds i32, ptr %a, i64 %i
  br i1 %c1, label %rhs, label %else

rhs:
  br i1 %c2, label %then, label %else

then:
  %v1 = load i32, ptr %addr, align 4
  br label %latch

else:
  %v2 = load i32, ptr %addr, align 4
  %v2.neg = sub i32 0, %v2
  br label %latch

latch:
  %v = phi i32 [ %v1, %then ], [ %v2.neg, %else ]
  %sum.next = add i32 %sum, %v
  %next = add nuw i64 %i, 1
  %more = icmp ult i64 %next, %n
  br i1 %more, label %header, label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %sum.next, %latch ]
  ret i32 %res
}

; Sinking is blocked by a call that is not guaranteed to return, so the observation
; on the `left` arm cannot be delayed past `@may_exit()`.
define void @sink_blocked_by_may_exit(ptr %p, i1 %c1, i1 %c2) {
; CHECK-LABEL: mair graph of fn @sink_blocked_by_may_exit {
; CHECK:       o: read ptr %p, 4
; CHECK:       o: read ptr %p, 4
; CHECK:       }
entry:
  br i1 %c1, label %rhs, label %right

rhs:
  br i1 %c2, label %left, label %right

left:
  %a = load i32, ptr %p, align 4
  call void @may_exit()
  br label %merge

right:
  %b = load i32, ptr %p, align 4
  br label %merge

merge:
  ret void
}
