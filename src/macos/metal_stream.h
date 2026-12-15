#pragma once
#import <Metal/Metal.h>
#include "macos/pacing.hpp"
#include "macos/guest_window.hpp"

@class NSWindow;

namespace ps5::macos {
// One stream per window, confined to the main thread. Forward producer
// notifications there with their original session ID. A stopped stream
// cannot be restarted. Create a fresh one with a fresh keyboard instead.
class MetalStream {
    struct State;
    GuestWindow window_;
    std::unique_ptr<State> state_;

public:
    enum class Source { generated, guest };
    MetalStream(uint32_t width, uint32_t height, Source);
    ~MetalStream();
    GuestWindow& window() { return window_; }
    id<MTLDevice> device() const;
    uint64_t session() const;

    // Same-device fixed-size BGRA8Unorm or shader-readable RGBA8Unorm.
    // RGBA uses Metal Performance Shaders. The renderer owns the texture
    // contents through complete(), then keeps them immutable until retire().
    // On stop abandon outstanding textures, never recycle their storage.
    bool submit(FrameId, id<MTLTexture>);
    void complete(FrameId);
    void flip(FrameId);
    // Call on each display tick. No nested event loop or waits for drawables.
    bool pump();
    std::optional<Receipt> retire();
    // The view's display link follows the monitor across Spaces. Closing
    // must be handled independently because a hidden view receives no ticks.
    void pace(float preferredHz, void (^tick)(void), void (^closed)(void));
    FrameStats stats() const;
    void interruptCadence();
    void stop();
    NSWindow *hostWindow() const;
};
}
