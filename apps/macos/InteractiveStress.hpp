#pragma once
#import "macos/controller.h"

// Only the opt-in generated stress mode uses this observer. Hold at most
// one real completion until the same slot in the next session is encoding.
namespace {
struct Stress {
    static constexpr unsigned cycles = 12;
    struct Retired {
        bool tracked{};
        std::weak_ptr<GuestKeyboard> keyboard;
        std::array<std::weak_ptr<BatchRenderer>, 2> renderers;
        __weak id<MTLTexture> texture;
    };
    std::array<Retired, cycles + 1> retired{};
    FrameId delayed{};
    id<MTLTexture> texture{};
    double seconds{};
    unsigned resets{}, rejected{};
    bool closing{}, closed{};
    NSWindow *closedWindow{};
    FrameStats finalStats{};
    uint64_t session{}, submitted{}, completed{};

    struct References {
        unsigned tracked{}, released{}, keyboards{}, producers{}, textures{};
    };

    References references() const {
        References refs{};
        for (const auto& r : retired) {
            if (!r.tracked) continue;
            ++refs.tracked;
            const bool keyboard = !r.keyboard.expired();
            const bool producer = !r.renderers[0].expired() || !r.renderers[1].expired();
            const bool texture = r.texture != nil;
            refs.keyboards += keyboard;
            refs.producers += producer;
            refs.textures += texture;
            refs.released += !keyboard && !producer && !texture;
        }
        return refs;
    }

    unsigned released() const { return references().released; }

    // Exercise the real GameController adapter using a generated profile.
    // No external device, synthetic guest returns or texture readback.
    bool inputs(MetalStream& stream, Scene& scene) {
        auto keys = stream.window().keyboard();
        auto controller = [[PS5ControllerInput alloc] initWithKeyboard:keys];
        auto pad = GCController.controllerWithExtendedGamepad;
        [controller selectFrom:@[pad]];
        auto profile = pad.extendedGamepad;
        auto changed = profile.valueChangedHandler;
        if (!changed || keys->sample(1).buttons) return false;
        [profile.buttonA setValue:1];
        changed(profile, profile.buttonA);
        if (!scene.step(2).action) return false;
        [controller selectFrom:@[]];
        changed(profile, profile.buttonA);
        if (scene.step(3).action) return false;

        keys->key(2, true);
        if (keys->sample(4).left_x != 255) return false;
        [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidResignKeyNotification
                                                          object:stream.hostWindow()];
        if (keys->sample(5).left_x != 128 || scene.step(6).x != 160) return false;
        keys->key(49, true);
        return scene.step(7).action;
    }

    NSDictionary *metrics() const {
        const auto refs = references();
        return @{@"stale_rejected": @(rejected), @"released_sessions": @(refs.released),
                 @"tracked_sessions": @(refs.tracked), @"pending_keyboards": @(refs.keyboards),
                 @"pending_producers": @(refs.producers), @"pending_textures": @(refs.textures),
                 @"input_resets": @(resets), @"closed": @(closed)};
    }
};
}
