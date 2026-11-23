// RUN: env MAIR=1 %clang -asan -O1 -mllvm -asan-opt=false -S -emit-llvm %s -o - | FileCheck %s

// spin() only reads memory, so it cannot change what a check of *p reports.
// It may never return, though, and a check placed after the call would then
// never run. Today the later check covers the earlier access anyway: a call
// that may not return is no backward barrier. See the TODO in
// mair::classifyBarrier.

__attribute__((noinline)) int spin(int *p) {
  while (*p) {
  }
  return 0;
}

int f(int *p) {
  int a = *p;
  int r = spin(p);
  *p = r;
  return a;
}

// CHECK-LABEL: define {{.*}} @f(
// CHECK: call {{.*}} @spin(
// CHECK: call void @__asan_report_load4
// CHECK: ret i32
