struct A {
  static int s_var;
  static const long s_const = 47;
  int member;
};

int A::s_var = 7;

int main() {
  A a;
  a.member = 1;
  return a.member + A::s_var; // break here
}
