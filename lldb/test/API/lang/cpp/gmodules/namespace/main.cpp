#include "namespaces.h"

int main() {
  Thing global_thing = {'g'};
  outer::Thing outer_thing = {1};
  outer::inner::Thing inner_thing = {2};
  outer::Versioned versioned = {3};
  Internal internal = {4};
  return global_thing.value + outer_thing.value + inner_thing.value +
         versioned.version + internal.hidden; // break here
}
