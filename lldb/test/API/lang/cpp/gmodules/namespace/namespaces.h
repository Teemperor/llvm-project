#ifndef NAMESPACES_H
#define NAMESPACES_H

namespace outer {
struct Thing {
  int value;
};

namespace inner {
struct Thing {
  long value;
};
} // namespace inner

inline namespace v1 {
struct Versioned {
  int version;
};
} // namespace v1
} // namespace outer

namespace {
struct Internal {
  int hidden;
};
} // namespace

struct Thing {
  char value;
};

#endif
