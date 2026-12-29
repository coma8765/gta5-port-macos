#include "cold_recipe_session.hpp"
#include "cold_compiler.hpp"
#include "cold_trace.hpp"
#include "fex_memory.hpp"
#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace ps5::cpu::cold::cache {
namespace {
using Clock = std::chrono::steady_clock;
}

void Session::select(Compiler& compiler, FexMemory& memory, uint64_t pc) {
    input.status = Status::image;
    memory.executable_regions([&](uint64_t base, std::span<const uint8_t> rx) {
        if (pc < base || pc - base >= rx.size() || !arm_native::valid_text_range(base, rx.size()) ||
            !memory.immutable(base, rx.size())) return;
        std::array<uint8_t, 32> digest{};
        CC_SHA256(rx.data(), static_cast<CC_LONG>(rx.size()), digest.data());
        key.descriptor = arm_native::owner_descriptor(arm_native::ProgramDescriptor::version,
            arm_native::ProgramDescriptor::compiler, base, rx.size(), digest);
        key.options = 3; // linked baseline and register-loop optimizer enabled
        input = load(key, rx);
        if (input.lease)
            for (const auto& recipe : input.lease->recipes)
                compiler.hint_register_loop(base + recipe.offset, recipe.size, memory.text_epoch());
    });
}

void Session::prepare(Compiler& compiler, FexMemory& memory, uint64_t pc) noexcept {
    if (started) return;
    started = true;
    if (!enabled()) return;
    const auto begin = Clock::now();
    const auto trace = trace_now();
    try {
        select(compiler, memory, pc);
    } catch (...) {
        input.status = Status::io;
    }
    input.report();
    trace_interval("lookup", trace, trace_now());
    preparation_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count();
}

void Session::publish(std::unique_ptr<Compiler>& compiler, FexMemory& memory) {
    const auto& image = key.descriptor.image;
    auto completed = compiler->completed_register_loops(memory.text_epoch());
    // Join the optional compiler worker before releasing the input lease.
    compiler.reset();
    std::vector<Recipe> ready;
    bool changed = false;
    for (const auto& [pc, size] : completed) {
        if (pc < image.base || pc - image.base >= image.size || size > image.size - (pc - image.base))
            continue;
        Recipe recipe{static_cast<uint32_t>(pc - image.base), size};
        if (!changed && input.lease) {
            const auto& old = input.lease->recipes;
            auto it = std::ranges::lower_bound(old, recipe.offset, {}, &Recipe::offset);
            changed = it == old.end() || it->offset != recipe.offset || it->size != recipe.size;
        } else changed = true;
        ready.push_back(recipe);
        if (ready.size() == max_recipes) break;
    }
    input.lease.reset();
    if (!changed || !memory.immutable(image.base, image.size)) return;
    // Reacquire the actual RX bytes. The store independently hashes them,
    // so a remap cannot save a new program under the old identity.
    output = store(key, {memory.text(image.base), image.size}, ready);
    output.report();
}

void Session::finish(std::unique_ptr<Compiler>& compiler, FexMemory& memory) noexcept {
    if (!started || !compiler || (!key.descriptor.image.size && !std::getenv("PS5_ARM_CACHE_ROOT"))) return;
    hinted = compiler->promotions().hinted;
    if (key.descriptor.image.size) {
        try {
            publish(compiler, memory);
        } catch (...) {
            compiler.reset();
            input.lease.reset();
            output.status = Status::io;
            output.writing = true;
            output.report();
        }
    }
    std::fprintf(stderr, "ARM_RECIPE_SESSION reads=%u writes=%u offered=%u hinted=%llu prepare_ns=%llu\n",
                 input.reads, output.writes, input.records, hinted, preparation_ns);
}
}
