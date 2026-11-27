#include "records.h"

// Owned by this object file's type system. Its member points at the module's
// Outer, whose member in turn points at the module's Inner: that Inner is only
// ever reached through the module's own debug info, never looked up by name.
struct Local {
  Outer *po;
};

int main() {
  Inner inner = {42};
  Outer outer = {&inner, 7};
  Local l = {&outer};
  return l.po->pi->get(); // break here
}
