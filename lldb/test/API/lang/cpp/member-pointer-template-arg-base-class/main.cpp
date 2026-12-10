struct S {
  int a;
  int b;
};

template <typename T, int T::*P> struct traits {};

template <typename ValueTraits> struct list_impl {
  typedef ValueTraits value_traits;
  // The base class is referenced through a typedef.
  struct data_t : public value_traits {
    int x;
  } data_;
};

// Two specializations that differ only in a pointer-to-member template
// argument.
struct holder {
  list_impl<traits<S, &S::a>> l1;
  list_impl<traits<S, &S::b>> l2;
};

holder h = {{{{}, 1}}, {{{}, 2}}};

int main() { return h.l1.data_.x + h.l2.data_.x; }
