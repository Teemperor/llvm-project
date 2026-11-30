#import "categories.h"

@interface Account () {
@public
  int _secret;
}
@property(nonatomic) int extensionProperty;
@end

@implementation Account
@end

@implementation Account (Interest)
- (int)balanceWithInterest {
  return self.balance + self.balance / 10;
}
@end

@implementation NSString (Shouting)
- (NSString *)shouted {
  return [self uppercaseString];
}
@end

int main(void) {
  Account *account = [[Account alloc] init];
  account.balance = 100;
  account.extensionProperty = 5;
  account->_secret = 6;
  NSString *string = @"hello";
  return [account balanceWithInterest] + (int)[string shouted].length; // break here
}
