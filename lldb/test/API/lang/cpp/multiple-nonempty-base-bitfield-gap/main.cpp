// Two non-virtual polymorphic bases that are not nearly-empty, followed by
// unnamed bitfields (absent from DWARF) and the named bitfield `ring_` at the
// non-byte-aligned bit 318. LLDB must synthesize padding for the gap after the
// bases, or Clang codegen asserts ("Not at start of char").
struct Base1 {
  virtual ~Base1() {}
  virtual int id() const { return 1; }
  unsigned serial_ = 10;
};

struct Base2 {
  virtual ~Base2() {}
  virtual int prio() const { return 2; }
  short cls_ = 20;
  int nice_ = 30;
};

struct Derived : public Base1, public Base2 {
  int : 30;      // anonymous bitfield -- DWARF never records this
  unsigned : 30; // anonymous bitfield -- DWARF never records this
  unsigned ring_ : 2;
  unsigned kernel_ : 1;
  unsigned flags_ : 5;
  int tail = 99;
  Derived() {
    ring_ = 3;
    kernel_ = 0;
    flags_ = 5;
  }
};

Derived g_derived;

int main() {
  return g_derived.id() + g_derived.prio(); // break here
}
