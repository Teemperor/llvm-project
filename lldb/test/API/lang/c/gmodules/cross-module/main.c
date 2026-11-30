#include "a.h"

int main(void) {
  struct B other = {9};
  struct A a = {{1}, &other, BTwo, {2}};
  return a.b.x + a.pb->x + a.e + a.alias.x; // break here
}
