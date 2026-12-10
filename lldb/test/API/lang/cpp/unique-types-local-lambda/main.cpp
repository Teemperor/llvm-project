#include "common.h"

int C::f() {
  int r = 0;
  m.each([&](int v) { r += v; });
  return r;
}

void touch_m(M *) {}

int main() {
  C c;
  return c.f() + use_other();
}
