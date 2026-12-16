#import <Foundation/Foundation.h>

@interface Device : NSObject
@property(copy) NSString *nativeArchitecture;
@end

@interface Device (NoDebugInfo)
@property(readonly) NSString *categoryProperty;
@end
