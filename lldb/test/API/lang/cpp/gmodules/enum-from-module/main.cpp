#include "enums.h"

int main() {
  // With -gmodules the enums are only declared in this object file's debug
  // info; their enumerators are in the module's.
  Color color = Green;
  Scoped scoped = Scoped::Positive;
  return color + static_cast<int>(scoped); // break here
}
