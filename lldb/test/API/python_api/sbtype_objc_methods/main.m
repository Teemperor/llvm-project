#import <Foundation/NSObject.h>

@interface Foo : NSObject
- (int)addInt:(int)i char:(char)c;
+ (float)classMethod;
@end

@implementation Foo
- (int)addInt:(int)i char:(char)c {
  return i + c;
}
+ (float)classMethod {
  return 1.5f;
}
@end

int main(void) {
  Foo *foo = [Foo new];
  id obj = foo;
  Class cls = [Foo class];
  SEL sel = @selector(classMethod);
  return [foo addInt:1 char:2]; // break here
}
