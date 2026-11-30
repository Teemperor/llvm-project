#include "functions.h"

int sum_pair(struct Pair pair) { return pair.x + pair.y; }
struct Pair make_pair(int x, int y) {
  struct Pair pair = {x, y};
  return pair;
}

int main(void) {
  struct Pair pair = make_pair(1, 2);
  struct Callbacks callbacks = {sum_pair, make_pair};
  return callbacks.sum(pair) + callbacks.make(3, 4).y; // break here
}
