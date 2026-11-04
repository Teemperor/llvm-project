const int g_const = 1;
volatile int g_volatile = 2;
const volatile int g_const_volatile = 3;

#ifdef __BLOCKS__
int (^g_block)(int) = ^(int x) {
  return x + 1;
};
#endif

int main(void) { return g_const + g_volatile + g_const_volatile; }
