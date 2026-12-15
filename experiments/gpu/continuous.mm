// Generated offscreen throughput probe. The consumer releases textures in
// sequence order. No guest loop, flip, presentation, or input is involved.
#include "gpu/metal/executor.hpp"
#include "observed_fixture.hpp"

#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <future>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu::metal;
using Clock = std::chrono::steady_clock;
constexpr std::size_t count = 120;
constexpr uint32_t red = 0xff0000ff, green = 0xff00ff00;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

ps5::gpu::SubmissionCapture alternate() {
    auto capture = observed_fixture();
    auto& words = capture.commands.words;
    // Alter the first dispatch payload only. The last target starts blue
    // in both variants, so neither expected result matches a skipped draw.
    const std::array<uint32_t,4> payload{red,red,red,red};
    const auto range = std::ranges::search(words, payload);
    check(!range.empty() && std::ranges::count(words, red) == 4, "unexpected fill fixture");
    std::ranges::fill(range, green);
    return capture;
}

uint64_t footprint() {
    task_vm_info_data_t info{};
    mach_msg_type_number_t size = TASK_VM_INFO_COUNT;
    check(task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &size)
              == KERN_SUCCESS && size >= TASK_VM_INFO_REV1_COUNT, "task footprint unavailable");
    return info.phys_footprint;
}

double micros(Clock::duration value) {
    return std::chrono::duration<double, std::micro>(value).count();
}

struct Frame {
    Ticket ticket{};
    Clock::time_point start{};
    double encode{}, gpu{}, latency{};
    id<MTLTexture> ready = nil;
};

class Run : public std::enable_shared_from_this<Run> {
    // Only this serial queue touches frame state. Even a completion racing
    // submit must queue behind publication of the corresponding ticket.
    dispatch_queue_t queue = dispatch_queue_create("gpu.generated.consumer", DISPATCH_QUEUE_SERIAL);
    std::promise<void> finished;
    id<MTLDevice> device;
    Executor executor;
    const bool verify;
    const ObservedBatch primary{observed_fixture()}, secondary{alternate()};
    std::array<Frame, count> frames{};
    std::size_t submitted{}, retired{};
    Clock::time_point start{}, blocked{};
    Clock::duration stalls{};
    uint64_t initial_bytes{}, peak_bytes{}, cold_retained{};
    std::vector<uint32_t> pixels;

    void pump() {
        auto self = shared_from_this();
        auto callback = ^(Ticket ticket, id<MTLTexture> texture, double seconds, NSError* error) {
            const auto arrival = Clock::now();
            dispatch_async(self->queue, ^{
                @autoreleasepool {
                    self->deliver(ticket, texture, seconds, error, arrival);
                }
            });
        };
        while (submitted < count) {
            auto& frame = frames[submitted];
            const auto& batch = submitted % 2 ? secondary : primary;
            frame.start = Clock::now();
            const auto request = executor.submit(submitted + 1, batch, callback);
            const auto end = Clock::now();
            if (request.status == Admission::busy) {
                blocked = end;
                return; // Only an in-order consumer release restarts the pump.
            }
            check(request.status == Admission::accepted && request.ticket.sequence == submitted + 1,
                  "unexpected admission");
            frame.ticket = request.ticket;
            frame.encode = micros(end - frame.start);
            if (++submitted == executor.capacity()) {
                cold_retained = executor.stats().retained_bytes;
                peak_bytes = std::max(peak_bytes, footprint());
            }
        }
    }

    void consume(Frame& frame) {
        if (verify) {
            [frame.ready getBytes:pixels.data() bytesPerRow:320 * 4
                       fromRegion:MTLRegionMake2D(0,0,320,180) mipmapLevel:0];
            const auto expected = retired % 2 ? green : red;
            for (uint32_t pixel : pixels) check(pixel == expected, "pixel mismatch");
        }
        frame.ready = nil;
        check(executor.retire(frame.ticket), "retirement failed");
        ++retired;
        if (blocked != Clock::time_point{}) {
            stalls += Clock::now() - blocked;
            blocked = {};
        }
        if (retired % 10 == 0) peak_bytes = std::max(peak_bytes, footprint());
    }

    void fail() {
        executor.stop();
        finished.set_exception(std::current_exception());
    }

    void deliver(Ticket ticket, id<MTLTexture> texture, double seconds, NSError* error,
                 Clock::time_point arrival) {
        if (executor.stopped()) return;
        try {
            check(ticket.sequence > retired && ticket.sequence <= submitted, "unexpected sequence");
            auto& frame = frames[ticket.sequence - 1];
            check(frame.ticket == ticket && !frame.ready, "duplicate or stale callback");
            check(!error && texture.device == device && texture.width == 320 && texture.height == 180 &&
                  texture.pixelFormat == MTLPixelFormatRGBA8Unorm, "invalid GPU output");
            check(std::isfinite(seconds) && seconds >= 0, "invalid GPU timing");
            frame.gpu = seconds * 1e6;
            frame.latency = micros(arrival - frame.start);
            frame.ready = texture;
            if (!frames[retired].ready) return;
            while (retired < submitted && frames[retired].ready) consume(frames[retired]);
            if (retired < count) {
                pump();
                return;
            }
            const double elapsed = micros(Clock::now() - start);
            executor.stop();
            report(elapsed);
            finished.set_value();
        } catch (...) {
            fail();
        }
    }

