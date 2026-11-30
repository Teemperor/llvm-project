#ifndef INHERITANCE_H
#define INHERITANCE_H

struct Base {
  int base_value;
};

struct Shape {
  virtual ~Shape() = default;
  virtual int area() const { return 0; }
  int id = 1;
};

struct Square : Shape {
  int side = 3;
  int area() const override { return side * side; }
};

struct VirtualBase {
  int vbase_value = 7;
};

struct Left : virtual VirtualBase {
  int left = 8;
};

struct Right : virtual VirtualBase {
  int right = 9;
};

struct Diamond : Left, Right {
  int diamond = 10;
};

#endif
