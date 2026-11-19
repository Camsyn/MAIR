// RUN: env MAIR=1 %clang -asan -O1 -S -emit-llvm %s -o - | FileCheck %s

#include <sanitizer/asan_interface.h>
#include <stdatomic.h>

void publish(char *buf, size_t n, atomic_int *ready) {
  __asan_unpoison_memory_region(buf, n);
  atomic_store_explicit(ready, 1, memory_order_release);
}
// CHECK-LABEL: define {{.*}} @publish(
// CHECK: call void @__asan_unpoison_memory_region(ptr {{.*}}%buf, i64 {{.*}}%n)
// CHECK: store atomic i32 1, ptr %ready release

int consume(int *p, atomic_int *ready, int n) {
  int sum = 0;
  for (int i = 0; i < n; ++i) {
    while (atomic_load_explicit(ready, memory_order_acquire) == 0) {
    }
    sum += *p;
  }
  return sum;
}
// CHECK-LABEL: define {{.*}} @consume(
// CHECK-NOT: ptrtoint ptr %p to i64
// CHECK: [[READY:%.*]] = load atomic i32, ptr %ready acquire
// CHECK-NEXT: [[WAIT:%.*]] = icmp eq i32 [[READY]], 0
// CHECK-NEXT: br i1 [[WAIT]], label %{{[^,]+}}, label %[[ACQUIRED:[-a-zA-Z$._0-9]+]]
// CHECK: [[ACQUIRED]]:
// CHECK: [[ADDR:%.*]] = ptrtoint ptr %p to i64
// CHECK: call void @__asan_report_load4(i64 [[ADDR]])
// CHECK: load i32, ptr %p,