    void timing(const char* label, double Frame::*field) const {
        // Nearest-rank percentiles. Each slot's first use compiles its own
        // programs. Exclude all those submissions from warm distributions.
        const auto cold = executor.capacity();
        std::vector<double> warm;
        for (std::size_t i = cold; i < count; ++i) {
            const double value = frames[i].*field;
            if (field != &Frame::gpu || value > 0) warm.push_back(value);
        }
        std::ranges::sort(warm);
        std::cout << " cold_" << label << "_us=";
        if (field == &Frame::gpu && !frames.front().gpu) std::cout << "NA";
        else std::cout << frames.front().*field;
        for (auto p : {50, 95}) {
            std::cout << " warm_" << label << "_p" << p << "_us=";
            if (warm.empty()) std::cout << "NA";
            else std::cout << warm[(warm.size() * p + 99) / 100 - 1];
        }
    }

    void report(double elapsed) const {
        const auto slots = executor.capacity();
        const auto warm = count - slots;
        const auto c = executor.stats();
        check(!executor.occupancy() && executor.peak() == slots && executor.stalls(),
              "unexpected slot pressure");
        check(c.textures == 4 * slots && c.buffers == 4 * slots && c.translations == 2 * slots &&
              c.render_pipelines == 3 * slots && c.compute_pipelines == slots &&
              cold_retained && c.retained_bytes == cold_retained, "cache growth after warmup");
        check(c.texture_hits == 4 * warm && c.buffer_hits == 4 * warm && c.shader_hits == 2 * warm &&
              c.render_hits == 3 * warm && c.compute_hits == 4 * count - slots, "unexpected cache hits");
        std::cout << std::fixed << std::setprecision(2) << "source=generated frames=" << retired
                  << " mode=" << (verify ? "verify" : "readback_free")
                  << " slots=" << slots << " peak=" << executor.peak()
                  << " stalls=" << executor.stalls() << " stall_us=" << micros(stalls)
                  << " total_us=" << elapsed << " warm_frames=" << warm;
        timing("encode", &Frame::encode);
        timing("gpu", &Frame::gpu);
        timing("submit_to_callback", &Frame::latency);
        std::cout << " gpu_times_missing=" << std::ranges::count(frames, 0., &Frame::gpu)
                  << " textures=" << c.textures << " buffers=" << c.buffers
                  << " translations=" << c.translations << " render_pipelines=" << c.render_pipelines
                  << " compute_pipelines=" << c.compute_pipelines << " texture_hits=" << c.texture_hits
                  << " buffer_hits=" << c.buffer_hits << " shader_hits=" << c.shader_hits
                  << " render_hits=" << c.render_hits << " compute_hits=" << c.compute_hits
                  << " retained_bytes=" << c.retained_bytes << " initial_phys_footprint=" << initial_bytes
                  << " sampled_peak_phys_footprint=" << peak_bytes << '\n';
    }

public:
    Run(id<MTLDevice> gpu, std::size_t slots, bool readback)
        : device(gpu), executor(gpu, 1, slots), verify(readback), pixels(verify ? 320 * 180 : 0) {}

    void run() {
        auto future = finished.get_future();
        auto self = shared_from_this();
        dispatch_async(queue, ^{
            @autoreleasepool {
                try {
                    self->initial_bytes = self->peak_bytes = footprint();
                    self->start = Clock::now();
                    self->pump();
                } catch (...) {
                    self->fail();
                }
            }
        });
        // A single deadline covers the entire run. Queued callbacks own
        // their state even if the invoking thread leaves on timeout.
        if (future.wait_for(std::chrono::seconds(20)) != std::future_status::ready) {
            dispatch_async(queue, ^{ self->executor.stop(); });
            throw std::runtime_error("generated run timed out");
        }
        future.get();
    }
};
}

int main(int argc, char** argv) try {
    std::size_t slots = 0;
    bool verify = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--verify" && !verify) verify = true;
        else if (arg == "--slots" && !slots && i + 1 < argc) {
            const std::string_view value(argv[++i]);
            if (value == "1" || value == "2" || value == "3") slots = value[0] - '0';
            else return 2;
        } else {
            std::cerr << "usage: gpu_continuous [--slots 1|2|3] [--verify]\n";
            return 2;
        }
    }
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        std::make_shared<Run>(device, slots ? slots : 2, verify)->run();
    }
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
