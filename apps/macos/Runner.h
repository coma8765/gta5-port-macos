#import <Foundation/Foundation.h>

// Main thread only. A failed worker can still supply a diagnostic report.
@interface PS5Runner : NSObject
- (void)run:(NSString *)executable arguments:(NSArray<NSString *> *)arguments
 completion:(void (^)(NSDictionary *report, NSString *error))completion;
- (void)stop;
@end
