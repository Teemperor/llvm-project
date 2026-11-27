#include "typedefs.h"

int main() {
  // With -gmodules this object file's debug info only has the typedefs and a
  // nameless declaration of each record; the definitions are in the module's.
  UnnamedStruct s = {5, 1.5f};
  UnnamedUnion u;
  u.i = 3;
  return s.a + u.i; // break here
}
