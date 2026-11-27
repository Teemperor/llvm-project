#ifndef RECORDS_H
#define RECORDS_H

struct Inner {
  int q;
  int get() const { return q; }
};

struct Outer {
  Inner *pi;
  int k;
};

#endif
