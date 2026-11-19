; RUN: mair-opt -passes=lpoc %s | FileCheck %s

; With offset=1 and count=0, the row pointer is poison and the loop exits
; before its first load. Its use as the GEP base cannot justify reading it
; at the exit. The summary can compute the start from the original offset.
define void @skip_dereference(ptr %base, i64 %offset, i64 %count) {
; CHECK-LABEL: mair graph of fn @skip_dereference {
; CHECK:       loop-exit=%header,
; CHECK-NEXT:    o: read period start=(%base + (2 * %offset)), stride=2, access-size=2, trips=
entry:
  %biased = add nsw i64 %offset, 9223372036854775807
  %recovered = add i64 %biased, -9223372036854775807
  %row = getelementptr i16, ptr %base, i64 %recovered
  br label %header

header:
  %index = phi i64 [ 0, %entry ], [ %next, %body ]
  %done = icmp eq i64 %index, %count
  br i1 %done, label %exit, label %body

body:
  %addr = getelementptr i16, ptr %row, i64 %index
  %v = load i16, ptr %addr
  %next = add nuw i64 %index, 1
  br label %header

exit:
  ret void
}
