#include "structs.h"

struct Local {
  struct Outer *outer;
};

struct Pair g_point = {1, 2};

int main(void) {
  struct Area rect = {{3, 4}, {5, 6}};
  struct Pair points[2] = {{7, 8}, {9, 10}};
  const struct Pair const_point = {11, 12};
  struct Node second = {2, 0};
  struct Node first = {1, &second};
  int storage = 42;
  struct Outer outer = {(struct Inner *)&storage, 7};
  struct Local local = {&outer};
  return rect.origin.x + points[1].y + const_point.x + first.next->value +
         local.outer->k; // break here
}
