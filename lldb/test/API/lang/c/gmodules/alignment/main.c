#include "alignment.h"

int main(void) {
  struct Container container = {'a', {'b'}};
  struct Packed packed = {'c', 5};
  return container.c + packed.i; // break here
}
