#pragma once
#import <Foundation/Foundation.h>

// Main-thread selection. A generation owns one inspect/check/live worker and its
// display. Stop revokes callbacks, but only reaping + display drain free the slot.
@interface PS5SourceSession : NSObject
@property(nonatomic, readonly) NSURL *url;
@property(nonatomic, readonly) NSString *executable;
@property(nonatomic, readonly) BOOL cold;
@property(nonatomic, readonly) BOOL canLaunch;
- (BOOL)select:(NSURL *)url;
- (void)clear;
- (uint64_t)begin;
- (BOOL)owns:(uint64_t)generation;
- (BOOL)accepts:(uint64_t)generation;
- (void)stop;
// Nil means a stale completion. Otherwise return the short status for the UI.
- (NSString *)finish:(uint64_t)generation inspection:(BOOL)inspection
              report:(NSDictionary *)report error:(NSString *)error stopped:(BOOL)stopped;
@end
