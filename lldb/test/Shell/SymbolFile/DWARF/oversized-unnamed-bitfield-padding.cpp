// Unnamed bitfields aren't in DWARF, so LLDB reconstructs them from gaps. A
// run of them can leave a gap wider than any integer type, which must be split
// into word-sized pieces so clang can lay it out and its value is readable.
//
// XFAIL: target-windows
// RUN: %clangxx_host -gdwarf -o %t %s
// RUN: %lldb %t \
// RUN:   -o "image lookup -t Many" \
// RUN:   -o "b stop" -o run \
// RUN:   -o "frame variable g_many" \
// RUN:   -o "expr g_many" \
// RUN:   -o "expr g_many.x" \
// RUN:   -o exit | FileCheck %s

struct Many {
  unsigned : 30;
  unsigned : 30;
  unsigned : 30;
  unsigned x : 2;
  unsigned y : 3;
} g_many;

// CHECK:      (lldb) image lookup -t Many
// CHECK:      struct Many {
// CHECK-NEXT:     int : 32;
// CHECK-NEXT:     int : 32;
// CHECK-NEXT:     int : 30;
// CHECK-NEXT:     unsigned int x : 2;
// CHECK-NEXT:     unsigned int y : 3;
// CHECK-NEXT: }

// CHECK:      (lldb) frame variable g_many
// CHECK-NEXT: (Many) {{.*}}g_many = (0, 0, 0, x = 3, y = 5)
// CHECK:      (lldb) expr g_many
// CHECK-NEXT: (Many) ${{[0-9]+}} = (0, 0, 0, x = 3, y = 5)
// CHECK:      (lldb) expr g_many.x
// CHECK-NEXT: (unsigned int) ${{[0-9]+}} = 3

void stop() {}

int main() {
  g_many.x = 3;
  g_many.y = 5;
  stop();
  return 0;
}
