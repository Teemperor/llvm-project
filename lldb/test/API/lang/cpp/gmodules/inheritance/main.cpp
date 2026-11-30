#include "inheritance.h"

struct Derived : Base {
  int derived_value;
};

int main() {
  Derived derived;
  derived.base_value = 1;
  derived.derived_value = 2;
  Square square;
  Shape *shape = &square;
  Diamond diamond;
  return derived.base_value + shape->area() + diamond.vbase_value; // break here
}
