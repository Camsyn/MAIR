; RUN: mair-opt -passes=lpoc,liom %s | FileCheck %s --check-prefix=GRAPH
; RUN: mair-opt -O1 %s | FileCheck %s --check-prefix=GRAPH
; RUN: env MAIR=1 %clang -asan -O1 -S -emit-llvm %s -o - | FileCheck %s --check-prefix=ASAN

target triple = "x86_64-unknown-linux-gnu"

; Each scan counts its own backedges. Its range belongs at the inner exit,
; even though the outer loop visits that exit on every iteration.
define i32 @repeat_scan(ptr %table, i32 %repetitions) sanitize_address {
; GRAPH-LABEL: mair graph of fn @repeat_scan {
; GRAPH-NOT:   o:
; GRAPH-LABEL: mair graph of fn @repeat_scan of loop %outer {
; GRAPH:       loop-exit=%inner,
; GRAPH-NEXT:    o: read ptr %table, (256 umin (1 + zext(backedges(%inner) to i65)))
; ASAN-LABEL:  define {{.*}}@repeat_scan(
; ASAN:        inner:
; ASAN:        %mair.count = phi i64
; ASAN:        scanned:
; ASAN:        call void @__asan_loadN(
; ASAN:        ret i32
entry:
  br label %outer

outer:
  %iteration = phi i32 [ 0, %entry ], [ %next, %scanned ]
  br label %inner

inner:
  %index = phi i8 [ 0, %outer ], [ %following, %inner ]
  %offset = zext i8 %index to i64
  %address = getelementptr inbounds i8, ptr %table, i64 %offset
  %value = load i8, ptr %address, align 1
  %following = add i8 %index, 1
  %continue = icmp ne i8 %value, 0
  br i1 %continue, label %inner, label %scanned

scanned:
  %next = add i32 %iteration, 1
  %repeat = icmp ult i32 %next, %repetitions
  br i1 %repeat, label %outer, label %exit

exit:
  %result = zext i8 %index to i32
  ret i32 %result
}
