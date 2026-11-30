#include "templates.h"

int main() {
  Box<int> boxed_int = {1};
  Box<bool> boxed_bool = {2};
  UsesBox uses_box = {{3}, {{4, 5}}};
  Array<char, 3> chars = {{'a', 'b', 'c'}};
  return boxed_int.get() + boxed_bool.bits + uses_box.boxed_long.value +
         chars.elements[0]; // break here
}
