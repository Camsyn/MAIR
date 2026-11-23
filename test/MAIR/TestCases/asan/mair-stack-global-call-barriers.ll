; RUN: env MAIR=1 %clang -asan -O1 -mllvm -asan-opt=false -mllvm -asan-use-stack-safety=false -mllvm -asan-instrumentation-with-call-threshold=0 -S -emit-llvm %s -o - | FileCheck %s --implicit-check-not='call void @__asan_load4(' --implicit-check-not='call void @__asan_load2('

; ASan barriers by object. @sync_free_update may synchronize and free. A
; stack or global object keeps its addressability across it, as far as the
; access is based on the object, whether in bounds or not. A heap object or
; one of unknown root may be freed, by this or another thread. Globals that
; another module may define, and dynamically initialized ones, can change at
; a synchronization (init-order checking).

target triple = "x86_64-unknown-linux-gnu"

@bytes = dso_local global [12 x i8] zeroinitializer, align 4
@short = dso_local global [10 x i8] zeroinitializer, align 4
@tls = thread_local global i32 0, align 4
@weak = weak global i32 0, align 4
@dyninit = dso_local global i32 0, align 4, sanitize_address_dyninit

declare void @publish(ptr)
declare i32 @sync_free_update(ptr captures(none)) nounwind willreturn memory(argmem: readwrite)
declare i32 @free_update(ptr captures(none)) nosync nounwind willreturn memory(argmem: readwrite)
declare void @__asan_poison_memory_region(ptr, i64)
declare noalias ptr @malloc(i64)

; Publishing the alloca lets another thread reach it, but not change its
; addressability.
define i32 @published_stack() sanitize_address {
; CHECK-LABEL: define {{.*}} @published_stack(
; CHECK: call void @publish(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @sync_free_update(
; CHECK: load volatile i32,
; CHECK: ret i32
  %buf = alloca [12 x i8], align 4
  call void @publish(ptr %buf)
  %tail = getelementptr inbounds i8, ptr %buf, i64 8
  %first = load volatile i32, ptr %tail, align 4
  %result = call i32 @sync_free_update(ptr %buf)
  %second = load volatile i32, ptr %tail, align 4
  ret i32 %result
}

; A variable offset from the alloca is still an access to the stack.
define i32 @variable_stack_offset(i64 %index) sanitize_address {
; CHECK-LABEL: define {{.*}} @variable_stack_offset(
; CHECK: call void @publish(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @sync_free_update(
; CHECK: load volatile i32,
; CHECK: ret i32
  %buf = alloca [12 x i8], align 4
  call void @publish(ptr %buf)
  %addr = getelementptr i32, ptr %buf, i64 %index
  %first = load volatile i32, ptr %addr, align 4
  %result = call i32 @sync_free_update(ptr %buf)
  %second = load volatile i32, ptr %addr, align 4
  ret i32 %result
}

; The wider check covers the earlier read.
define i32 @defined_global() sanitize_address {
; CHECK-LABEL: define {{.*}} @defined_global(
; CHECK: load volatile i16,
; CHECK: call i32 @sync_free_update(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: ret i32
  %slot = alloca i8
  %tail = getelementptr inbounds i8, ptr @bytes, i64 8
  %high = getelementptr inbounds i8, ptr %tail, i64 2
  %first = load volatile i16, ptr %high, align 2
  %result = call i32 @sync_free_update(ptr %slot)
  %second = load volatile i32, ptr %tail, align 4
  ret i32 %result
}

; Only the last two bytes of this global are in bounds; the reads are still
; reads of the global.
define i32 @straddles_global_end() sanitize_address {
; CHECK-LABEL: define {{.*}} @straddles_global_end(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @sync_free_update(
; CHECK: load volatile i32,
; CHECK: ret i32
  %slot = alloca i8
  %tail = getelementptr inbounds i8, ptr @short, i64 8
  %first = load volatile i32, ptr %tail, align 4
  %result = call i32 @sync_free_update(ptr %slot)
  %second = load volatile i32, ptr %tail, align 4
  ret i32 %result
}

define i32 @tls_global() sanitize_address {
; CHECK-LABEL: define {{.*}} @tls_global(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @sync_free_update(
; CHECK: load volatile i32,
; CHECK: ret i32
  %slot = alloca i8
  %first = load volatile i32, ptr @tls, align 4
  %result = call i32 @sync_free_update(ptr %slot)
  %second = load volatile i32, ptr @tls, align 4
  ret i32 %result
}

define i32 @heap() sanitize_address {
; CHECK-LABEL: define {{.*}} @heap(
; CHECK: call {{.*}}@malloc(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @free_update(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
  %slot = alloca i8
  %ptr = call ptr @malloc(i64 4)
  %first = load volatile i32, ptr %ptr, align 4
  %result = call i32 @free_update(ptr %slot)
  %second = load volatile i32, ptr %ptr, align 4
  ret i32 %result
}

define i32 @unknown(ptr %ptr) sanitize_address {
; CHECK-LABEL: define {{.*}} @unknown(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @free_update(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
  %slot = alloca i8
  %first = load volatile i32, ptr %ptr, align 4
  %result = call i32 @free_update(ptr %slot)
  %second = load volatile i32, ptr %ptr, align 4
  ret i32 %result
}

; A global is never freed, and a definition in another module is
; initialized before this code runs.
define i32 @weak_global() sanitize_address {
; CHECK-LABEL: define {{.*}} @weak_global(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call i32 @free_update(
; CHECK: load volatile i32,
; CHECK: call i32 @sync_free_update(
; CHECK: load volatile i32,
  %slot = alloca i8
  %first = load volatile i32, ptr @weak, align 4
  %result = call i32 @free_update(ptr %slot)
  %second = load volatile i32, ptr @weak, align 4
  %again = call i32 @sync_free_update(ptr %slot)
  %third = load volatile i32, ptr @weak, align 4
  ret i32 %result
}

; Init-order checking settles the shadow of a dynamic global before any user
; function runs.
define i32 @dynamic_initialization_order() sanitize_address {
; CHECK-LABEL: define {{.*}} @dynamic_initialization_order(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: fence acquire
; CHECK: load volatile i32,
  %first = load volatile i32, ptr @dyninit
  fence acquire
  %second = load volatile i32, ptr @dyninit
  ret i32 %second
}

; The ASan interface is not part of the user program's contract: a user
; program need not assume ASan exists. Declared as the interface declares it,
; the poisoning call is opaque, and a global ignores every cause anyway.
define i32 @poison_interface() sanitize_address {
; CHECK-LABEL: define {{.*}} @poison_interface(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call void @__asan_poison_memory_region(
; CHECK: load volatile i32,
  %first = load volatile i32, ptr @bytes, align 4
  call void @__asan_poison_memory_region(ptr @bytes, i64 8)
  %second = load volatile i32, ptr @bytes, align 4
  %result = add i32 %first, %second
  ret i32 %result
}

; An opaque call stays a barrier to heap and unknown objects.
define i32 @unknown_poison_interface(ptr %p) sanitize_address {
; CHECK-LABEL: define {{.*}} @unknown_poison_interface(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
; CHECK: call void @__asan_poison_memory_region(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32,
  %first = load volatile i32, ptr %p, align 4
  call void @__asan_poison_memory_region(ptr %p, i64 4)
  %second = load volatile i32, ptr %p, align 4
  %result = add i32 %first, %second
  ret i32 %result
}
