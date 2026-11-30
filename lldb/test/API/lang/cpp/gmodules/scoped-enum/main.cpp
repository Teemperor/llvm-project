#include "scoped_enums.h"

int main() {
  Color color = Color::Blue;
  ns::Signed sign = ns::Signed::Min;
  Holder holder = {Holder::Mode::On};
  Holder::Mode mode = Holder::Mode::Off;
  return static_cast<int>(color) + static_cast<int>(holder.mode) +
         static_cast<int>(mode) + (sign == ns::Signed::Min); // break here
}
