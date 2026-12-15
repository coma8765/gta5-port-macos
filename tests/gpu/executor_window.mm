#import <AppKit/AppKit.h>
#include "gpu/metal/executor.hpp"
#include "macos/metal_stream.h"
#include "observed_fixture.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <iostream>
#include <string_view>

namespace {
using namespace ps5::gpu::metal;
using namespace ps5::macos;
using namespace std::chrono;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

ObservedBatch generated(uint32_t color) {
    auto capture = observed_fixture();
    auto& words = capture.commands.words;
    require(std::ranges::count(words, 0xff0000ffu) == 4, "unexpected generated clear");
    std::ranges::replace(words, 0xff0000ffu, color);
    return ObservedBatch(capture);
}

FrameId frame(Ticket t) {
    return {t.session, t.sequence, t.generation, unsigned(t.slot)};
}

// Single publication per accepted render. The Metal callback owns only this
// mailbox, even if the user closes the window during GPU execution.
struct Delivery {
    Ticket ticket;
    id<MTLTexture> texture;
    NSError* error;
};

struct Mailbox {
    std::optional<const Delivery> result;
    std::atomic<bool> ready{false};
};

struct Lease {
    Ticket ticket;
    std::shared_ptr<Mailbox> pending;
};

Lease render(Executor& executor, const ObservedBatch& work, uint64_t sequence) {
    auto mail = std::make_shared<Mailbox>();
    const auto reservation = executor.submit(sequence, work,
        ^(Ticket ticket, id<MTLTexture> texture, double, NSError* error) {
            mail->result.emplace(Delivery{ticket, texture, error});
            mail->ready.store(true, std::memory_order_release);
        });
    require(reservation.status == Admission::accepted, "render admission failed");
    return {reservation.ticket, mail};
}

void publish(MetalStream& stream, std::deque<Lease>& leases) {
    for (auto& lease : leases) {
        if (!lease.pending) continue;
        if (!lease.pending->ready.load(std::memory_order_acquire)) break;
        const auto& output = *lease.pending->result;
        require(output.ticket == lease.ticket, "wrong completion ticket");
        require(!output.error && output.texture, "GPU render failed");
        const auto id = frame(lease.ticket);
        require(stream.submit(id, output.texture), "stream submission failed");
        // Exercise both orders of the presentation rendezvous. A flip
        // request alone never counts as a completed render or display.
        if (id.sequence % 2) stream.flip(id);
        stream.complete(id);
        if (!(id.sequence % 2)) stream.flip(id);
        lease.pending.reset();
    }
}

void present() {
    // Two muted, nearly equal-luminance colors at the generated extent.
    const auto odd = generated(0xff796150);
    const auto even = generated(0xff746251);
    MetalStream stream(320, 180, MetalStream::Source::generated);
    Executor executor(stream.device(), stream.session(), 2);
    std::deque<Lease> leases;
    constexpr unsigned goal = 120;
    unsigned consecutive = 0;
    uint64_t submitted = 0, retired = 0;
    __block bool tick = false, closed = false;
    auto report = [&] {
        const auto stats = stream.stats();
        std::cout << "source=generated submitted=" << submitted << " retired=" << retired
                  << " presented=" << stats.presented << " drops=" << stats.dropped
                  << " errors=" << stats.errors << " consecutive=" << consecutive
                  << " peak=" << executor.peak() << '\n';
    };
    try {
        // The display link only signals the main loop. No reentrant pump
        // or exception unwinding through an AppKit callback.
        stream.pace(60, ^{ tick = true; }, ^{ closed = true; });
        const auto deadline = steady_clock::now() + seconds(12);
        while (consecutive < goal) {
            @autoreleasepool {
                require(stream.window().poll() && !closed, "window closed");
                require(steady_clock::now() < deadline, "presentation timeout");
                while (const auto receipt = stream.retire()) {
                    require(!leases.empty() && !leases.front().pending, "unexpected receipt");
                    const auto ticket = leases.front().ticket;
                    require(receipt->id == frame(ticket) && ticket.sequence == retired + 1,
                            "mismatched presentation receipt");
                    require(executor.retire(ticket), "consumer release failed");
                    leases.pop_front();
                    ++retired;
                    if (receipt->error) {
                        const std::string_view reason(receipt->error);
                        require(reason == "drawable_dropped" || reason == "drawable_unavailable",
                                receipt->error);
                        consecutive = 0;
                    } else {
                        require(std::isfinite(receipt->presented) && receipt->presented > 0,
                                "missing presentation timestamp");
                        ++consecutive;
                    }
                }
                // Bound the tail too. Success leaves no pending frames.
                while (leases.size() < executor.capacity() && consecutive + leases.size() < goal) {
                    const auto sequence = submitted + 1;
                    leases.push_back(render(executor, sequence % 2 ? odd : even, sequence));
                    submitted = sequence;
                }
                publish(stream, leases);
                if (tick) {
                    tick = false;
                    require(stream.pump(), "stream closed");
                }
                [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.002]];
            }
        }
        require(leases.empty() && !executor.occupancy() && executor.peak() == 2,
                "unexpected lease accounting");
        const auto stats = stream.stats();
        require(!stats.errors && stats.presented + stats.dropped == submitted,
                "unexpected stream totals");
    } catch (...) {
        // Abandon remaining leases on stop. Never recycle their storage.
        executor.stop();
        report();
        stream.stop();
        throw;
    }
    executor.stop();
    report();
    stream.stop();
}
}

int main(int argc, char** argv) try {
    if (argc != 2 || std::string_view(argv[1]) != "--window") {
        std::cerr << "usage: gpu_executor_window --window\n";
        return 2;
    }
    @autoreleasepool {
        present();
    }
} catch (const ps5::gpu::Error& error) {
    std::cerr << error.reason << " at offset " << error.offset << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
