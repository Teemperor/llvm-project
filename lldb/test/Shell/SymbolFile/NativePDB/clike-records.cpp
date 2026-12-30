// clang-format off
// REQUIRES: lld, x86

// Test structs, classes and unions from PDB with TypeSystemClike: fields,
// bitfields, anonymous members, nested types, static members, scopes and
// forward declarations.

// RUN: %clang_cl --target=x86_64-windows-msvc -Od -Z7 -GS- -c /Fo%t.obj -- %s
// RUN: lld-link -debug:full -nodefaultlib -entry:main %t.obj -out:%t.exe -pdb:%t.pdb
// RUN: %lldb -O "settings set symbols.experimental.enable-typesystem-clike true" -f %t.exe \
// RUN:   -o "target variable S C U BF WA O WS T NSI NSA IncompletePtr F" \
// RUN:   -o "target variable WithStatics::Storage" \
// RUN:   -o "type lookup SomeClass" \
// RUN:   -o "type lookup Union" \
// RUN:   -o "type lookup Bitfields" \
// RUN:   -o "type lookup Outer" \
// RUN:   -o "type lookup Outer::Nested" \
// RUN:   -o "type lookup Template<short,3>" \
// RUN:   -o "type lookup NS::InNamespace" \
// RUN:   -o "type lookup Local" \
// RUN:   -o "image lookup -t InAnonymous" \
// RUN:   -o "expr WithStatics::Int" \
// RUN:   -o "expr WithStatics::UChar" \
// RUN:   -o "expr WithStatics::Enum" \
// RUN:   -o "expr Outer::NE2" \
// RUN:   -o "expr sizeof(Bitfields)" \
// RUN:   -o "expr sizeof(WithAnonymous)" \
// RUN:   -o "expr sizeof(Outer::NestedTypedef)" \
// RUN:   -o "expr BF.e" \
// RUN:   -o "expr WA.i" \
// RUN:   -o "expr WA.point.y" \
// RUN:   -o "expr C.sp->b" \
// RUN:   -o exit | FileCheck %s

struct Struct {
  int a;
  char b;
  double c;
};

class SomeClass {
public:
  Struct s;
  Struct *sp;
  int arr[2];
};

union Union {
  int i;
  float f;
  char c[4];
};

struct Bitfields {
  unsigned a : 3;
  unsigned b : 5;
  int c : 7;
  char d : 2;
  long long e : 40;
};

struct WithAnonymous {
  char tag;
  union {
    int i;
    float f;
  };
  struct {
    short x;
    short y;
  } point;
};

struct Outer {
  struct Nested {
    int n;
  };
  enum NestedEnum { NE1, NE2 };
  typedef int NestedTypedef;
  Nested nested;
  NestedEnum e;
  NestedTypedef t;
};

struct WithStatics {
  static constexpr int Int = 42;
  static constexpr unsigned char UChar = 255;
  static constexpr Outer::NestedEnum Enum = Outer::NE2;
  static int Storage;
  int member;
};
int WithStatics::Storage = 7;

template <typename T, int N> struct Template {
  T values[N];
};

namespace NS {
struct InNamespace {
  int x;
};
namespace {
struct InAnonymous {
  int y;
};
} // namespace
} // namespace NS

struct Incomplete;
struct Flexible {
  int size;
  int data[];
};

Struct S = {1, 'b', 3.5};
SomeClass C = {{1, 'x', 2.0}, &S, {4, 5}};
Union U = {0x41424344};
Bitfields BF = {5, 17, -12, 1, 1234567890123};
WithAnonymous WA = {'t', {9}, {1, 2}};
Outer O = {{3}, Outer::NE2, 4};
WithStatics WS = {5};
Template<short, 3> T = {{1, 2, 3}};
NS::InNamespace NSI = {6};
NS::InAnonymous NSA = {7};
Incomplete *IncompletePtr = nullptr;
Flexible F = {0};

int main() {
  struct Local {
    int l;
  } local = {8};
  return local.l + NSA.y + WithStatics::Storage;
}

