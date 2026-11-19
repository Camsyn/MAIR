; RUN: env MAIR=1 %clang -tsan -O1 -mllvm -ts-omit-by-pointer-capturing=false -S -emit-llvm %s -o - | FileCheck %s

target triple = "x86_64-unknown-linux-gnu"

declare void @fill(ptr captures(none)) nosync nofree nounwind willreturn memory(argmem: readwrite)

; With native capture pruning disabled, the local access is a TSan candidate.
; The earlier wide read cannot cover the later narrow read across release.
define i64 @local_release(i64 %index) sanitize_thread {
; CHECK-LABEL: define {{.*}} @local_release(
; CHECK: call void @__tsan_read8(
; CHECK: call void @__tsan_atomic_thread_fence(
; CHECK: call void @__tsan_read4(
; CHECK: ret i64
  %buf = alloca [8 x i64], align 8
  %ptr = getelementptr [8 x i64], ptr %buf, i64 0, i64 %index
  %high = getelementptr i8, ptr %ptr, i64 4
  call void @fill(ptr %buf)
  %wide = load i64, ptr %ptr, align 8
  fence release
  call void @fill(ptr %buf)
  %narrow = load i32, ptr %high, align 4
  %ext = zext i32 %narrow to i64
  %sum = add i64 %wide, %ext
  ret i64 %sum
}

; The later wide read cannot cover the earlier narrow read across acquire,
; including when the compare-exchange acquires only on failure.
define i64 @failure_acquire(ptr %ptr, ptr %flag) sanitize_thread {
; CHECK-LABEL: define {{.*}} @failure_acquire(
; CHECK: call void @__tsan_read4(
; CHECK: call {{.*}}@__tsan_atomic32_compare_exchange_val(
; CHECK: call void @__tsan_read8(
; CHECK: ret i64
  %high = getelementptr i8, ptr %ptr, i64 4
  %narrow = load volatile i32, ptr %high, align 4
  %exchange = cmpxchg ptr %flag, i32 0, i32 1 monotonic acquire
  %wide = load volatile i64, ptr %ptr, align 8
  %ext = zext i32 %narrow to i64
  %sum = add i64 %wide, %ext
  ret i64 %sum
}

; An acquire still permits an earlier wider read to cover the later read.
define i64 @forward_acquire(ptr %ptr) sanitize_thread {
; CHECK-LABEL: define {{.*}} @forward_acquire(
; CHECK: call void @__tsan_read8(
; CHECK: call void @__tsan_atomic_thread_fence(
; CHECK-NOT: call void @__tsan_read4(
; CHECK: ret i64
  %high = getelementptr i8, ptr %ptr, i64 4
  %wide = load volatile i64, ptr %ptr, align 8
  fence acquire
  %narrow = load volatile i32, ptr %high, align 4
  %ext = zext i32 %narrow to i64
  %sum = add i64 %wide, %ext
  ret i64 %sum
}
