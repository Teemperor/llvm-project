#ifndef ALIASES_H
#define ALIASES_H

template <typename T> struct Wrapper {
  T value;
};

struct Thing {
  int value;
};

using ThingAlias = Thing;
using IntWrapper = Wrapper<int>;
template <typename T> using WrapperAlias = Wrapper<T>;

namespace ns {
using Unnamed = struct {
  int a;
};
} // namespace ns

#endif
