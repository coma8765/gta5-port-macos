#include "mixed.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

using namespace ps5::gpu;
using Clock = std::chrono::steady_clock;

static SubmissionCapture fixture() {
    SubmissionCapture c{Origin::generated, 1, 1, 0x40};
    c.commands = {0x100, {
        0xc0067600, 14, 0x3000, 0, 0x4000, 0, 0x5000, 0,
        0xc0031500, 4, 1, 1, 0x41,
        0xc0057600, 0, 0xff3c2814, 1, 0x5000, 0, 1,
        0xc0067600, 8, 0x1000, 0, 0x2000, 0, 0x6000, 0,
        0xc0012d00, 3, 2}};
    c.vertex = {0x1000, {0x01030000, 0x01030100, 0x01030001}};
    c.fragment = {0x2000, {0x7e0002ff, 0x3f000000, 0x020f0100}};
    c.resources = {
        {0x3000, {0xff,2,0,0x7e, 0xff,0,0,0, 1,0,0,5}},
        {0x4000, {35,40,60,128, 235,240,60,128, 235,40,220,128, 0,255,255,255}},
        {0x5000, std::vector<uint8_t>(16, 0xab)},
        {0x6000, std::vector<uint8_t>(4096, 0xcd)}};
    return c;
}

static void rejects(auto operation, std::string_view reason) {
    try {
        operation();
    } catch (const Error& e) {
        if (e.reason == reason) return;
        throw;
    }
    throw std::runtime_error("unexpected queue acceptance");
}

// Preserve the original intermediate CPU readback as a pixel oracle.
static int reference(ComputeRenderer& compute, MetalRenderer& graphics,
                     const SubmissionCapture& capture, Readback& output) {
    auto work = decode_mixed(capture);
    std::array<Word, 4> texels;
    if (int rc = compute.run(work.code, work.source, texels)) return rc;
    work.triangle.texture = std::bit_cast<decltype(work.triangle.texture)>(texels);
    Readback clear;
    return graphics.render(work.triangle, work.pair, clear, output);
}

static int benchmark(const SubmissionCapture& capture, const Readback& expected) {
    auto measure = [&](std::string_view name, auto render) {
        std::vector<double> host, gpu;
        for (unsigned i = 0; i < 105; ++i) {
            Readback output{};
            double gpu_ms = 0;
            const auto start = Clock::now();
            if (int rc = render(output, gpu_ms)) return rc;
            const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now()-start);
            if (output != expected) throw std::runtime_error("benchmark pixels changed");
            if (i >= 5) {
                host.push_back(elapsed.count());
                gpu.push_back(gpu_ms);
            }
        }
        std::ranges::sort(host);
        std::ranges::sort(gpu);
        std::cout << name << " n=100 host_p50_ms=" << host[49] << " host_p95_ms=" << host[94];
        if (gpu[49] > 0)
            std::cout << " gpu_p50_ms=" << gpu[49] << " gpu_p95_ms=" << gpu[94];
        std::cout << '\n';
        return 0;
    };
    ComputeRenderer compute;
    MetalRenderer graphics;
    if (int rc = measure("cpu_transfer_fresh", [&](Readback& output, double&) {
        ComputeRenderer fresh_compute;
        MetalRenderer fresh_graphics;
        return reference(fresh_compute, fresh_graphics, capture, output);
    })) return rc;
    if (int rc = measure("cpu_transfer_reuse", [&](Readback& output, double&) {
        return reference(compute, graphics, capture, output);
    })) return rc;
    if (int rc = measure("native_fresh", [&](Readback& output, double&) {
        return render_mixed(capture, output);
    })) return rc;
    MixedRenderer session;
    return measure("native_reuse", [&](Readback& output, double& gpu) {
        if (int rc = session.submit(capture)) return rc;
        return session.finish(output, &gpu);
    });
}

int main(int argc, char** argv) try {
    auto a = fixture(), b = a;
    b.resources[1].bytes[0] = 155;
    MixedRenderer session;
    Readback first{}, second{};
    if (int rc = session.submit(a)) return rc;
    if (int rc = session.submit(b)) return rc;
    rejects([&] { session.submit(a); }, "mixed_queue_full");
    b.resources.clear();
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (!session.ready()) {
        if (Clock::now() >= deadline) throw std::runtime_error("GPU completion timeout");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (int rc = session.finish(first)) return rc;
    if (int rc = session.finish(second)) return rc;
    if (first[0] != 65 || second[0] != 35 || session.ready())
        throw std::runtime_error("stale input or wrong retirement order");
    if (session.compilations() != 1 || session.pipelines() != 1)
        throw std::runtime_error("lost session pipelines");
    rejects([&] { session.finish(second); }, "mixed_queue_empty");

    ComputeRenderer compute;
    MetalRenderer graphics;
    Readback expected{};
    if (int rc = reference(compute, graphics, a, expected)) return rc;
    if (first != expected) throw std::runtime_error("native output differs from CPU transfer");
    if (argc == 2 && std::string_view(argv[1]) == "--benchmark") return benchmark(a, first);

    auto changed = a;
    changed.resources[0].bytes[4] = 0;
    changed.vertex.words = {0x01030101, 0x01030001, 0x01030100};
    changed.fragment.words[2] = 0x040f0100;
    if (int rc = reference(compute, graphics, changed, expected)) return rc;
    if (int rc = session.submit(changed)) return rc;
    changed.resources[0].bytes[8] = 0;
    rejects([&] { session.submit(changed); }, "unsupported_compute_store");
    if (int rc = session.submit(a)) return rc;
    if (int rc = session.finish(second)) return rc;
    if (second == first || second != expected) throw std::runtime_error("stale shader variant");
    if (int rc = session.finish(second)) return rc;
    if (second != first || session.compilations() != 2 || session.pipelines() != 2)
        throw std::runtime_error("A/B/A pipeline reuse failed");

    // Destruction drains both slots. Reusing the same guest queue and
    // sequence in a fresh renderer cannot inherit either completion.
    {
        MixedRenderer abandoned;
        if (int rc = abandoned.submit(a)) return rc;
        if (int rc = abandoned.submit(a)) return rc;
    }
    MixedRenderer fresh;
    rejects([&] { fresh.finish(second); }, "mixed_queue_empty");
    if (fresh.ready() || second != first) throw std::runtime_error("stale completion");
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << " offset=" << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
