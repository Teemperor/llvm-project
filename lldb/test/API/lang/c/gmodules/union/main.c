#include "unions.h"

int main(void) {
  union Number number;
  number.i = 0x01020304;
  struct Tagged tagged = {1, {.f = 2.5f}};
  union Halves halves;
  halves.parts.lo = 1;
  halves.parts.hi = 2;
  return number.i + tagged.tag + halves.whole; // break here
}
