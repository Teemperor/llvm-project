#import "protocols.h"

@implementation Person
- (NSString *)name {
  return @"Ada";
}
- (int)age {
  return self.years;
}
@end

int main(void) {
  Person *person = [[Person alloc] init];
  person.years = 36;
  id<Named> named = person;
  NSObject<Named> *object = person;
  return [named age] + (int)[object name].length; // break here
}
