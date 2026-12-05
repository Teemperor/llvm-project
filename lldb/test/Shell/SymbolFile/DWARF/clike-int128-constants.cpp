// Check that TypeSystemClike handles enumerators and template arguments that
// don't fit into 64 bits.

// RUN: %clangxx_host -g -gsimple-template-names -std=c++20 -o %t %s
// RUN: %lldb -O "settings set symbols.experimental.enable-typesystem-clike true" %t \
// RUN:   -o "target variable big neg umax flags" \
// RUN:   -o "target variable s_big s_neg s_umax s_enum" \
// RUN:   -o exit | FileCheck %s

enum class E128 : __int128 { Big = (__int128)1 << 100, Neg = -5 };
enum class EU128 : unsigned __int128 { Max = ~(unsigned __int128)0 };
enum class Flags : unsigned __int128 {
  Low = 1,
  High = (unsigned __int128)1 << 100
};

template <auto V> struct S {};

E128 big = E128::Big;
E128 neg = E128::Neg;
EU128 umax = EU128::Max;
Flags flags = Flags((unsigned __int128)Flags::Low |
                    (unsigned __int128)Flags::High | 2);

S<(__int128)1 << 90> s_big;
S<(__int128)-2> s_neg;
S<~(unsigned __int128)0> s_umax;
S<E128::Big> s_enum;

// CHECK: (E128) big = Big
// CHECK: (E128) neg = Neg
// CHECK: (EU128) umax = Max
// CHECK: (Flags) flags = Low | High | 0x2

// CHECK: (S<1237940039285380274899124224>) s_big
// CHECK: (S<-2>) s_neg
// CHECK: (S<340282366920938463463374607431768211455>) s_umax
// CHECK: (S<E128::Big>) s_enum

int main() {}
