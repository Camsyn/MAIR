; RUN: mair-opt %s | FileCheck %s --check-prefix=GRAPH
; RUN: mair-opt -passes=lpoc %s | FileCheck %s --check-prefix=LOOP
; RUN: env MAIR=1 %clang -tsan -O1 -S -emit-llvm %s -o %t.ll
; RUN: opt -passes=verify -disable-output %t.ll
; RUN: FileCheck %s --input-file=%t.ll --check-prefix=TSAN

target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

@object = external addrspace(1) global i32

define i32 @instruction(ptr addrspace(1) %src) sanitize_thread {
; GRAPH-LABEL: mair graph of fn @instruction {
; GRAPH: o: read ptr %dst, 4
; TSAN-LABEL: define {{.*}}@instruction(
; TSAN: %[[DST:[^ ]+]] = addrspacecast ptr addrspace(1) %src to ptr
; TSAN: call void @__tsan_read4(ptr %[[DST]])
  %dst = addrspacecast ptr addrspace(1) %src to ptr
  %v = load i32, ptr %dst, align 4
  ret i32 %v
}

define i32 @expression() sanitize_thread {
; GRAPH-LABEL: mair graph of fn @expression {
; GRAPH: o: read ptr addrspacecast (ptr addrspace(1) @object to ptr), 4
; TSAN-LABEL: define {{.*}}@expression(
; TSAN: call void @__tsan_read4(ptr addrspacecast (ptr addrspace(1) @object to ptr))
  %v = load i32, ptr addrspacecast (ptr addrspace(1) @object to ptr), align 4
  ret i32 %v
}

define i32 @constant_gep() sanitize_thread {
; GRAPH-LABEL: mair graph of fn @constant_gep {
; GRAPH: o: read ptr addrspacecast (ptr addrspace(1) @object to ptr) + 4, 4
; TSAN-LABEL: define {{.*}}@constant_gep(
; TSAN: call void @__tsan_read4(ptr getelementptr {{.*}}(i8, ptr addrspacecast (ptr addrspace(1) @object to ptr), i64 4))
  %v = load i32, ptr getelementptr (i8, ptr addrspacecast (ptr addrspace(1) @object to ptr), i64 4), align 4
  ret i32 %v
}

define i8 @dynamic_gep(ptr addrspace(1) %src, i64 %i) sanitize_thread {
; GRAPH-LABEL: mair graph of fn @dynamic_gep {
; GRAPH: o: read ptr %dst + %i, 1
; TSAN-LABEL: define {{.*}}@dynamic_gep(
; TSAN: %[[DST:[^ ]+]] = addrspacecast ptr addrspace(1) %src to ptr
; TSAN: %[[ADDR:mair\.[^ ]+]] = getelementptr {{.*}}i8, ptr %[[DST]], i64 %i
; TSAN: call void @__tsan_read1(ptr {{(nonnull )?}}%[[ADDR]])
  %dst = addrspacecast ptr addrspace(1) %src to ptr
  %addr = getelementptr i8, ptr %dst, i64 %i
  %v = load i8, ptr %addr, align 1
  ret i8 %v
}

define i8 @nondefault_destination(ptr %src) sanitize_thread {
; GRAPH-LABEL: mair graph of fn @nondefault_destination {
; GRAPH: o: read ptr %dst + 3, 1
; TSAN-LABEL: define {{.*}}@nondefault_destination(
; TSAN-NOT: call void @__tsan_read
; TSAN: ret i8
  %dst = addrspacecast ptr %src to ptr addrspace(270)
  %addr = getelementptr i8, ptr addrspace(270) %dst, i64 4294967299
  %v = load i8, ptr addrspace(270) %addr, align 1
  ret i8 %v
}

define i8 @round_trip(ptr %src) {
; GRAPH-LABEL: mair graph of fn @round_trip {
; GRAPH: o: read ptr %back + 5, 1
  %side = addrspacecast ptr %src to ptr addrspace(1)
  %adjusted = getelementptr i8, ptr addrspace(1) %side, i64 7
  %back = addrspacecast ptr addrspace(1) %adjusted to ptr
  %addr = getelementptr i8, ptr %back, i64 5
  %v = load i8, ptr %addr
  ret i8 %v
}

define i8 @negative_index(ptr %src) {
; GRAPH-LABEL: mair graph of fn @negative_index {
; GRAPH: o: read ptr %dst + %addr, 1
  %dst = addrspacecast ptr %src to ptr addrspace(270)
  %addr = getelementptr i8, ptr addrspace(270) %dst, i64 4294967295
  %v = load i8, ptr addrspace(270) %addr
  ret i8 %v
}

define void @loop_start(ptr addrspace(1) %src, i64 %offset) {
; LOOP-LABEL: mair graph of fn @loop_start {
; LOOP: o: read ptr %dst + %start, 8
; LOOP-LABEL: mair graph of fn @loop_start of loop %loop {
; LOOP-NOT: o:
; LOOP: }
entry:
  %dst = addrspacecast ptr addrspace(1) %src to ptr
  %start = getelementptr i16, ptr %dst, i64 %offset
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %index = add i64 %offset, %i
  %addr = getelementptr i16, ptr %dst, i64 %index
  %v = load i16, ptr %addr, align 1
  %next = add nuw i64 %i, 1
  %done = icmp eq i64 %next, 4
  br i1 %done, label %exit, label %loop

exit:
  ret void
}
