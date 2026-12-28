#pragma once
#import <Foundation/Foundation.h>
#include <array>

struct StartupMode {
    const char *title;
    const char *prepare;
    const char *launch;
    bool session_window{};

    NSArray<NSString *> *arguments(NSString *path, bool preparing) const {
        if (preparing) return @[path, @(prepare)];
        if (session_window) return @[@"--window", path, @(launch)];
        return @[path, @(launch)];
    }
};

// Default to automatic progression. Keep the diagnostic stops opt-in.
inline constexpr std::array startupModes{
    StartupMode{"Automatic", "--prepare-session", "--auto", true},
    StartupMode{"Staged launch diagnostic", "--prepare-launch", "--execute-launch"},
    StartupMode{"5C · First import", "--prepare", "--execute"},
    StartupMode{"5D · Return from _init_env", "--prepare", "--execute-init-env"},
    StartupMode{"5D · Register atexit · Before DT_INIT", "--prepare-atexit", "--execute-atexit"},
    StartupMode{"5D · Execute DT_INIT", "--prepare-dt-init", "--execute-dt-init"},
    StartupMode{"5D · Enter main", "--prepare-main", "--execute-main"},
    StartupMode{"5D · Initialize game intent", "--prepare-game-intent", "--execute-game-intent"},
    StartupMode{"5D · Open video output", "--prepare-video-out", "--execute-video-out"},
    StartupMode{"5D · Initialize user service", "--prepare-user-service", "--execute-user-service"},
    StartupMode{"5D · Initialize controller", "--prepare-pad-init", "--execute-pad-init"},
    StartupMode{"5D · Get initial user", "--prepare-initial-user", "--execute-initial-user"},
    StartupMode{"5D · Open controller", "--prepare-pad-open", "--execute-pad-open"},
    StartupMode{"5D · Query controller", "--prepare-pad-info", "--execute-pad-info"},
    StartupMode{"5D · Copy controller callbacks", "--prepare-copy", "--execute-copy"},
    StartupMode{"5D · Load silent module", "--prepare-sysmodule", "--execute-sysmodule"},
    StartupMode{"5D · Query workspace", "--prepare-ngs2-query", "--execute-ngs2-query"},
    StartupMode{"5D · Allocate workspace", "--prepare-allocate", "--execute-allocate"},
    StartupMode{"5D · Create silent system", "--prepare-ngs2-create", "--execute-ngs2-create"},
    StartupMode{"5D · Create silent sampler", "--prepare-sampler", "--execute-sampler"},
    StartupMode{"5D · Create silent submixer", "--prepare-submixer", "--execute-submixer"},
    StartupMode{"5D · Configure silent voices", "--prepare-voices", "--execute-voices"},
    StartupMode{"5D · Route silent voices", "--prepare-outputs", "--execute-outputs"},
    StartupMode{"5D · Check thread capacity", "--prepare-threads", "--execute-threads"},
    StartupMode{"5D · Prepare save name", "--prepare-records", "--execute-records"},
    StartupMode{"5D · Initialize save services", "--prepare-dialogs", "--execute-dialogs"},
    StartupMode{"5D · Check missing save", "--prepare-missing", "--execute-missing"},
    StartupMode{"5D · Register local context", "--prepare-registration", "--execute-registration"},
    StartupMode{"5D · Prepare graphics data", "--prepare-graphics", "--execute-graphics"},
    StartupMode{"5D · Initialize AGC", "--prepare-agc", "--execute-agc"},
    StartupMode{"5D · Read AGC register defaults", "--prepare-defaults", "--execute-defaults"},
    StartupMode{"5D · Query driver registration", "--prepare-driver", "--execute-driver"},
    StartupMode{"5D · Map graphics memory", "--prepare-direct", "--execute-direct"},
    StartupMode{"5D · Prepare command records", "--prepare-buffers", "--execute-buffers"},
    StartupMode{"5D · Map synchronization memory", "--prepare-sync-buffer", "--execute-sync-buffer"},
    StartupMode{"5D · Prepare two video buffers", "--prepare-display-buffers", "--execute-display-buffers"},
    StartupMode{"5D · Set video attributes", "--prepare-display-attributes", "--execute-display-attributes"},
    StartupMode{"5D · Register video buffers", "--prepare-register-buffers", "--execute-register-buffers"},
    StartupMode{"5D · Create shader", "--prepare-create-shader", "--execute-create-shader"},
    StartupMode{"5D · Register callbacks", "--prepare-callback-table", "--execute-callback-table"},
    StartupMode{"5D · Read clock frequency", "--prepare-frequency", "--execute-frequency"},
    StartupMode{"5D · Check system status", "--prepare-resource-fill", "--execute-resource-fill"},
    StartupMode{"5D · Look up resources", "--prepare-resource-lookups", "--execute-resource-lookups"},
    StartupMode{"5D · Copy resource table", "--prepare-bulk-copy", "--execute-bulk-copy"},
    StartupMode{"5D · Initialize application storage", "--prepare-application-storage", "--execute-application-storage"},
    StartupMode{"5D · Start guest workers", "--prepare-worker-group", "--execute-worker-group"},
    StartupMode{"5D · Read image header", "--prepare-image-header", "--execute-image-header"},
    StartupMode{"5D · Inflate scanlines", "--prepare-image-inflate", "--execute-image-inflate"},
    StartupMode{"5D · Decode RGBA pixels", "--prepare-image-pixels", "--execute-image-pixels"},
    StartupMode{"5D · Upload texture", "--prepare-texture-upload", "--execute-texture-upload"},
};
