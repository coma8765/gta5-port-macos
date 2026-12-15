#pragma once
#import <Foundation/Foundation.h>
#include <cmath>

// Keep these reports separate from the launcher's guest startup diagnostics.
inline bool generatedReport(NSDictionary *report) {
    return [report[@"source"] isEqual:@"generated"] && [report[@"executed"] isEqual:@NO];
}

inline bool generatedProbePassed(NSDictionary *report) {
    if (!generatedReport(report) || ![report[@"status"] isEqual:@"pass"] ||
        ![report[@"reason"] isEqual:@"probe_complete"] || ![report[@"errors"] isEqual:@0] ||
        ![report[@"moved"] isEqual:@YES] || ![report[@"action"] isEqual:@YES] ||
        ![report[@"released"] isEqual:@YES]) return false;

    for (NSString *field in @[@"session", @"submitted", @"completed", @"presented",
                              @"fps", @"median_ms", @"p95_ms"]) {
        NSNumber *value = report[field];
        if (![value isKindOfClass:NSNumber.class] || !std::isfinite(value.doubleValue) ||
            value.doubleValue <= 0) return false;
    }
    return [report[@"submitted"] compare:report[@"completed"]] != NSOrderedAscending &&
           [report[@"completed"] compare:report[@"presented"]] != NSOrderedAscending &&
           [report[@"presented"] compare:@120] != NSOrderedAscending;
}
