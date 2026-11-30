#include "aliases.h"

int main() {
  ThingAlias thing = {1};
  IntWrapper int_wrapper = {2};
  WrapperAlias<char> char_wrapper = {'c'};
  ns::Unnamed unnamed = {3};
  return thing.value + int_wrapper.value + char_wrapper.value +
         unnamed.a; // break here
}
