#import "SourceSession.h"
#include "runtime/selected_executable.hpp"

@implementation PS5SourceSession {
    uint64_t _generation;
    BOOL _busy, _stopping;
}

- (instancetype)init {
    if ((self = [super init])) _cold = ps5::runtime::cold_selection_enabled() || ps5::runtime::static_selection_enabled();
    return self;
}

- (BOOL)select:(NSURL *)url {
    // Cancelling the panel keeps the previous validated choice intact.
    if (_busy || !url.isFileURL) return NO;
    _url = url;
    _executable = nil;
    return YES;
}

- (void)clear {
    if (_busy) return;
    _url = nil;
    _executable = nil;
}

- (BOOL)canLaunch {
    return !_busy && _url && (!_cold || _executable);
}

- (uint64_t)begin {
    if (_busy) return 0;
    _busy = YES;
    _stopping = NO;
    return ++_generation;
}

- (BOOL)owns:(uint64_t)generation { return _busy && _generation == generation; }

- (BOOL)accepts:(uint64_t)generation {
    return [self owns:generation] && !_stopping;
}

- (void)stop { if (_busy) _stopping = YES; }

- (NSString *)finish:(uint64_t)generation inspection:(BOOL)inspection
              report:(NSDictionary *)report error:(NSString *)error stopped:(BOOL)stopped {
    if (![self owns:generation]) return nil;
    _busy = NO;
    NSString *reason = [report[@"reason"] isKindOfClass:NSString.class] ?
        report[@"reason"] : (error ?: @"Finished");
    if (!_cold || !_url) return reason;

    if (inspection && !error && [report[@"track"] isEqual:@"inspect"] &&
        [report[@"status"] isEqual:@"pass"] && [report[@"executed"] isEqual:@NO]) {
        NSString *digest = report[@"executable_sha256"];
        auto hex = [NSCharacterSet characterSetWithCharactersInString:@"0123456789abcdef"];
        if ([digest isKindOfClass:NSString.class] && digest.length == 64 &&
            [digest rangeOfCharacterFromSet:hex.invertedSet].location == NSNotFound)
            _executable = [digest copy];
        else error = @"invalid_identity";
    } else if (inspection && !error) error = @"invalid_inspection";

    // Closing the common session window can report a cooperative cancellation
    // with exit status zero, without a Stop request from the launcher.
    stopped |= [reason isEqual:@"cancelled"];
    if (!stopped && !_stopping && !error && report && ![report[@"status"] isEqual:@"fail"])
        return reason;
    [self clear];
    if ([reason isEqual:@"selected_executable_changed"] || [reason isEqual:@"source_changed"])
        return @"Source changed. Open it again.";
    if (stopped || _stopping) return @"Stopped. Choose another source.";
    if ([reason isEqual:@"cold_compiler_unavailable"] || [reason isEqual:@"arm_native_unavailable"] ||
        [reason isEqual:@"arm_runtime_unavailable"]) return @"Native code unavailable for this source.";
    if ([reason hasPrefix:@"unsupported"] || [reason isEqual:@"unresolved_call"] ||
        [reason isEqual:@"service_boundary"]) return @"Unsupported source or feature. See details.";
    return inspection ? @"Invalid source. Choose another image or folder." : @"Launch failed. See details.";
}
@end
