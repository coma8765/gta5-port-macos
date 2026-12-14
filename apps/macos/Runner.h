#import <Foundation/Foundation.h>

// Main thread only. A failed worker can still supply a diagnostic report.
@interface PS5Runner : NSObject
- (void)run:(NSString *)executable arguments:(NSArray<NSString *> *)arguments
 completion:(void (^)(NSDictionary *report, NSString *error, BOOL stopRequested))completion;
- (void)stop;
@end

NSString *startupDescription(NSString *launchFlag);
NSString *diagnostics(NSDictionary *report, NSString *error, BOOL stopRequested);
BOOL expectedLaunchStop(NSDictionary *report, NSString *error, BOOL stopRequested);
