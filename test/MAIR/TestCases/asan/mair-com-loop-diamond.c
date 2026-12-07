// Intra-block CommonObservationMotionPass in standalone ASan:
// - `out_a[i] = ...` / `out_b[i] = ...` precede `buf[i]` without `restrict`,
//   so LLVM -O2 cannot hoist the `buf[i]` load across the aliasing stores;
// - MAIR optimizes memory-access observations rather than values: ordinary
//   stores are not sanitizer barriers, so COM hoists the branch-common
//   `buf[i]` observation out of the diamond and LPOC summarizes all N
//   iterations into a single `@__asan_loadN` range check outside the loop!
//
// RUN: env MAIR=1 %clang -asan -O2 -fno-vectorize -fno-unroll-loops -S -emit-llvm %s -o - | FileCheck %s --check-prefix=IR
// RUN: env MAIR=1 %clang -asan -O2 -fno-vectorize -fno-unroll-loops -g %s -o %t
// RUN: %t 16
// RUN: not %t 17 2>&1 | FileCheck %s --check-prefix=OOB

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

// IR-LABEL: define {{.*}} @diamond_accumulate(
// IR:           call void @__asan_loadN(
// IR:           call void @__asan_loadN(
// IR-NOT:       call void @__asan_report_load1(
// IR:           ret i32
__attribute__((noinline)) int32_t
diamond_accumulate(const uint8_t *buf,
                   const uint8_t *flags,
                   int32_t *out_a,
                   int32_t *out_b,
                   size_t n) {
  int32_t acc = 0;
  for (size_t i = 0; i < n; ++i) {
    if (flags[i] & 1) {
      out_a[i] = (int32_t)i;
      // OOB: ERROR: AddressSanitizer: heap-buffer-overflow
      acc += buf[i];
    } else {
      out_b[i] = (int32_t)(i + 3);
      acc -= buf[i];
    }
  }
  return acc;
}

int main(int argc, char **argv) {
  size_t n = (size_t)atoi(argv[1]);
  uint8_t *buf = (uint8_t *)calloc(16, sizeof(uint8_t));
  uint8_t *flags = (uint8_t *)calloc(32, sizeof(uint8_t));
  int32_t *out_a = (int32_t *)calloc(32, sizeof(int32_t));
  int32_t *out_b = (int32_t *)calloc(32, sizeof(int32_t));
  if (!buf || !flags || !out_a || !out_b)
    return 1;
  for (size_t i = 0; i < 32; ++i)
    flags[i] = (uint8_t)(i & 1);
  volatile int32_t sink = diamond_accumulate(buf, flags, out_a, out_b, n);
  (void)sink;
  free(out_b);
  free(out_a);
  free(flags);
  free(buf);
  return 0;
}
