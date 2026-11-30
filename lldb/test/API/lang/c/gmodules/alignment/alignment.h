#ifndef ALIGNMENT_H
#define ALIGNMENT_H

struct __attribute__((aligned(16))) Aligned {
  char c;
};

struct Container {
  char c;
  struct Aligned aligned;
};

struct __attribute__((packed)) Packed {
  char c;
  int i;
};

#endif
