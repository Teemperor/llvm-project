#ifndef UNIONS_H
#define UNIONS_H

union Number {
  int i;
  float f;
  unsigned char bytes[4];
};

struct Tagged {
  int tag;
  union Number value;
};

union Halves {
  struct {
    short lo;
    short hi;
  } parts;
  int whole;
};

#endif
