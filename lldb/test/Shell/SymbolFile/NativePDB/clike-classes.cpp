// clang-format off
// REQUIRES: lld, x86

// Test C++ classes from PDB with TypeSystemClike: base classes, virtual bases,
// dynamic classes, methods and pointers to members.

// RUN: %clang_cl --target=x86_64-windows-msvc -Od -Z7 -GS- -GR- -c /Fo%t.obj -- %s
// RUN: lld-link -debug:full -nodefaultlib -entry:main %t.obj -out:%t.exe -pdb:%t.pdb
// RUN: %lldb -O "settings set symbols.experimental.enable-typesystem-clike true" -f %t.exe \
// RUN:   -o "target variable D M Meth DMP" \
// RUN:   -o "type lookup Methods" \
// RUN:   -o "image lookup -t DataMemberPtr" \
// RUN:   -o "image lookup -t MethodPtr" \
// RUN:   -o "image lookup -t MultiDataMemberPtr" \
// RUN:   -o "image lookup -t VirtualMethodPtr" \
// RUN:   -o "expr D.b" \
// RUN:   -o "expr M.b" \
// RUN:   -o "expr M.m" \
// RUN:   -o "expr sizeof(Methods)" \
// RUN:   -o "expr sizeof(Diamond)" \
// RUN:   -o "expr sizeof(DerivedDynamic)" \
// RUN:   -o "expr sizeof(DataMemberPtr)" \
// RUN:   -o "expr sizeof(Meth.ConstMethod(1))" \
// RUN:   -o "expr sizeof(Methods::StaticMethod())" \
// RUN:   -o exit | FileCheck %s

struct Base {
  int b = 1;
};
struct Derived : Base {
  int d = 2;
};
struct MultiA {
  int a = 3;
};
struct MultiB {
  int b = 4;
};
struct Multi : MultiA, MultiB {
  int m = 5;
};
struct VBase {
  int v = 6;
};
struct VLeft : virtual VBase {
  int l = 7;
};
struct VRight : virtual VBase {
  int r = 8;
};
struct Diamond : VLeft, VRight {
  int dia = 9;
};
struct Dynamic {
  virtual ~Dynamic() {}
  virtual int Get() { return x; }
  int x = 10;
};
struct DerivedDynamic : Dynamic {
  int Get() override { return y; }
  int y = 11;
};

struct Methods {
  Methods() {}
  ~Methods() {}
  void Method() {}
  int ConstMethod(int i) const { return i; }
  void VolatileMethod() volatile {}
  static int StaticMethod() { return 0; }
  virtual void VirtualMethod() {}
  void RefMethod() & {}
  void RValueRefMethod() && {}
  Methods &operator=(const Methods &) { return *this; }
  int field = 12;
};

typedef int Base::*DataMemberPtr;
typedef void (Methods::*MethodPtr)();
typedef int Multi::*MultiDataMemberPtr;
typedef int (Dynamic::*VirtualMethodPtr)();

Derived D;
Multi M;
Diamond Dia;
DerivedDynamic DD;
Methods Meth;
DataMemberPtr DMP = &Base::b;
MethodPtr MP = &Methods::Method;

int main() {
  MultiDataMemberPtr mdmp = &Multi::m;
  VirtualMethodPtr vmp = &Dynamic::Get;
  Methods m;
  m.Method();
  m.ConstMethod(1);
  m.VolatileMethod();
  m.RefMethod();
  Methods().RValueRefMethod();
  return Methods::StaticMethod() + (D.*DMP) + (M.*mdmp) + (DD.*vmp)();
}

extern "C" int atexit(void (*)()) { return 0; }
void operator delete(void *, unsigned long long) {}

// CHECK:      (Derived) D = {
// CHECK-NEXT:   Base = (b = 1)
// CHECK-NEXT:   d = 2
// CHECK-NEXT: }
// CHECK-NEXT: (Multi) M = {
// CHECK-NEXT:   MultiA = (a = 3)
// CHECK-NEXT:   MultiB = (b = 4)
// CHECK-NEXT:   m = 5
// CHECK-NEXT: }
// CHECK-NEXT: (Methods) Meth = (field = 0)
// CHECK-NEXT: (int Base::*) DMP = 0x00000000

// CHECK:      struct Methods {
// CHECK-NEXT:     int field;
// CHECK:          void Method();
// CHECK-NEXT:     int ConstMethod(int) const;
// CHECK-NEXT:     void VolatileMethod() volatile;
// CHECK-NEXT:     static int StaticMethod();
// CHECK-NEXT:     void VirtualMethod();
// CHECK-NEXT:     void RefMethod() &;
// CHECK-NEXT:     void RValueRefMethod() &&;
// CHECK-NEXT:     Methods & operator=(const Methods &);
// CHECK-NEXT: }

// CHECK: name = "int Base::*", byte-size = 4, compiler_type = "int Base::*"
// CHECK: name = "void (Methods::*)()", byte-size = 8, compiler_type = "void (Methods::*)()"
// CHECK: name = "int Multi::*", byte-size = 4, compiler_type = "int Multi::*"
// CHECK: name = "int (Dynamic::*)()", byte-size = 8, compiler_type = "int (Dynamic::*)()"

// CHECK:      (int) $0 = 1
// CHECK:      (int) $1 = 4
// CHECK:      (int) $2 = 5
// CHECK:      $3 = 16
// CHECK:      $4 = 48
// CHECK:      $5 = 24
// CHECK:      $6 = 4
// CHECK:      $7 = 4
// CHECK:      $8 = 4
