#pragma once

#include "scoped_chain.hpp"

namespace {
void test_scoped_rewind_limits() {
    using namespace runtime::live_profile;
    constexpr uint64_t page = 0x4000, slot = 0x100000, base = 0x9000000000;
    constexpr size_t bytes = 17 * page;
    constexpr uint64_t descriptor = base + bytes - 16;
    auto engine = cpu::unicorn();
    engine->map(slot, page, 6);
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(base));
    services::ScopedMap mappings;
    auto all = [](auto, auto) { return true; };
    check(!mappings.map(*engine, {.rdi=slot, .rsi=bytes, .rdx=0x32, .rcx=0x10}, all, all));

    auto snapshot = [&] {
        std::vector<uint8_t> data(bytes);
        engine->read(base, data);
        return data;
    };
    auto store = [&](uint64_t at, const std::vector<uint32_t>& words) {
        engine->write(at, {reinterpret_cast<const uint8_t*>(words.data()), words.size()*4});
    };
    auto jump = [](uint64_t at, uint32_t count) {
        return std::vector<uint32_t>{0xc0023f00, uint32_t(at), uint32_t(at >> 32), 0x2f300000 | count};
    };

    // A root with two NOPs, then six-word REWIND relays. Each release
    // consumes the previous jump and two more words, retaining its own
    // four-word jump as the first parent of the new resolution.
    auto run = [&](size_t relays, size_t final_parents, uint32_t terminal_words,
                   std::string_view rejection = {}, bool overlap = false) {
        auto root = jump(base + 24, 6);
        root.insert(root.begin(), 2, 0xffff1000);
        store(base, root);
        for (size_t i = 1; i <= relays; ++i)
            store(base + 24*i, {0xc0005900, 0, 0xc0023f00, 0, 0, 0x2f300000});
        gpu::SubmissionCapture capture{gpu::Origin::live, 1, 1, 0x100, {base, root}};
        auto chain = resolve_scoped_chain(*engine, mappings, capture, descriptor);
        auto resume = [&] { return resume_scoped_chain(*engine, mappings, chain, capture, descriptor); };
        auto reject = [&](std::string_view reason) {
            const auto before = capture;
            const auto memory = snapshot();
            try { resume(); }
            catch (const std::runtime_error& error) {
                if (reason != error.what()) throw;
                check(capture == before && snapshot() == memory);
                return;
            }
            throw std::runtime_error("expected " + std::string(reason));
        };
        for (size_t i = 1; i <= relays; ++i) {
            check(chain.rewind == base + 24*i && chain.parents.size() == 1 &&
                  chain.consumed.size() == 2*(i-1));
            if (i == relays) break;
            store(chain.rewind + 8, jump(chain.rewind + 24, 6));
            store(chain.rewind + 4, {0x80000000});
            chain = resume();
        }

        const auto first = chain.rewind + 8;
        // The second NOP is a valid terminal inside the long-consumed root.
        const auto target = overlap ? base + 4 : first + 16*final_parents;
        const std::vector<uint32_t> terminal(terminal_words, 0xffff1000);
        if (!overlap) store(target, terminal);
        for (size_t i = 0; i < final_parents; ++i) {
            const auto at = first + 16*i;
            store(at, i+1 == final_parents ? jump(target, terminal_words) : jump(at + 16, 4));
        }
        reject("scoped_rewind_pending");
        store(chain.rewind + 4, {0x80000000});
        check(scoped_rewind_ready(*engine, mappings, chain, capture));
        if (!rejection.empty()) return reject(rejection);

        const auto next = resume();
        check(next.continuation && !next.rewind && capture.commands == gpu::WordBuffer{target, terminal});
        check(next.consumed.size() == 2*relays && next.parents.size() == final_parents);
        uint64_t cursor = base;
        for (const auto& range : next.consumed) {
            check(range.address == cursor);
            cursor += range.bytes;
        }
        check(cursor == first);
        for (const auto& parent : next.parents) {
            check(parent.address == cursor && parent.words.size() == 4);
            cursor += 16;
        }
        check(cursor == target);
    };

    // 30 consumed ranges plus two or three parents. Local depth never exceeds three.
    run(15, 2, 1);
    run(15, 3, 1, "scoped_rewind_limit");
    // Six root words and two six-word relays include the final jump.
    static_assert(gpu::max_submission_words == 65536);
    run(2, 1, 65536 - 18);
    run(2, 1, 65537 - 18, "scoped_rewind_limit");
    run(2, 1, 1, "invalid_scoped_rewind", true);
}
}
