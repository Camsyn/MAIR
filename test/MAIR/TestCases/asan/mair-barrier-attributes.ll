; The nosync nofree callees below write only through a pointer to an ordinary
; stack slot. Those writes preserve ASan shadow. A later check can cover an
; earlier access if the call also returns (willreturn and nounwind).
; SanitizerCoverage callbacks preserve shadow, while container annotations
; change it.
;
; A loop whose iterations make the call is checked once after its exit only if
; the call is no barrier in either direction.
; RUN: env MAIR=1 %clang -asan -O1 -S -emit-llvm %s -o - | FileCheck %s --implicit-check-not='call void @__asan_report_load' --implicit-check-not='call void @__asan_loadN('

target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

declare void @ext()
declare i64 @nosync_nofree_willreturn(ptr captures(none)) nosync nofree willreturn nounwind memory(argmem: readwrite)
declare void @nosync_nofree(ptr captures(none)) nosync nofree nounwind memory(argmem: readwrite)
declare void @nosync_willreturn() nosync willreturn nounwind
declare void @__sanitizer_cov_trace_cmp8(i64, i64)
declare void @__sanitizer_annotate_contiguous_container(ptr, ptr, ptr, ptr)

define i64 @loop_nosync_nofree_willreturn(ptr %p, i64 %n) #0 {
; CHECK-LABEL: define {{.*}} @loop_nosync_nofree_willreturn(
; CHECK: load i64, ptr %addr,
; CHECK: call i64 @nosync_nofree_willreturn(
; CHECK: call void @__asan_loadN(
entry:
  %slot = alloca i8
  %guard = icmp sgt i64 %n, 0
  br i1 %guard, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %s = phi i64 [ 0, %entry ], [ %s.next, %loop ]
  %addr = getelementptr inbounds i64, ptr %p, i64 %i
  %v = load i64, ptr %addr, align 8
  %value = call i64 @nosync_nofree_willreturn(ptr %slot)
  %sum = add i64 %s, %v
  %s.next = add i64 %sum, %value
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  %r = phi i64 [ 0, %entry ], [ %s.next, %loop ]
  ret i64 %r
}

define i64 @loop_sancov(ptr %p, i64 %n, i64 %k) #0 {
; CHECK-LABEL: define {{.*}} @loop_sancov(
; CHECK-NOT: call void @__asan_report_load8
; CHECK: call void @__asan_loadN(
; CHECK-NOT: call void @__asan_report_load8
; CHECK: {{^}$}}
entry:
  %guard = icmp sgt i64 %n, 0
  br i1 %guard, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %s = phi i64 [ 0, %entry ], [ %s.next, %loop ]
  %addr = getelementptr inbounds i64, ptr %p, i64 %i
  %v = load i64, ptr %addr, align 8
  call void @__sanitizer_cov_trace_cmp8(i64 %v, i64 %k)
  %s.next = add i64 %s, %v
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  %r = phi i64 [ 0, %entry ], [ %s.next, %loop ]
  ret i64 %r
}

; The call may not return, so the exit is not certain to run after an
; iteration: the loop is not summarized.
define i64 @loop_nosync_nofree(ptr %p, i64 %n) #0 {
; CHECK-LABEL: define {{.*}} @loop_nosync_nofree(
; CHECK: call void @__asan_report_load8(
; CHECK: load i64, ptr %addr,
; CHECK: call void @nosync_nofree(
entry:
  %slot = alloca i8
  %guard = icmp sgt i64 %n, 0
  br i1 %guard, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %s = phi i64 [ 0, %entry ], [ %s.next, %loop ]
  %addr = getelementptr inbounds i64, ptr %p, i64 %i
  %v = load i64, ptr %addr, align 8
  %s.next = add i64 %s, %v
  call void @nosync_nofree(ptr %slot)
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  %r = phi i64 [ 0, %entry ], [ %s.next, %loop ]
  ret i64 %r
}

; The call may free memory, which ASan poisons.
define i64 @loop_nosync_willreturn(ptr %p, i64 %n) #0 {
; CHECK-LABEL: define {{.*}} @loop_nosync_willreturn(
; CHECK-NOT: call void @__asan_loadN(
; CHECK: call void @__asan_report_load8(
; CHECK: call void @nosync_willreturn()
; CHECK-NOT: call void @__asan_loadN(
; CHECK: {{^}$}}
entry:
  %guard = icmp sgt i64 %n, 0
  br i1 %guard, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %s = phi i64 [ 0, %entry ], [ %s.next, %loop ]
  %addr = getelementptr inbounds i64, ptr %p, i64 %i
  %v = load i64, ptr %addr, align 8
  %s.next = add i64 %s, %v
  call void @nosync_willreturn()
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  %r = phi i64 [ 0, %entry ], [ %s.next, %loop ]
  ret i64 %r
}

define i64 @loop_ext(ptr %p, i64 %n) #0 {
; CHECK-LABEL: define {{.*}} @loop_ext(
; CHECK-NOT: call void @__asan_loadN(
; CHECK: call void @__asan_report_load8(
; CHECK: call void @ext()
; CHECK-NOT: call void @__asan_loadN(
; CHECK: {{^}$}}
entry:
  %guard = icmp sgt i64 %n, 0
  br i1 %guard, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %s = phi i64 [ 0, %entry ], [ %s.next, %loop ]
  %addr = getelementptr inbounds i64, ptr %p, i64 %i
  %v = load i64, ptr %addr, align 8
  %s.next = add i64 %s, %v
  call void @ext()
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  %r = phi i64 [ 0, %entry ], [ %s.next, %loop ]
  ret i64 %r
}

; Only the SanitizerCoverage callbacks are let through: a container annotation
; poisons or unpoisons shadow.
define i64 @loop_annotate(ptr %p, i64 %n, ptr %m) #0 {
; CHECK-LABEL: define {{.*}} @loop_annotate(
; CHECK-NOT: call void @__asan_loadN(
; CHECK: call void @__asan_report_load8(
; CHECK: call void @__sanitizer_annotate_contiguous_container(
; CHECK-NOT: call void @__asan_loadN(
; CHECK: {{^}$}}
entry:
  %guard = icmp sgt i64 %n, 0
  br i1 %guard, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %s = phi i64 [ 0, %entry ], [ %s.next, %loop ]
  %addr = getelementptr inbounds i64, ptr %p, i64 %i
  %v = load i64, ptr %addr, align 8
  %s.next = add i64 %s, %v
  call void @__sanitizer_annotate_contiguous_container(ptr %m, ptr %m, ptr %m, ptr %m)
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  %r = phi i64 [ 0, %entry ], [ %s.next, %loop ]
  ret i64 %r
}

; Straight-line code: a call that may not return still lets an earlier check
; stand in for a later access of the same bytes. Volatile retains both loads.
define i64 @forward_nosync_nofree(ptr %p) #0 {
; CHECK-LABEL: define {{.*}} @forward_nosync_nofree(
; CHECK: call void @__asan_report_load8(
; CHECK: load volatile i64, ptr %p,
; CHECK: call void @nosync_nofree(
; CHECK: load volatile i64, ptr %p,
; CHECK: ret i64
entry:
  %slot = alloca i8
  %a = load volatile i64, ptr %p, align 8
  call void @nosync_nofree(ptr %slot)
  %b = load volatile i64, ptr %p, align 8
  %r = add i64 %a, %b
  ret i64 %r
}

; But a later check cannot stand in for an earlier access across that call:
; the 4-byte check stays.
define i64 @backward_nosync_nofree(ptr %p) #0 {
; CHECK-LABEL: define {{.*}} @backward_nosync_nofree(
; CHECK: call void @__asan_report_load4(
; CHECK: load volatile i32, ptr %hi,
; CHECK: call void @nosync_nofree(
; CHECK: call void @__asan_report_load8(
; CHECK: load volatile i64, ptr %p,
; CHECK: ret i64
entry:
  %slot = alloca i8
  %hi = getelementptr inbounds i8, ptr %p, i64 4
  %a = load volatile i32, ptr %hi, align 4
  call void @nosync_nofree(ptr %slot)
  %b = load volatile i64, ptr %p, align 8
  %a.ext = zext i32 %a to i64
  %r = add i64 %a.ext, %b
  ret i64 %r
}

; It can when the call returns.
define i64 @backward_nosync_nofree_willreturn(ptr %p) #0 {
; CHECK-LABEL: define {{.*}} @backward_nosync_nofree_willreturn(
; CHECK: load volatile i32, ptr %hi,
; CHECK: call i64 @nosync_nofree_willreturn(
; CHECK: call void @__asan_report_load8(
; CHECK: load volatile i64, ptr %p,
; CHECK: ret i64
entry:
  %slot = alloca i8
  %hi = getelementptr inbounds i8, ptr %p, i64 4
  %a = load volatile i32, ptr %hi, align 4
  %value = call i64 @nosync_nofree_willreturn(ptr %slot)
  %b = load volatile i64, ptr %p, align 8
  %a.ext = zext i32 %a to i64
  %sum = add i64 %a.ext, %b
  %r = add i64 %sum, %value
  ret i64 %r
}

attributes #0 = { nounwind sanitize_address }
