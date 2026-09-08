// Unnamed bitfields have no DWARF DIEs, so LLDB reconstructs them from the gap
// before the next named bitfield. `a` ends at bit 8 but `b` is at bit 14, so a
// non-bitfield's end must not be rounded up to a word boundary, or the gap is
// missed and Clang codegen asserts ("Not at start of char").
struct NarrowGap {
  char a;
  unsigned : 6; // anonymous bitfield -- DWARF never records this
  unsigned b : 3;
  int trigger; // forces the record to actually be laid out on completion
  NarrowGap() : a(1), b(2), trigger(3) {}
};

// Here the gap before `y` is detected with or without word rounding; check that
// the full-word case still works.
struct FullWordGap {
  char x;
  unsigned y : 32;
  int trigger;
  FullWordGap() : x(4), y(5), trigger(6) {}
};

NarrowGap g_narrow;
FullWordGap g_fullword;

void stop() {}

int main() {
  stop();
  return g_narrow.a + g_narrow.b + g_narrow.trigger + g_fullword.x +
         g_fullword.y + g_fullword.trigger; // break here
}
