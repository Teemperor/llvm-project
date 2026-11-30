#ifndef CLASSES_H
#define CLASSES_H

class Counter {
public:
  Counter(int start) : m_count(start) {}
  int get() const { return m_count; }
  int add(int amount);
  static int s_instances;

private:
  int m_count;
};

struct Inner {
  int q;
  int twice() const { return q * 2; }
};

struct Outer {
  Inner *inner;
};

#endif
