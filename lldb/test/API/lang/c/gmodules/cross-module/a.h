#ifndef A_H
#define A_H

#include "b.h"

struct A {
  struct B b;
  struct B *pb;
  enum BEnum e;
  BAlias alias;
};

#endif
