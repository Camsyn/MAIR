; RUN: env MAIR=1 %clang -asan -O1 -mllvm -asan-opt=false -mllvm -asan-use-stack-safety=false -mllvm -asan-instrumentation-with-call-threshold=0 -S -emit-llvm %s -o - | FileCheck %s --implicit-check-not='call void @__asan_load4('

target triple = "x86_64-unknown-linux-gnu"
declare void @llvm.lifetime.end.p0(ptr)
declare void @borrow(ptr captures(none))
declare noalias ptr @malloc(i64)
declare void @fill(ptr captures(none)) nosync nounwind willreturn memory(argmem: readwrite)
declare void @free(ptr)

; Any offset from the slot is an access to the stack, which keeps its
; addressability across the acquire.
define i32 @unbounded_private_stack(i64 %index) sanitize_address {
; CHECK-LABEL: define {{.*}} @unbounded_private_stack(
; CHECK: call void @__asan_load4(
; CHECK: load i32, ptr %addr
; CHECK: fence acquire
; CHECK: load i32, ptr %addr
  %slot = alloca [8 x i32]
  %addr = getelementptr i32, ptr %slot, i64 %index
  call void @fill(ptr %slot)
  %first = load i32, ptr %addr
  fence acquire
  call void @fill(ptr %slot)
  %second = load i32, ptr %addr
  %sum = add i32 %first, %second
  ret i32 %sum
}

; An end poisons the slot, so the later check covers the earlier read. A
; marker on any slot restricts every stack object: an access that cannot be
; attributed to a slot cannot rule the marker out.
define i32 @distinct_slots() sanitize_address {
; CHECK-LABEL: define {{.*}} @distinct_slots(
; CHECK: load volatile i32
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32
  %live = alloca i32
  %other = alloca i32
  call void @borrow(ptr %live)
  call void @borrow(ptr %other)
  %first = load volatile i32, ptr %live
  call void @llvm.lifetime.end.p0(ptr %other)
  %second = load volatile i32, ptr %live
  ret i32 %second
}

; The same holds for the object's own slot, which an end poisons as well.
define i32 @same_slot() sanitize_address {
; CHECK-LABEL: define {{.*}} @same_slot(
; CHECK: load volatile i32
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32
  %slot = alloca i32
  call void @borrow(ptr %slot)
  %first = load volatile i32, ptr %slot
  call void @llvm.lifetime.end.p0(ptr %slot)
  %second = load volatile i32, ptr %slot
  ret i32 %second
}

define i32 @private_heap(ptr %out) sanitize_address {
; CHECK-LABEL: define {{.*}} @private_heap(
; CHECK: call void @__asan_load4(
; CHECK: load i32
; CHECK: fence acquire
; CHECK: load i32
  %allocation = call ptr @malloc(i64 4)
  call void @fill(ptr %allocation)
  %first = load i32, ptr %allocation
  fence acquire
  store i32 %first, ptr %out
  %second = load i32, ptr %allocation
  ret i32 %second
}

define i32 @heap_free(ptr %p) sanitize_address {
; CHECK-LABEL: define {{.*}} @heap_free(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32
; CHECK: call void @free(
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32
  %first = load volatile i32, ptr %p
  call void @free(ptr %p)
  %second = load volatile i32, ptr %p
  ret i32 %second
}

; The object may be %two, whose end poisons it for the later read only.
define i32 @maybe_same_slot(i1 %condition) sanitize_address {
; CHECK-LABEL: define {{.*}} @maybe_same_slot(
; CHECK: load volatile i32
; CHECK: call void @__asan_load4(
; CHECK: load volatile i32
  %one = alloca i32
  %two = alloca i32
  call void @borrow(ptr %one)
  call void @borrow(ptr %two)
  %addr = select i1 %condition, ptr %one, ptr %two
  %first = load volatile i32, ptr %addr
  call void @llvm.lifetime.end.p0(ptr %two)
  %second = load volatile i32, ptr %addr
  ret i32 %second
}