// CHECK:      (Struct) S = (a = 1, b = 'b', c = 3.5)
// CHECK-NEXT: (SomeClass) C = {
// CHECK-NEXT:   s = (a = 1, b = 'x', c = 2)
// CHECK-NEXT:   sp = 0x{{.*}}
// CHECK-NEXT:   arr = ([0] = 4, [1] = 5)
// CHECK-NEXT: }
// CHECK-NEXT: (Union) U = (i = 1094861636, f = 12.1414223, c = "DCBA")
// CHECK-NEXT: (Bitfields) BF = (a = 5, b = 17, c = -12, d = '\x01', e = 135056262347)
// CHECK-NEXT: (WithAnonymous) WA = {
// CHECK-NEXT:   tag = 't'
// CHECK-NEXT:    = (i = 9, f = 1.26116862E-44)
// CHECK-NEXT:   point = (x = 1, y = 2)
// CHECK-NEXT: }
// CHECK-NEXT: (Outer) O = {
// CHECK-NEXT:   nested = (n = 3)
// CHECK-NEXT:   e = NE2
// CHECK-NEXT:   t = 4
// CHECK-NEXT: }
// CHECK-NEXT: (WithStatics) WS = (member = 5)
// CHECK-NEXT: (Template<short, 3>) T = {
// CHECK-NEXT:   values = ([0] = 1, [1] = 2, [2] = 3)
// CHECK-NEXT: }
// CHECK-NEXT: (NS::InNamespace) NSI = (x = 6)
// CHECK-NEXT: (NS::InAnonymous) NSA = (y = 7)
// CHECK-NEXT: (Incomplete *) IncompletePtr = NULL
// CHECK-NEXT: (Flexible) F = (size = 0, data = int[0] @ 0x{{.*}})

// CHECK:      (int) WithStatics::Storage = 7

// CHECK:      class SomeClass {
// CHECK-NEXT:     Struct s;
// CHECK-NEXT:     Struct * sp;
// CHECK-NEXT:     int arr[2];
// CHECK-NEXT: }
// CHECK:      union Union {
// CHECK-NEXT:     int i;
// CHECK-NEXT:     float f;
// CHECK-NEXT:     char c[4];
// CHECK-NEXT: }
// CHECK:      struct Bitfields {
// CHECK-NEXT:     unsigned int a : 3;
// CHECK-NEXT:     unsigned int b : 5;
// CHECK-NEXT:     int c : 7;
// CHECK-NEXT:     char d : 2;
// CHECK-NEXT:     long long e : 40;
// CHECK-NEXT: }
// CHECK:      struct Outer {
// CHECK-NEXT:     Outer::Nested nested;
// CHECK-NEXT:     Outer::NestedEnum e;
// CHECK-NEXT:     int t;
// CHECK-NEXT: }
// CHECK:      struct Nested {
// CHECK-NEXT:     int n;
// CHECK-NEXT: }
// CHECK:      struct Template<short, 3> {
// CHECK-NEXT:     short values[3];
// CHECK-NEXT: }
// CHECK:      struct InNamespace {
// CHECK-NEXT:     int x;
// CHECK-NEXT: }
// CHECK:      struct Local {
// CHECK-NEXT:     int l;
// CHECK-NEXT: }
// CHECK:      name = "InAnonymous", qualified = "NS::(anonymous namespace)::InAnonymous", byte-size = 4

// CHECK:      (const int) $0 = 42
// CHECK:      (const unsigned char) $1 = '\xff'
// CHECK:      (const Outer::NestedEnum) $2 = NE2
// CHECK:      (Outer::NestedEnum) $3 = NE2
// CHECK:      $4 = 16
// CHECK:      $5 = 12
// CHECK:      $6 = 4
// CHECK:      (long long) $7 = 135056262347
// CHECK:      (int) $8 = 9
// CHECK:      (short) $9 = 2
// CHECK:      (char) $10 = 'b'
