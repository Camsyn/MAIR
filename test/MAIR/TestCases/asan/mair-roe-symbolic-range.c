// Symbolic range coverage in standalone ASan:
// - an unconditional 16-byte aligned write covers a conditional `p[i & 15]`
//   1-byte write;
// - a 2-byte write at `(i & 15)` or `p[(i & 15) + 1]` is NOT covered and still
//   reports heap-buffer-overflow at runtime.
//
// RUN: env MAIR=1 %clang -asan -O2 -S -emit-llvm %s -o - | FileCheck %s --check-prefix=IR
// RUN: env MAIR=1 %clang -asan -O2 -g %s -o %t
// RUN: %t 0
// RUN: not %t 15 trigger 2>&1 | FileCheck %s --check-prefix=OOB

#include <stdint.h>
#include <stdlib.h>

// IR-LABEL: define {{.*}} @covered_masked_store(
// IR:           call void @__asan_report_store16(
// IR-NOT:       call void @__asan_report_store1(
// IR:           ret void
__attribute__((noinline)) void covered_masked_store(uint8_t *__restrict p,
                                                    size_t idx, int cond,
                                                    uint8_t v) {
  __builtin_memset(p, 0, 16);
  // Force a real 16-byte aligned store witness rather than relying only on
  // memset.
  *(uint64_t *)p = 1;
  *(uint64_t *)(p + 8) = 2;
  if (cond)
    p[idx & 15] = v;
}

// IR-LABEL: define {{.*}} @covered_branch_guarded_store(
// IR:           call void @__asan_report_store16(
// IR-NOT:       call void @__asan_report_store1(
// IR:           ret void
__attribute__((noinline)) void
covered_branch_guarded_store(uint8_t *__restrict p, size_t idx, uint8_t v) {
  *(uint64_t *)p = 1;
  *(uint64_t *)(p + 8) = 2;
  if (idx < 16)
    p[idx] = v;
}

// IR-LABEL: define {{.*}} @uncovered_plus_one(
// IR:           call void @__asan_report_store1(
// IR:           ret void
__attribute__((noinline)) void uncovered_plus_one(uint8_t *__restrict p,
                                                  size_t idx, int cond,
                                                  uint8_t v) {
  *(uint64_t *)p = 1;
  *(uint64_t *)(p + 8) = 2;
  if (cond) {
    // OOB: ERROR: AddressSanitizer: heap-buffer-overflow
    // OOB: WRITE of size 1
    p[(idx & 15) + 1] = v;
  }
}

volatile void *SinkPtr;

int main(int argc, char **argv) {
  size_t idx = (size_t)atoi(argv[1]);
  uint8_t *buf = (uint8_t *)malloc(16);
  if (!buf)
    return 1;
  SinkPtr = buf;
  covered_masked_store(buf, idx, 1, 42);
  covered_branch_guarded_store(buf, idx, 7);
  if (argc > 2)
    uncovered_plus_one(buf, idx, 1, 99);
  __asm__ volatile("" : : "r"(buf) : "memory");
  free(buf);
  return 0;
}
