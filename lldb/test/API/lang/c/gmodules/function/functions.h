#ifndef FUNCTIONS_H
#define FUNCTIONS_H

struct Pair {
  int x;
  int y;
};

typedef int (*PairFn)(struct Pair);

struct Callbacks {
  PairFn sum;
  struct Pair (*make)(int, int);
};

int sum_pair(struct Pair pair);
struct Pair make_pair(int x, int y);

#endif
