#ifndef NESTED_H
#define NESTED_H

struct Outer {
  struct Inner {
    int value;
  };
  enum Kind { KindA, KindB };
  typedef int Count;
  Inner inner;
  Kind kind;
  Count count;
};

#endif
