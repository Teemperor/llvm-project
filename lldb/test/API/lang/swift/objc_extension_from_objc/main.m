#import "Device.h"
#import "Extension-Swift.h"

@implementation Device
@end

int main() {
  Device *device = [Device new];
  device.nativeArchitecture = @"arm64e";
  NSString *a = device.nativeArchitectureNonnull;
  NSString *b = device.categoryProperty;
  NSLog(@"%@ %@", a, b); // break here
  return 0;
}
