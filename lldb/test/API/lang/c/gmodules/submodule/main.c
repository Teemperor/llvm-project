#include "right.h"

int main(void) {
  struct RightThing right = {{1}, 2};
  struct LeftThing left = {3};
  return right.left.l + right.r + left.l; // break here
}
