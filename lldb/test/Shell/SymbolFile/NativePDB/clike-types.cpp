// clang-format off
// REQUIRES: lld, x86

// Test builtin, pointer, reference, qualified, array, typedef, enum and
// function types from PDB with TypeSystemClike.

// RUN: %clang_cl --target=x86_64-windows-msvc -Od -Z7 -GS- -c /Fo%t.obj -- %s
// RUN: lld-link -debug:full -nodefaultlib -entry:main %t.obj -out:%t.exe -pdb:%t.pdb
// RUN: %lldb -O "settings set symbols.experimental.enable-typesystem-clike true" -f %t.exe \
// RUN:   -o "target variable B C SC UC C16 C32 WC S US I UI L UL LL ULL F D LD NP" \
// RUN:   -o "target variable IP CIP IPC CVI IR IRR VP CVP IPP IA IAA IAP" \
// RUN:   -o "target variable IT IAl" \
// RUN:   -o "target variable E SE U64E NE NT AnE" \
// RUN:   -o "target variable FuncPtr VarFuncPtr FuncRef" \
// RUN:   -o "type lookup Enum" \
// RUN:   -o "type lookup ScopedEnum" \
// RUN:   -o "type lookup NS::InnerTypedef" \
// RUN:   -o "type lookup LocalEnum" \
// RUN:   -o "image lookup -t AnonEnum" \
// RUN:   -o "expr sizeof(IAA)" \
// RUN:   -o "expr I + UC" \
// RUN:   -o "expr IA[1]" \
// RUN:   -o "expr (int)ScopedEnum::SB" \
// RUN:   -o "expr sizeof(U64Enum)" \
// RUN:   -o "expr (IntAlias)0" \
// RUN:   -o "expr sizeof(Func(1, 0))" \
// RUN:   -o exit | FileCheck %s

bool B = true;
char C = 'c';
signed char SC = -1;
unsigned char UC = 1;
char16_t C16 = u'a';
char32_t C32 = U'b';
wchar_t WC = L'w';
short S = -2;
unsigned short US = 2;
int I = -3;
unsigned int UI = 3;
long L = -4;
unsigned long UL = 4;
long long LL = -5;
unsigned long long ULL = 5;
float F = 1.5f;
double D = 2.5;
long double LD = 3.5;
decltype(nullptr) NP = nullptr;

int *IP = &I;
const int *CIP = &I;
extern int *const IPC = &I;
extern const volatile int CVI = 6;
int &IR = I;
int &&IRR = static_cast<int &&>(I);
void *VP = nullptr;
const void *CVP = nullptr;
int **IPP = &IP;
int IA[3] = {1, 2, 3};
int IAA[2][3] = {};
int (*IAP)[3] = &IA;

typedef int IntTypedef;
IntTypedef IT = 7;
using IntAlias = const IntTypedef *;
IntAlias IAl = nullptr;

enum Enum { EA = 1, EB = 2 };
enum class ScopedEnum : unsigned char { SA = 1, SB = 255 };
enum class U64Enum : unsigned long long { Max = ~0ULL };
Enum E = EB;
ScopedEnum SE = ScopedEnum::SB;
U64Enum U64E = U64Enum::Max;

namespace NS {
namespace Inner {
enum InnerEnum { IE = 3 };
}
typedef Inner::InnerEnum InnerTypedef;
} // namespace NS
NS::Inner::InnerEnum NE = NS::Inner::IE;
NS::InnerTypedef NT = NS::Inner::IE;

namespace {
enum AnonEnum { AE };
}
AnonEnum AnE = AE;

int Func(int, char *) { return 0; }
void VarFunc(int, ...) {}
int (*FuncPtr)(int, char *) = &Func;
void (*VarFuncPtr)(int, ...) = &VarFunc;
int (&FuncRef)(int, char *) = Func;

int main() {
  enum LocalEnum { LA = 4 };
  LocalEnum local = LA;
  return local + AnE;
}

