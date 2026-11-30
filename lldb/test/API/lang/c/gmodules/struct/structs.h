#ifndef STRUCTS_H
#define STRUCTS_H

struct Pair {
  int x;
  int y;
};

struct Area {
  struct Pair origin;
  struct Pair size;
};

struct Node {
  int value;
  struct Node *next;
};

struct Inner {
  int q;
};

struct Outer {
  struct Inner *inner;
  int k;
};

#endif
