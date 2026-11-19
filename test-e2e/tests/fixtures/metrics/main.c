#include <stdatomic.h>

int measured(_Atomic int *word);
void noise(void *address);
void __tsan_read1(void *address);

__attribute__((retain)) void (*callback_pointer)(void *) = __tsan_read1;

int main(void) {
  _Atomic int word = 0;
  noise(&word);
  return measured(&word);
}
