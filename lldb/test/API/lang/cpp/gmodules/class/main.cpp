#include "classes.h"

int Counter::s_instances = 1;

int Counter::add(int amount) {
  m_count += amount;
  return m_count; // break in method
}

struct Local {
  Outer *outer;
};

int main() {
  Counter counter(5);
  Counter &ref = counter;
  int storage = 21;
  Outer outer = {reinterpret_cast<Inner *>(&storage)};
  Local local = {&outer};
  counter.add(1);
  return ref.get() + local.outer->inner->q; // break here
}
