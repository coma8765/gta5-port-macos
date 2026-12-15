#pragma once
#import <Foundation/Foundation.h>
#include <charconv>
#include <cmath>
#include <string_view>

// NSNumber compares true equal to 1. Keep JSON flags and measurements distinct.
inline bool generatedFlag(id value, bool expected) {
    return [value isKindOfClass:NSNumber.class] &&
           CFGetTypeID((__bridge CFTypeRef)value) == CFBooleanGetTypeID() &&
           [value boolValue] == expected;
}

inline bool generatedNumber(NSNumber *value) {
    return [value isKindOfClass:NSNumber.class] &&
           CFGetTypeID((__bridge CFTypeRef)value) != CFBooleanGetTypeID() &&
           std::isfinite(value.doubleValue);
}

// Keep these reports separate from the launcher's guest startup diagnostics.
inline bool generatedReport(NSDictionary *report) {
    return [report[@"source"] isEqual:@"generated"] && generatedFlag(report[@"executed"], false);
}

inline bool generatedProbePassed(NSDictionary *report) {
    if (!generatedReport(report) || ![report[@"status"] isEqual:@"pass"] ||
        ![report[@"reason"] isEqual:@"probe_complete"]) return false;

    for (NSString *field in @[@"moved", @"action", @"released", @"controller_resume"])
        if (!generatedFlag(report[field], true)) return false;

    for (NSString *field in @[@"fps", @"median_ms", @"p95_ms", @"p99_ms"]) {
        NSNumber *value = report[field];
        if (!generatedNumber(value) || value.doubleValue <= 0) return false;
    }
    // Parse the numeric value's decimal spelling. Casting through double or
    // signed long long loses precision at the upper end of a uint64 counter.
    auto count = [&](NSString *field, uint64_t& result) {
        NSNumber *value = report[field];
        if (!generatedNumber(value) || std::trunc(value.doubleValue) != value.doubleValue) return false;
        NSString *spelling = value.stringValue;
        std::string_view digits(spelling.UTF8String);
        auto end = digits.data() + digits.size();
        auto parsed = std::from_chars(digits.data(), end, result);
        return parsed.ec == std::errc{} && parsed.ptr == end;
    };
    uint64_t session, restarts, submitted, completed, presented, dropped, errors;
    if (!count(@"session", session) || !session || !count(@"restarts", restarts) ||
        !count(@"submitted", submitted) || !count(@"completed", completed) ||
        !count(@"presented", presented) || !count(@"dropped", dropped) ||
        !count(@"errors", errors) || errors) return false;

    // Both producer slots can be outstanding. Subtract only after validating
    // the ordering so even malformed counters near UINT64_MAX cannot wrap.
    return presented >= 120 && submitted >= completed && completed >= presented &&
           dropped <= completed - presented && submitted - presented - dropped <= 2;
}
