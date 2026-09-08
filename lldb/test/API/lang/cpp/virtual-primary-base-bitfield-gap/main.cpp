// A class whose primary base is nearly-empty shares its vtable pointer, so
// DWARF has no `_vptr$Derived` member. The following unnamed bitfield is absent
// from DWARF too, so LLDB must account for the implicit vtable pointer when
// reconstructing the gap. Covers both virtual and non-virtual bases.
struct Interface {
  virtual ~Interface() {}
  virtual int foo() const { return 1; }
};

struct VirtualBase : public virtual Interface {
  short : 7;
  short x : 3;
  char y;
  VirtualBase() : x(3), y(2) {}
};

struct NonVirtualBase : public Interface {
  short : 7;
  short x : 3;
  char y;
  int z;
  NonVirtualBase() : x(3), y(3), z(4) {}
};

VirtualBase g_virtual;
NonVirtualBase g_nonvirtual;

void stop() {}

int main() {
  stop();
  return g_virtual.foo() + g_nonvirtual.foo(); // break here
}
