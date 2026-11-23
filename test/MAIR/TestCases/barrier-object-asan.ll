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

; The access is based on the stack slot, whatever its offset, and a stack
; object keeps its addressability across a synchronization.
define i32 @private_across_sync(i64 %offset) sanitize_address {
; CHECK-LABEL: define {{.*}} @private_across_sync(
; CHECK: call void @__asan_load4(
; CHECK-NEXT: {{.*}}load i32,
; CHECK-NOT: call void @__asan_load4(
; CHECK: fence acquire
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

; The slot's lifetime ends and starts again between the reads. MAIR does not
; track slots, so the end is an unmatched close and the start an unmatched
; open: the end may close a lifetime that was open at the earlier read, and
; the start leaves one open at the later one. Both reads keep a check. A
; scope, which starts and then ends, cancels instead.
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

; The ASan interface is not part of the user program's contract. Declared as
; the interface declares it, the call is opaque, and a stack object ignores
; synchronization and freeing.
define i32 @private_shadow_write(i64 %offset) sanitize_address {
; CHECK-LABEL: define {{.*}} @private_shadow_write(
; CHECK: call void @__asan_load4(
; CHECK: call void @__asan_poison_memory_region(
; CHECK-NOT: call void @__asan_load4(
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

; A later check in join covers the optional earlier access even though a
; call that may not return is no backward barrier today. See the TODO in
; classifyBarrier.
define i32 @private_may_stop(i64 %offset, i1 %take) sanitize_address {
; CHECK-LABEL: define {{.*}} @private_may_stop(
; CHECK: br i1 %take, label %[[EARLY:[^, ]+]], label %[[JOIN:[^, ]+]]
; CHECK: [[EARLY]]:
; CHECK-NOT: call void @__asan_load4(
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
