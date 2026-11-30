#include "nested.h"

int main() {
  Outer outer = {{1}, Outer::KindB, 3};
  Outer::Inner inner = {4};
  Outer::Kind kind = Outer::KindA;
  Outer::Count count = 5;
  return outer.inner.value + inner.value + kind + count; // break here
}
