#ifndef TEMPLATES_H
#define TEMPLATES_H

template <typename T> struct Box {
  T value;
  T get() const { return value; }
};

template <> struct Box<bool> {
  int bits;
};

template <typename T, int N> struct Array {
  T elements[N];
};

struct UsesBox {
  Box<long> boxed_long;
  Array<short, 2> shorts;
};

#endif