// CHECK:      (bool) B = true
// CHECK-NEXT: (char) C = 'c'
// CHECK-NEXT: (signed char) SC = '\xff'
// CHECK-NEXT: (unsigned char) UC = '\x01'
// CHECK-NEXT: (char16_t) C16 = U+0061 u'a'
// CHECK-NEXT: (char32_t) C32 = U+0062 U'b'
// CHECK-NEXT: (wchar_t) WC = L'w'
// CHECK-NEXT: (short) S = -2
// CHECK-NEXT: (unsigned short) US = 2
// CHECK-NEXT: (int) I = -3
// CHECK-NEXT: (unsigned int) UI = 3
// CHECK-NEXT: (long) L = -4
// CHECK-NEXT: (unsigned long) UL = 4
// CHECK-NEXT: (long long) LL = -5
// CHECK-NEXT: (unsigned long long) ULL = 5
// CHECK-NEXT: (float) F = 1.5
// CHECK-NEXT: (double) D = 2.5
// CHECK-NEXT: (double) LD = 3.5
// CHECK-NEXT: (std::nullptr_t) NP = 0x0000000000000000

// CHECK:      (int *) IP = 0x{{.*}}
// CHECK-NEXT: (const int *) CIP = 0x{{.*}}
// CHECK-NEXT: (int *const) IPC = 0x{{.*}}
// CHECK-NEXT: (const volatile int) CVI = 6
// CHECK-NEXT: (int &) IR = 0x{{.*}} (&IR = -3)
// CHECK-NEXT: (int &&) IRR = 0x{{.*}} (&IRR = -3)
// CHECK-NEXT: (void *) VP = 0x0000000000000000
// CHECK-NEXT: (const void *) CVP = 0x0000000000000000
// CHECK-NEXT: (int **) IPP = 0x{{.*}}
// CHECK-NEXT: (int[3]) IA = ([0] = 1, [1] = 2, [2] = 3)
// CHECK-NEXT: (int[2][3]) IAA = {
// CHECK-NEXT:   [0] = ([0] = 0, [1] = 0, [2] = 0)
// CHECK-NEXT:   [1] = ([0] = 0, [1] = 0, [2] = 0)
// CHECK-NEXT: }
// CHECK-NEXT: (int[3] *) IAP = 0x{{.*}}

// CHECK:      (int) IT = 7
// CHECK-NEXT: (const int *) IAl = 0x0000000000000000

// CHECK:      (Enum) E = EB
// CHECK-NEXT: (ScopedEnum) SE = SB
// CHECK-NEXT: (U64Enum) U64E = Max
// CHECK-NEXT: (NS::Inner::InnerEnum) NE = IE
// CHECK-NEXT: (NS::Inner::InnerEnum) NT = IE
// CHECK-NEXT: (AnonEnum) AnE = AE

// CHECK:      (int (*)(int, char *)) FuncPtr = 0x{{.*}}
// CHECK-NEXT: (void (*)(int, ...)) VarFuncPtr = 0x{{.*}}
// CHECK-NEXT: (int (&)(int, char *)) FuncRef = 0x{{.*}}

// CHECK:      enum Enum {
// CHECK-NEXT:     EA = 1,
// CHECK-NEXT:     EB = 2,
// CHECK-NEXT: }
// CHECK:      enum ScopedEnum {
// CHECK-NEXT:     SA = 1,
// CHECK-NEXT:     SB = 255,
// CHECK-NEXT: }
// CHECK:      enum NS::Inner::InnerEnum {
// CHECK-NEXT:     IE = 3,
// CHECK-NEXT: }
// CHECK:      enum LocalEnum {
// CHECK-NEXT:     LA = 4,
// CHECK-NEXT: }
// CHECK:      name = "AnonEnum", qualified = "(anonymous namespace)::AnonEnum", byte-size = 4

// CHECK:      $0 = 24
// CHECK:      (int) $1 = -2
// CHECK:      (int) $2 = 2
// CHECK:      (int) $3 = 255
// CHECK:      $4 = 8
// CHECK:      (IntAlias) $5 = 0x0000000000000000
// CHECK:      $6 = 4
