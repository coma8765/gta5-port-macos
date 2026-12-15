#pragma once
#import <Foundation/Foundation.h>

// Separate process entry point. Accepts generated modes only.
int runGenerated(NSArray<NSString *> *arguments);
