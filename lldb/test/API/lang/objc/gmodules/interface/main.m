#import "shapes.h"

@implementation Shape
- (int)perimeter {
  return _sides;
}
@end

@implementation Square
- (int)perimeter {
  return 4 * self.length;
}
@end

int main(void) {
  Square *square = [[Square alloc] init];
  square.sides = 4;
  square.length = 3;
  square.name = @"square";
  Shape *shape = square;
  ImplementedElsewhere *elsewhere = make_implemented_elsewhere();
  return [shape perimeter] + elsewhere.value; // break here
}
