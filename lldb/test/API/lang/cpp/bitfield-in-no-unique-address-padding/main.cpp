// A bitfield in the tail padding of a preceding [[no_unique_address]] member,
// as in libc++'s `__compressed_pair`. DWARF can't express the attribute, so
// LLDB must infer it from the offsets for bitfields too, or Clang's record
// lowering asserts in checkBitfieldClipping.
struct Inner {
  int i;
  char c;
  // A user-declared destructor makes `Inner` non-POD, which is what allows its
  // tail padding to be reused at all.
  ~Inner() {}
};

struct Outer {
  [[no_unique_address]] Inner in; // at 0: sizeof 8, dsize 5
  unsigned b : 3;                 // at bit 40 (byte 5), inside `in`'s sizeof
  unsigned c : 5;                 // at bit 43, sharing b's access unit
  int t;
};

Outer g_outer{{1, 'x'}, 3, 7, 42};

int main() {
  return g_outer.b + g_outer.c + g_outer.t; // break here
}
