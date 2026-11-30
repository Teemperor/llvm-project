#include "typedefs.h"

typedef PairT LocalPair;

static int add(int a, int b) { return a + b; }

int main(void) {
  PairT point = {1, 2};
  PairChain chain = {3, 4};
  PairPtr ptr = &point;
  IntAlias integer = 5;
  UnnamedStruct unnamed_struct = {6, 1.5f};
  UnnamedUnion unnamed_union;
  unnamed_union.i = 7;
  UnnamedEnum unnamed_enum = Second;
  BinaryOp op = add;
  LocalPair local = {8, 9};
  return point.x + chain.y + ptr->x + integer + unnamed_struct.a +
         unnamed_union.i + unnamed_enum + op(1, 2) + local.x; // break here
}
