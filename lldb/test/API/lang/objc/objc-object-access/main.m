#import <Foundation/Foundation.h>

@interface Base : NSObject {
@public
  int _base_value;
}
@end

@implementation Base
@end

@interface Derived : Base {
@public
  int _derived_value;
  char _letter;
}
@end

@implementation Derived {
@public
  // Ivar declared in the implementation.
  long _impl_value;
}
@end

void stop_here(Derived *obj, Base *base_ptr, int iteration) {
  obj->_derived_value = iteration; // break here
}

int main(int argc, const char *argv[]) {
  @autoreleasepool {
    Derived *obj = [[Derived alloc] init];
    obj->_base_value = 1;
    obj->_letter = 'x';
    obj->_impl_value = 3;
    for (int i = 0; i < 100; ++i)
      stop_here(obj, obj, i);
  }
  return 0;
}
