// Evaluate an expression while stopped in a member function whose class only
// has a declaration in the debug info (its key function is in a -g0 TU). The
// expression must be wrapped in a plain function instead of being injected into
// the definition-less class, so a member reference is an undeclared identifier.

// UNSUPPORTED: system-windows

// RUN: %clangxx_host -g0 -O0 -DKEY_TU -c %s -o %t-key.o
// RUN: %clangxx_host -g -O0 -fno-standalone-debug -c %s -o %t-main.o
// RUN: %clangxx_host %t-key.o %t-main.o -o %t.out
// RUN: %lldb %t.out -o "b Cls::getVal" -o run -o "expr 1" -o "expr val" \
// RUN:   -o exit 2>&1 | FileCheck %s

struct Cls {
  virtual ~Cls();
  int val;
  int getVal() { return val + 1; }
};

#ifdef KEY_TU
Cls::~Cls() {}
Cls *makeCls() {
  Cls *c = new Cls();
  c->val = 41;
  return c;
}
#else
Cls *makeCls();

int main() {
  Cls *p = makeCls();
  return p->getVal();
}
#endif

// The frame is a member function of a class with no definition anywhere.
// CHECK: stop reason = breakpoint
// CHECK: Cls::getVal

// An expression that does not touch the object still evaluates.
// CHECK: (lldb) expr 1
// CHECK: (int) $0 = 1

// An unqualified member reference cannot resolve (there is no class definition
// to look it up in), but it must be a normal diagnostic.
// CHECK: (lldb) expr val
// CHECK: error: use of undeclared identifier 'val'
