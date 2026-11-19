; RUN: env MAIR=1 %clang -asan -O1 -mllvm -asan-opt=false -mllvm -asan-instrumentation-with-call-threshold=0 -S -emit-llvm %s -o - | FileCheck %s --implicit-check-not='call void @__asan_load4('

target triple = "x86_64-unknown-linux-gnu"

@published = global ptr null
declare void @fill(ptr captures(none)) nosync nofree nounwind willreturn memory(argmem: readwrite)
declare void @may_poison(ptr captures(none)) nosync nofree nounwind willreturn
declare i32 @wait() memory(read) nounwind willreturn
declare void @may_exit() nosync memory(none) nounwind
declare i32 @update_arg(ptr captures(none)) nosync nounwind willreturn memory(argmem: readwrite)

; The same storage can have a different shadow after a handoff. Publishing
; the alloca makes both checks necessary on opposite sides of the release.
define i32 @captured(i64 %index) sanitize_address {
; CHECK-LABEL: define {{.*}} @captured(
; CHECK: call void @__asan_load4(
; CHECK: load i32,
; CHECK: fence release
; CHECK: call void @__asan_load4(
; CHECK: load i32,
  %buf = alloca [8 x i32], align 16
  store ptr %buf, ptr @published
  %ptr = getelementptr [8 x i32], ptr %buf, i64 0, i64 %index
  call void @fill(ptr %buf)
  %first = load i32, ptr %ptr, align 4
  fence release
  call void @fill(ptr %buf)
  %second = load i32, ptr %ptr, align 4
  %sum = add i32 %first, %second
  ret i32 %sum
}

; Another thread cannot change this alloca's shadow through the release.
define i32 @local(i64 %index) sanitize_address {
; CHECK-LABEL: define {{.*}} @local(
; CHECK: call void @__asan_load4(
; CHECK-NEXT: {{.*}}load i32,
; CHECK-NOT: call void @__asan_load4(
; CHECK: fence release
; CHECK-NOT: call void @__asan_load4(
; CHECK: load i32,
; CHECK-NOT: call void @__asan_load4(
; CHECK: ret i32
  %buf = alloca [8 x i32], align 16
  %ptr = getelementptr [8 x i32], ptr %buf, i64 0, i64 %index
  call void @fill(ptr %buf)
  %first = load i32, ptr %ptr, align 4
  fence release
  call void @fill(ptr %buf)
  %second = load i32, ptr %ptr, align 4
  %sum = add i32 %first, %second
  ret i32 %sum
}

; A callee can change the local shadow while borrowing the pointer.
define i32 @borrowed(i64 %index) sanitize_address {
; CHECK-LABEL: define {{.*}} @borrowed(
; CHECK: call void @__asan_load4(
; CHECK: load i32,
; CHECK: call void @may_poison(
; CHECK: call void @__asan_load4(
; CHECK: load i32,
  %buf = alloca [8 x i32], align 16
  %ptr = getelementptr [8 x i32], ptr %buf, i64 0, i64 %index
  call void @fill(ptr %buf)
  %first = load i32, ptr %ptr, align 4
  call void @may_poison(ptr %buf)
  %second = load i32, ptr %ptr, align 4
  %sum = add i32 %first, %second
  ret i32 %sum
}

; A readonly callee can acquire a publication from another thread.
define i32 @readonly_sync(ptr %ptr) sanitize_address {
; CHECK-LABEL: define {{.*}} @readonly_sync(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @wait()
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
  %first = load volatile i32, ptr %ptr, align 4
  %ready = call i32 @wait()
  %second = load volatile i32, ptr %ptr, align 4
  %sum = add i32 %first, %second
  %result = add i32 %sum, %ready
  ret i32 %result
}

; The later, wider check might never run even for a thread-local object.
define i64 @local_may_exit(i64 %index) sanitize_address {
; CHECK-LABEL: define {{.*}} @local_may_exit(
; CHECK: call void @__asan_load4(
; CHECK: load i32,
; CHECK: call void @may_exit()
; CHECK: call void @__asan_load8(
; CHECK: load i64,
  %buf = alloca [8 x i64], align 16
  %ptr = getelementptr [8 x i64], ptr %buf, i64 0, i64 %index
  %high = getelementptr i8, ptr %ptr, i64 4
  call void @fill(ptr %buf)
  %first = load i32, ptr %high, align 4
  call void @may_exit()
  call void @fill(ptr %buf)
  %second = load i64, ptr %ptr, align 8
  %ext = zext i32 %first to i64
  %sum = add i64 %second, %ext
  ret i64 %sum
}

; A nofree call can write shadow through an unknown argument even when the
; observed array stays private. The second fill keeps both data loads live.
define i32 @local_shadow_argument(ptr %shadow, i64 %index) sanitize_address {
; CHECK-LABEL: define {{.*}} @local_shadow_argument(
; CHECK: call void @__asan_load4(
; CHECK: load i32, ptr %ptr,
; CHECK: call void @fill(ptr %shadow)
; CHECK: call void @__asan_load4(
; CHECK: load i32, ptr %ptr,
  %buf = alloca [8 x i32], align 16
  %ptr = getelementptr [8 x i32], ptr %buf, i64 0, i64 %index
  call void @fill(ptr %buf)
  %first = load i32, ptr %ptr, align 4
  call void @fill(ptr %shadow)
  call void @fill(ptr %buf)
  %second = load i32, ptr %ptr, align 4
  %sum = add i32 %first, %second
  ret i32 %sum
}

; The only writable argument is the ordinary stack slot being checked.
; The call may change its contents while preserving the slot and its shadow.
define i32 @local_argmem_call(i64 %index) sanitize_address {
; CHECK-LABEL: define {{.*}} @local_argmem_call(
; CHECK: call void @__asan_load4(
; CHECK: load i32, ptr %ptr,
; CHECK: call i32 @update_arg(
; CHECK: load i32, ptr %ptr,
; CHECK: ret i32
  %slot = alloca [8 x i32], align 16
  %ptr = getelementptr [8 x i32], ptr %slot, i64 0, i64 %index
  call void @fill(ptr %slot)
  %first = load i32, ptr %ptr, align 4
  %value = call i32 @update_arg(ptr %slot)
  %second = load i32, ptr %ptr, align 4
  %sum = add i32 %first, %second
  %result = add i32 %sum, %value
  ret i32 %result
}

; The same call lacks nofree, so the shared pointer keeps both checks.
; Volatile keeps both data loads when the call writes to a separate slot.
define i32 @shared_argmem_call(ptr %ptr) sanitize_address {
; CHECK-LABEL: define {{.*}} @shared_argmem_call(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32, ptr %ptr,
; CHECK: call i32 @update_arg(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32, ptr %ptr,
  %slot = alloca [8 x i32], align 16
  %first = load volatile i32, ptr %ptr, align 4
  %value = call i32 @update_arg(ptr %slot)
  %second = load volatile i32, ptr %ptr, align 4
  %sum = add i32 %first, %second
  %result = add i32 %sum, %value
  ret i32 %result
}
