#ifndef ENUMS_H
#define ENUMS_H

enum Color { Red, Green, Blue };

enum Signed { Negative = -5, Positive = 5 };

enum Flags { FlagA = 1, FlagB = 2, FlagC = 4 };

enum __attribute__((packed)) Small { SmallA, SmallB };

struct HasEnums {
  enum Color color;
  enum Small small;
};

#endif
