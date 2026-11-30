#ifndef TYPEDEFS_H
#define TYPEDEFS_H

struct Pair {
  int x;
  int y;
};

typedef struct Pair PairT;
typedef PairT PairChain;
typedef struct Pair *PairPtr;
typedef int IntAlias;

typedef struct {
  int a;
  float b;
} UnnamedStruct;

typedef union {
  int i;
  char c;
} UnnamedUnion;

typedef enum { First, Second } UnnamedEnum;

typedef int (*BinaryOp)(int, int);

#endif
