#import <Foundation/Foundation.h>

@interface Shape : NSObject {
@public
  int _sides;
}
@property(nonatomic) int sides;
@property(nonatomic, copy) NSString *name;
- (int)perimeter;
@end

@interface Square : Shape
@property(nonatomic) int length;
@end

@interface ImplementedElsewhere : NSObject
@property(nonatomic) int value;
@end

ImplementedElsewhere *make_implemented_elsewhere(void);
