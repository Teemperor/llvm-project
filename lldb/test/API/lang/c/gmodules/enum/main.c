#include "enums.h"

int main(void) {
  enum Color color = Green;
  enum Signed sign = Negative;
  enum Flags flags = FlagA | FlagC;
  enum Small small = SmallB;
  struct HasEnums has_enums = {Blue, SmallA};
  return color + sign + flags + small + has_enums.color; // break here
}
