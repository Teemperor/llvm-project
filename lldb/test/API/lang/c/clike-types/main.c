const int g_const = 1;
volatile int g_volatile = 2;
const volatile int g_const_volatile = 3;

int main(void) { return g_const + g_volatile + g_const_volatile; }
