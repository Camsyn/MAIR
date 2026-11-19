; RUN: env MAIR=1 %clang -asan -O1 -mllvm -mair-pipeline=roe \
; RUN:   -mllvm -as-instrumentation-with-call-threshold=0 -S -emit-llvm %s -o - | FileCheck %s

target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

declare void @llvm.lifetime.start.p0(ptr captures(none))
declare void @llvm.lifetime.end.p0(ptr captures(none))
declare void @fill(ptr captures(none)) nosync nofree willreturn nounwind memory(argmem: readwrite)
declare void @may_stop() nosync nofree nounwind memory(none)
declare void @__asan_poison_memory_region(ptr captures(none), i64) nounwind willreturn

define i32 @caller_across_sync(ptr captures(none) %addr) sanitize_address {
; CHECK-LABEL: define {{.*}} @caller_across_sync(
; CHECK: call void @__asan_load4(
; CHECK-NEXT: {{.*}}load i32, ptr %addr
; CHECK: fence acquire
; CHECK: call void @__asan_load4(
; CHECK-NEXT: {{.*}}load i32, ptr %addr
; CHECK: ret i32
entry:
  %first = load i32, ptr %addr, align 4
  fence acquire
  call void @fill(ptr %addr)
  %second = load i32, ptr %addr, align 4
  %sum = add i32 %first, %second
  ret i32 %sum
}

; The dynamic offset keeps the two stack accesses eligible for ASan checks.
; The writes in fill prevent LLVM from replacing the second load by the first.
define i32 @private_across_sync(i64 %offset) sanitize_address {
; CHECK-LABEL: define {{.*}} @private_across_sync(
; CHECK: call void @__asan_load4(
; CHECK-NEXT: {{.*}}load i32,
; CHECK-NOT: call void @__asan_load4(
; CHECK: fence acquire
; CHECK-NOT: call void @__asan_load4(
; CHECK: {{.*}}load i32,
; CHECK-NOT: call void @__asan_load4(
; CHECK: ret i32
entry:
  %local = alloca [8 x i32], align 16
  %addr = getelementptr i32, ptr %local, i64 %offset
  call void @fill(ptr %local)
  %first = load i32, ptr %addr, align 4
  fence acquire
  call void @fill(ptr %local)
  %second = load i32, ptr %addr, align 4
  %sum = add i32 %first, %second
  ret i32 %sum
}

define i32 @private_two_lifetimes(i64 %offset) sanitize_address {
; CHECK-LABEL: define {{.*}} @private_two_lifetimes(
; CHECK: call void @__asan_load4(
; CHECK: load i32,
; CHECK: call void @fill(
; CHECK: call void @__asan_load4(
; CHECK: load i32,
; CHECK: ret i32
entry:
  %local = alloca [8 x i32], align 16
  %addr = getelementptr i32, ptr %local, i64 %offset
  call void @llvm.lifetime.start.p0(ptr %local)
  call void @fill(ptr %local)
  %first = load i32, ptr %addr, align 4
  call void @llvm.lifetime.end.p0(ptr %local)
  call void @llvm.lifetime.start.p0(ptr %local)
  call void @fill(ptr %local)
  %second = load i32, ptr %addr, align 4
  call void @llvm.lifetime.end.p0(ptr %local)
  %sum = add i32 %first, %second
  ret i32 %sum
}

define i32 @private_shadow_write(i64 %offset) sanitize_address {
; CHECK-LABEL: define {{.*}} @private_shadow_write(
; CHECK: call void @__asan_load4(
; CHECK: call void @__asan_poison_memory_region(
; CHECK: call void @__asan_load4(
; CHECK: ret i32
entry:
  %local = alloca [8 x i32], align 16
  %addr = getelementptr i32, ptr %local, i64 %offset
  call void @fill(ptr %local)
  %first = load i32, ptr %addr, align 4
  call void @__asan_poison_memory_region(ptr %local, i64 32)
  %second = load i32, ptr %addr, align 4
  %sum = add i32 %first, %second
  ret i32 %sum
}

; A later check in join can cover the optional earlier access only when
; control reaches join. Even a private stack object needs its early check.
define i32 @private_may_stop(i64 %offset, i1 %take) sanitize_address {
; CHECK-LABEL: define {{.*}} @private_may_stop(
; CHECK: br i1 %take, label %[[EARLY:[^, ]+]], label %[[JOIN:[^, ]+]]
; CHECK: [[EARLY]]:
; CHECK: call void @__asan_load4(
; CHECK-NEXT: {{.*}}load i32,
; CHECK: call void @may_stop()
; CHECK: [[JOIN]]:
; CHECK: call void @__asan_load4(
; CHECK-NEXT: {{.*}}load i32,
; CHECK: ret i32
entry:
  %local = alloca [8 x i32], align 16
  %addr = getelementptr i32, ptr %local, i64 %offset
  call void @fill(ptr %local)
  br i1 %take, label %early, label %join
early:
  %first = load i32, ptr %addr, align 4
  call void @may_stop()
  br label %join
join:
  %value = phi i32 [ %first, %early ], [ 0, %entry ]
  call void @fill(ptr %local)
  %second = load i32, ptr %addr, align 4
  %sum = add i32 %value, %second
  ret i32 %sum
}
