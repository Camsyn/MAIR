; RUN: env MAIR=1 %clang -asan -O1 -mllvm -asan-opt=false -mllvm -asan-use-stack-safety=false -mllvm -asan-instrumentation-with-call-threshold=0 -S -emit-llvm %s -o - | FileCheck %s --implicit-check-not='call void @__asan_load4(' --implicit-check-not='call void @__asan_load2('

target triple = "x86_64-unknown-linux-gnu"

@bytes = dso_local global [12 x i8] zeroinitializer, align 4
@short = dso_local global [10 x i8] zeroinitializer, align 4
@tls = thread_local global i32 0, align 4
@weak = weak global i32 0, align 4
@odr = weak_odr global i32 0, align 4
@dyninit = dso_local global i32 0, align 4, sanitize_address_dyninit

declare void @publish(ptr)
declare i32 @update(ptr captures(none)) nosync nounwind memory(argmem: readwrite)
declare i32 @sync_update(ptr captures(none)) nounwind willreturn memory(argmem: readwrite)
declare void @__asan_poison_memory_region(ptr, i64) nosync nofree nounwind willreturn
declare noalias ptr @malloc(i64)

; Publishing the pointer does not change the bounds of its stack allocation.
; Only the earlier check can cover both accesses when the call may not return.
define i32 @published_stack() sanitize_address {
; CHECK-LABEL: define {{.*}} @published_stack(
; CHECK: call void @publish(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @update(
; CHECK: load volatile i32,
; CHECK: ret i32
  %buf = alloca [12 x i8], align 4
  call void @publish(ptr %buf)
  %tail = getelementptr inbounds i8, ptr %buf, i64 8
  %first = load volatile i32, ptr %tail, align 4
  %result = call i32 @update(ptr %buf)
  %second = load volatile i32, ptr %tail, align 4
  ret i32 %result
}

; The wider check covers the earlier read only when the call returns.
define i32 @defined_global() sanitize_address {
; CHECK-LABEL: define {{.*}} @defined_global(
; CHECK: load volatile i16,
; CHECK: call i32 @update(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: ret i32
  %slot = alloca i8
  %tail = getelementptr inbounds i8, ptr @bytes, i64 8
  %high = getelementptr inbounds i8, ptr %tail, i64 2
  %first = load volatile i16, ptr %high, align 2
  %result = call i32 @update(ptr %slot) willreturn
  %second = load volatile i32, ptr %tail, align 4
  ret i32 %result
}

; Only the last two bytes of this global are in bounds.
define i32 @straddles_global_end() sanitize_address {
; CHECK-LABEL: define {{.*}} @straddles_global_end(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @update(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
  %slot = alloca i8
  %tail = getelementptr inbounds i8, ptr @short, i64 8
  %first = load volatile i32, ptr %tail, align 4
  %result = call i32 @update(ptr %slot)
  %second = load volatile i32, ptr %tail, align 4
  ret i32 %result
}

define i32 @variable_stack_offset(i64 %index) sanitize_address {
; CHECK-LABEL: define {{.*}} @variable_stack_offset(
; CHECK: call void @publish(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @update(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
  %buf = alloca [12 x i8], align 4
  call void @publish(ptr %buf)
  %addr = getelementptr i32, ptr %buf, i64 %index
  %first = load volatile i32, ptr %addr, align 4
  %result = call i32 @update(ptr %buf)
  %second = load volatile i32, ptr %addr, align 4
  ret i32 %result
}

define i32 @heap() sanitize_address {
; CHECK-LABEL: define {{.*}} @heap(
; CHECK: call {{.*}}@malloc(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @update(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
  %slot = alloca i8
  %ptr = call ptr @malloc(i64 4)
  call void @publish(ptr %ptr)
  %first = load volatile i32, ptr %ptr, align 4
  %result = call i32 @update(ptr %slot)
  %second = load volatile i32, ptr %ptr, align 4
  ret i32 %result
}

define i32 @unknown(ptr %ptr) sanitize_address {
; CHECK-LABEL: define {{.*}} @unknown(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @update(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
  %slot = alloca i8
  %first = load volatile i32, ptr %ptr, align 4
  %result = call i32 @update(ptr %slot)
  %second = load volatile i32, ptr %ptr, align 4
  ret i32 %result
}

define i32 @tls_global() sanitize_address {
; CHECK-LABEL: define {{.*}} @tls_global(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @update(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
  %slot = alloca i8
  %first = load volatile i32, ptr @tls, align 4
  %result = call i32 @update(ptr %slot)
  %second = load volatile i32, ptr @tls, align 4
  ret i32 %result
}

define i32 @weak_global() sanitize_address {
; CHECK-LABEL: define {{.*}} @weak_global(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @update(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
  %slot = alloca i8
  %first = load volatile i32, ptr @weak, align 4
  %result = call i32 @update(ptr %slot)
  %second = load volatile i32, ptr @weak, align 4
  ret i32 %result
}

define i32 @weak_odr_global() sanitize_address {
; CHECK-LABEL: define {{.*}} @weak_odr_global(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @update(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
  %slot = alloca i8
  %first = load volatile i32, ptr @odr, align 4
  %result = call i32 @update(ptr %slot)
  %second = load volatile i32, ptr @odr, align 4
  ret i32 %result
}

define i32 @synchronizing_call() sanitize_address {
; CHECK-LABEL: define {{.*}} @synchronizing_call(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @sync_update(
; CHECK: load volatile i32,
; CHECK: fence acq_rel
; CHECK: load volatile i32,
  %slot = alloca i8
  %first = load volatile i32, ptr @bytes, align 4
  %result = call i32 @sync_update(ptr %slot)
  %second = load volatile i32, ptr @bytes, align 4
  fence acq_rel
  %third = load volatile i32, ptr @bytes, align 4
  ret i32 %result
}

define i32 @explicit_poison() sanitize_address {
; CHECK-LABEL: define {{.*}} @explicit_poison(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call void @__asan_poison_memory_region(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
  %first = load volatile i32, ptr @bytes, align 4
  call void @__asan_poison_memory_region(ptr @bytes, i64 8)
  %second = load volatile i32, ptr @bytes, align 4
  %result = add i32 %first, %second
  ret i32 %result
}

define i32 @dynamic_initialization_order() sanitize_address {
; CHECK-LABEL: define {{.*}} @dynamic_initialization_order(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: fence acquire
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
  %first = load volatile i32, ptr @dyninit
  fence acquire
  %second = load volatile i32, ptr @dyninit
  ret i32 %second
}

define i32 @unknown_writable_argument(ptr %shadow) sanitize_address {
; CHECK-LABEL: define {{.*}} @unknown_writable_argument(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @update(ptr %shadow)
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
  %first = load volatile i32, ptr @bytes, align 4
  %result = call i32 @update(ptr %shadow)
  %second = load volatile i32, ptr @bytes, align 4
  ret i32 %result
}
