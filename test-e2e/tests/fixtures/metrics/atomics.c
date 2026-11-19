#include <stdatomic.h>

int measured(_Atomic int *word) {
  int expected = atomic_load(word);
  atomic_store(word, 1);
  atomic_fetch_add(word, 2);
  atomic_fetch_sub(word, 1);
  atomic_exchange(word, 3);
  atomic_compare_exchange_strong(word, &expected, 4);
  atomic_thread_fence(memory_order_seq_cst);
  return expected;
}

int discarded(int *word) { return *word; }
