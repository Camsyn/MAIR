// MAIRPostOptPass cleans up the functions MAIR lowered observations into
// (src/instrumentation/MAIR/MAIRPostOpt.h, docs/mair-post-opt.md), and leaves
// no mark in the output.
//
// RUN: env MAIR=1 %clang -asan -O1 -S -emit-llvm %s -o - | FileCheck %s
// RUN: env MAIR=1 %clang -asan -O2 -S -emit-llvm %s -o - | FileCheck %s
// RUN: env MAIR=1 %clang -asan -O3 -S -emit-llvm %s -o - | FileCheck %s
// Off, the pass leaves the lowering as it is, and still removes the mark.
// RUN: env MAIR=1 %clang -asan -O2 -mllvm -mair-post-opt=false -S -emit-llvm \
// RUN:   %s -o - | FileCheck %s --check-prefix=OFF
//
// A configuration file replaces the pipeline of the levels it lists: here O2
// also runs EarlyCSE, which merges the size's conversion of %n into the
// loop's; O1 keeps the default pipeline. The file can also be named by
// MAIR_POST_OPT_CONFIG, and the option wins over it.
// RUN: echo "O2 = early-cse, instcombine<no-verify-fixpoint>, simplifycfg" > %t.cfg
// RUN: env MAIR=1 %clang -asan -O2 -mllvm -mair-post-opt-config=%t.cfg -S \
// RUN:   -emit-llvm %s -o - | FileCheck %s --check-prefix=CSE
// RUN: env MAIR=1 MAIR_POST_OPT_CONFIG=%t.cfg %clang -asan -O2 -S -emit-llvm \
// RUN:   %s -o - | FileCheck %s --check-prefix=CSE
// RUN: env MAIR=1 MAIR_POST_OPT_CONFIG=%t.missing %clang -asan -O2 -mllvm \
// RUN:   -mair-post-opt-config=%t.cfg -S -emit-llvm %s -o - \
// RUN:   | FileCheck %s --check-prefix=CSE
// RUN: env MAIR=1 %clang -asan -O1 -mllvm -mair-post-opt-config=%t.cfg -S \
// RUN:   -emit-llvm %s -o - | FileCheck %s
//
// A file that cannot be used stops the compilation.
// RUN: echo "Os = instcombine" > %t.bad.cfg
// RUN: env MAIR=1 not %clang -asan -O2 -mllvm -mair-post-opt-config=%t.bad.cfg \
// RUN:   -S -emit-llvm %s -o /dev/null 2>&1 | FileCheck %s --check-prefix=BAD
// RUN: env MAIR=1 MAIR_POST_OPT_CONFIG=%t.missing not %clang -asan -O2 -S \
// RUN:   -emit-llvm %s -o /dev/null 2>&1 | FileCheck %s --check-prefix=MISSING
// BAD: mair-post-opt-config: {{.*}}.bad.cfg: line 1: unknown level 'Os'
// MISSING: mair-post-opt-config: cannot read {{.*}}.missing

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
// CHECK:       call void @__asan_loadN(
// CHECK-NOT:   udiv
// CHECK-NOT:   {{ i6[5-9]([^0-9]|$)}}
// CHECK:       {{^}$}}
// CSE-LABEL:   define {{.*}} @sum(
// CSE:         zext i32 %n to i64
// CSE-NOT:     zext i32 %n
// CSE:         call void @__asan_loadN(
// CSE:         {{^}$}}
// OFF-LABEL:   define {{.*}} @sum(
// OFF:         {{ i6[5-9]([^0-9]|$)}}
// OFF:         {{^}$}}

int plain_read(const int *p) { return *p; }
// CHECK-LABEL: define {{.*}} @plain_read(
// CHECK-NOT:   mair-post-opt
// OFF-LABEL:   define {{.*}} @plain_read(
// OFF-NOT:     mair-post-opt
// CSE-LABEL:   define {{.*}} @plain_read(
// CSE-NOT:     mair-post-opt

// CHECK-NOT: mair-post-opt
// OFF-NOT:   mair-post-opt
// CSE-NOT:   mair-post-opt
