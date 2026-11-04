int main(void) {
  char c = 'a';
  short s = 1;
  double d = 1.5;
  int i = 1;
  int *p0 = &i;
  int *p1 = p0 + 1;
  return c + s + (int)d + (p1 - p0); // break here
}
