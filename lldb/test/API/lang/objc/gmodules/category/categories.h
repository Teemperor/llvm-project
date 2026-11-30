#import <Foundation/Foundation.h>

@interface Account : NSObject
@property(nonatomic) int balance;
@end

@interface Account (Interest)
- (int)balanceWithInterest;
@end

@interface NSString (Shouting)
- (NSString *)shouted;
@end
