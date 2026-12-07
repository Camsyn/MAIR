// Multi-exit early-break loop prefix summarization in standalone ASan:
// - `find_index` has two exit paths (`return (ssize_t)i` on early hit and
//   `return -1` on full-scan miss), plus a conditional invariant write `*found`
//   and post-test write `visited[i] = 1` (BTC elements on early hit, n elements
//   on miss);
// - verifies n == 0, hit at i == 0 (visited[0] untouched!), early hit at
//   i == 5 when n == 32 exceeds the 8-element allocation (no false positive on
//   either `a` or `visited`!), full-scan miss at n == 8, and OOB detection when
//   scanning past the 8-element buffer before finding `target`.
//
// RUN: env MAIR=1 %clang -asan -O2 -fno-vectorize -fno-unroll-loops -S -emit-llvm %s -o - | FileCheck %s --check-prefixes=IR,DEFAULT
// RUN: env MAIR=1 %clang -asan -O2 -mllvm -mair-multi-exit-periodic -fno-vectorize -fno-unroll-loops -S -emit-llvm %s -o - | FileCheck %s --check-prefixes=IR,PERIODIC
// RUN: env MAIR=1 %clang -asan -O2 -fno-vectorize -fno-unroll-loops -g %s -o %t
// RUN: %t ok
// RUN: not %t oob 2>&1 | FileCheck %s --check-prefix=OOB

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// IR-LABEL: define {{.*}} @find_index(
// IR:           call void @__asan_loadN(
// IR-NOT:       call void @__asan_report_load4(
// IR-NOT:       call void @__asan_report_store1(
// IR:           ret i64
__attribute__((noinline)) int64_t find_index(const int32_t *__restrict a,
                                             uint8_t *__restrict visited,
                                             int32_t *__restrict last_odd,
                                             size_t n, int32_t target) {
  for (size_t i = 0; i < n; ++i) {
    // OOB: ERROR: AddressSanitizer: heap-buffer-overflow
    int32_t v = a[i];
    if (v == target)
      return (int64_t)i;
    if (v & 1)
      *last_odd = v;
    visited[i] = 1;
  }
  return -1;
}

struct StridedEntry {
  int64_t key;
  int64_t payload;
};

// IR-LABEL: define {{.*}} @find_strided_key(
// DEFAULT-NOT:  call void @__asan_load_periodic(
// DEFAULT:      call void @__asan_report_load8(
// PERIODIC:     call void @__asan_load_periodic(
// IR:           ret i64
__attribute__((noinline)) int64_t
find_strided_key(const struct StridedEntry *__restrict entries, size_t n,
                 int64_t key, int64_t *__restrict out_payload) {
  for (size_t i = 0; i < n; ++i) {
    if (entries[i].key == key) {
      *out_payload = entries[i].payload;
      return (int64_t)i;
    }
  }
  return -1;
}

int main(int argc, char **argv) {
  int32_t *a = (int32_t *)calloc(8, sizeof(int32_t));
  // `visited` only holds 5 bytes! When `a[5] == 777` hits at i == 5 (BTC == 5),
  // `visited[0..4]` (5 bytes) were written and `visited[5]` was NOT written.
  // If LPOC wrongly used BTC + 1 (6 bytes) for `visited`, ASan would crash!
  uint8_t *visited5 = (uint8_t *)calloc(5, sizeof(uint8_t));
  uint8_t *visited8 = (uint8_t *)calloc(8, sizeof(uint8_t));
  int32_t odd_slot = 0;
  if (!a || !visited5 || !visited8)
    return 1;
  for (int i = 0; i < 8; ++i)
    a[i] = i * 2;
  a[3] = 31;
  a[5] = 777;

  // 1. n == 0: 0 accesses.
  if (find_index(a, visited5, &odd_slot, 0, 777) != -1)
    return 2;
  // 2. Hit at i == 0 (BTC == 0): 0 writes to visited (even 1-byte visited5 is fine).
  if (find_index(a, visited5, &odd_slot, 32, 0) != 0)
    return 3;
  // 3. Early hit at i == 5 with n == 32 > 8 and 5-byte `visited5`:
  //    a[0..5] = 24B <= 32B, visited5[0..4] = 5B <= 5B!
  if (find_index(a, visited5, &odd_slot, 32, 777) != 5 || odd_slot != 31)
    return 4;
  // 4. Full-scan miss with n == 8 on 8-element `a` and `visited8`.
  if (find_index(a, visited8, &odd_slot, 8, 999) != -1)
    return 5;

  if (argc > 1 && strcmp(argv[1], "oob") == 0) {
    volatile int64_t r = find_index(a, visited8, &odd_slot, 9, 999);
    (void)r;
  }

  free(visited8);
  free(visited5);
  free(a);
  return 0;
}
