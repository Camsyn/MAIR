; RUN: env MAIR=1 %clang -tsan -O1 -mllvm -ts-omit-by-pointer-capturing=false -S -emit-llvm %s -o - | FileCheck %s --check-prefixes=CHECK,FREE
; RUN: env MAIR=1 %clang -tsan -O2 -mllvm -ts-omit-by-pointer-capturing=false -S -emit-llvm %s -o - | FileCheck %s --check-prefixes=CHECK,FREE
; RUN: env MAIR=1 %clang -tsan -O3 -mllvm -ts-omit-by-pointer-capturing=false -S -emit-llvm %s -o - | FileCheck %s --check-prefixes=CHECK,O3

target triple = "x86_64-unknown-linux-gnu"

declare void @fill(ptr captures(none)) nosync nofree nounwind willreturn memory(argmem: readwrite)
@shared = dso_local global i32 0
declare void @may_free(ptr) nosync nounwind willreturn
declare void @may_sync_and_free(ptr) nounwind willreturn
declare void @may_leave_and_free(ptr) nosync nounwind
declare void @llvm.lifetime.start.p0(ptr)
declare void @llvm.lifetime.end.p0(ptr)

define void @global_across_free(ptr %heap) sanitize_thread {
; CHECK-LABEL: define {{.*}} @global_across_free(
; FREE: call void @__tsan_read4(
; FREE: load volatile i32
; FREE: call void @may_free(
; FREE-NOT: call void @__tsan_read4(
; FREE: load volatile i32
; O3: call void @__tsan_read4(
; O3-NOT: call void @__tsan_read4(
; CHECK: ret void
  %first = load volatile i32, ptr @shared
  call void @may_free(ptr %heap)
  %second = load volatile i32, ptr @shared
  ret void
}

define void @unknown_across_free(ptr %heap) sanitize_thread {
; CHECK-LABEL: define {{.*}} @unknown_across_free(
; FREE: call void @__tsan_read4(
; FREE: load volatile i32
; FREE: call void @may_free(
; FREE: call void @__tsan_read4(
; FREE: load volatile i32
; O3: call void @__tsan_read4(
; O3-NOT: call void @__tsan_read4(
; CHECK: ret void
  %first = load volatile i32, ptr %heap
  call void @may_free(ptr %heap)
  %second = load volatile i32, ptr %heap
  ret void
}

define void @unknown_across_sync_and_free(ptr %heap) sanitize_thread {
; CHECK-LABEL: define {{.*}} @unknown_across_sync_and_free(
; CHECK: call void @__tsan_read4(
; CHECK: load volatile i32
; CHECK: call void @may_sync_and_free(
; CHECK: call void @__tsan_read4(
; CHECK: load volatile i32
  %first = load volatile i32, ptr %heap, align 4
  call void @may_sync_and_free(ptr %heap)
  %second = load volatile i32, ptr %heap, align 4
  ret void
}

; A call that may not return is no backward barrier, so the read8 covers the
; read4 once -O3 ignores frees. See the TODO in classifyBarrier.
define void @unknown_across_possible_exit(ptr %heap) sanitize_thread {
; CHECK-LABEL: define {{.*}} @unknown_across_possible_exit(
; FREE: call void @__tsan_read4(
; FREE: load volatile i32
; O3-NOT: call void @__tsan_read4(
; CHECK: call void @may_leave_and_free(
; CHECK: call void @__tsan_read8(
; CHECK: load volatile i64
  %first = load volatile i32, ptr %heap, align 8
  call void @may_leave_and_free(ptr %heap)
  %second = load volatile i64, ptr %heap, align 8
  ret void
}

define void @forward_across_free(ptr %heap) sanitize_thread {
; CHECK-LABEL: define {{.*}} @forward_across_free(
; CHECK: call void @__tsan_read8(
; CHECK: load volatile i64
; CHECK: call void @may_leave_and_free(
; FREE: call void @__tsan_read4(
; O3-NOT: call void @__tsan_read4(
; CHECK: load volatile i32
  %first = load volatile i64, ptr %heap, align 8
  call void @may_leave_and_free(ptr %heap)
  %second = load volatile i32, ptr %heap, align 8
  ret void
}

define void @backward_across_free(ptr %heap) sanitize_thread {
; CHECK-LABEL: define {{.*}} @backward_across_free(
; FREE: call void @__tsan_read4(
; O3-NOT: call void @__tsan_read4(
; CHECK: load volatile i32
; CHECK: call void @may_free(
; CHECK: call void @__tsan_read8(
; CHECK: load volatile i64
  %first = load volatile i32, ptr %heap, align 8
  call void @may_free(ptr %heap)
  %second = load volatile i64, ptr %heap, align 8
  ret void
}

; TSan ignores stack lifetimes, so the second write covers the first.
define void @same_slot_two_lifetimes() sanitize_thread {
; CHECK-LABEL: define {{.*}} @same_slot_two_lifetimes(
; CHECK: call void @llvm.lifetime.start
; CHECK-NOT: call void @__tsan_write4(
; CHECK: store volatile i32 1,
; CHECK: call void @llvm.lifetime.end
; CHECK: call void @llvm.lifetime.start
; CHECK: call void @__tsan_write4(
; CHECK: store volatile i32 2,
  %slot = alloca i32, align 4
  call void @llvm.lifetime.start.p0(ptr %slot)
  call void @may_sync_and_free(ptr %slot)
  store volatile i32 1, ptr %slot, align 4
  call void @llvm.lifetime.end.p0(ptr %slot)
  call void @llvm.lifetime.start.p0(ptr %slot)
  store volatile i32 2, ptr %slot, align 4
  call void @llvm.lifetime.end.p0(ptr %slot)
  ret void
}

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
