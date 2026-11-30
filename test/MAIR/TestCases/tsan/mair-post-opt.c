// MAIRPostOptPass cleans up the functions MAIR lowered observations into
// (src/instrumentation/MAIR/MAIRPostOpt.h, docs/mair-post-opt.md), and leaves
// no mark in the output.
//
// RUN: env MAIR=1 %clang -tsan -O1 -S -emit-llvm %s -o - | FileCheck %s
// RUN: env MAIR=1 %clang -tsan -O2 -S -emit-llvm %s -o - | FileCheck %s
// RUN: env MAIR=1 %clang -tsan -O3 -S -emit-llvm %s -o - | FileCheck %s

// The range MAIR checks after the loop is n * 4 bytes. Lowered as is, the
// size takes a detour through i65/i67 and udiv; InstCombine folds it to a
// shift of %n. Nothing merges it with the loop's own conversion of %n: that
// would only lengthen a live range for code generation (docs/mair-post-opt.md).
int sum(const int *p, unsigned n) {
  int s = 0;
  for (unsigned i = 0; i < n; i++)
    s += p[i];
  return s;
}
// CHECK-LABEL: define {{.*}} @sum(
// CHECK-NOT:   udiv
// CHECK-NOT:   {{ i6[5-9]([^0-9]|$)}}
// CHECK:       [[N:%mair\.expr\.[^ ]+]] = zext i32 %n to i64
// CHECK-NEXT:  shl nuw nsw i64 [[N]], 2
// CHECK:       call void @__tsan_read_range(ptr %p,
// CHECK-NOT:   udiv
// CHECK-NOT:   {{ i6[5-9]([^0-9]|$)}}
// CHECK:       {{^}$}}

// CHECK-NOT: mair-post-opt
