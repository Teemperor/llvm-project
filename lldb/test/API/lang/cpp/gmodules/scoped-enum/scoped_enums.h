#ifndef SCOPED_ENUMS_H
#define SCOPED_ENUMS_H

enum class Color : unsigned char { Red, Green, Blue };

namespace ns {
enum class Signed : long long { Min = -9000000000LL, Max = 9000000000LL };
}

struct Holder {
  enum class Mode { Off, On };
  Mode mode;
};

#endif
