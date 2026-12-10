struct M {
  int x = 1;
  template <typename Fn> void each(Fn &&fn) {
    fn(x); // break in each
  }
};

struct C {
  M m;
  int f();
};

void touch_m(M *);
void touch_c(C *);
int use_other();
