; RUN: env MAIR=1 %clang -asan -O1 -mllvm -asan-opt=false -mllvm -asan-use-stack-safety=false -mllvm -asan-instrumentation-with-call-threshold=0 -S -emit-llvm %s -o - | FileCheck %s

; A lifetime marker of %tmp, outside the loop, restricts no observation of
; %buf. The covering read of %buf in the loop is merged with the straddling
; one and the result is hoisted, as without the marker.

target triple = "x86_64-unknown-linux-gnu"

define void @unrelated_lifetime(i64 %n) sanitize_address {
; CHECK-LABEL: define {{.*}} @unrelated_lifetime(
; CHECK: call void @__asan_loadN({{.*}}, i64 10)
; CHECK: loop:
; CHECK-NOT: call void @__asan_load
; CHECK: exit:
entry:
  %buf = alloca [8 x i8], align 8
  %tmp = alloca i32
  call void @llvm.lifetime.start.p0(ptr %tmp)
  store volatile i32 0, ptr %tmp
  call void @llvm.lifetime.end.p0(ptr %tmp)
  %hi = getelementptr i8, ptr %buf, i64 6
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %a = load volatile i64, ptr %buf, align 8
  %b = load volatile i32, ptr %buf, align 8
  %c = load volatile i32, ptr %hi, align 2
  %i.next = add i64 %i, 1
  %cmp = icmp ult i64 %i.next, %n
  br i1 %cmp, label %loop, label %exit
exit:
  ret void
}
