#import <Foundation/Foundation.h>

@protocol Named
- (NSString *)name;
@optional
- (int)age;
@end

@interface Person : NSObject <Named>
@property(nonatomic) int years;
@end
