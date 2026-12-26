#include "scoped_volume_plan.hpp"
#include "scoped_pending_compute.hpp"
#include <cstdlib>
#include <string>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
using gpu::Address;
using gpu::SyncStep;
using gpu::Word;
constexpr Address labels = 0x123400010000ull;
constexpr uint64_t reference = 0xaabbccdd11223344ull;

void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("scoped volume plan at " + std::to_string(line));
}

gpu::SubmissionCapture fixture() {
    gpu::SubmissionCapture capture{};
    capture.origin = gpu::Origin::live;
    capture.queue_id = compute_begin + 1;
    capture.sequence = 2;
    capture.submit_pc = 0x400000;
    capture.commands.address = 0x800000;
    auto& w = capture.commands.words;
    auto append = [&](std::initializer_list<Word> words) { w.insert(w.end(), words); };
    auto release = [&](unsigned i, bool timestamp, uint64_t value = 0) {
        const auto address = labels + i * 8;
        append({0xc0064900, 0x06000528, timestamp ? 0x60000000u : 0x40000000u,
                Word(address), Word(address >> 32), Word(value), Word(value >> 32), 0});
    };
    release(0, true);
    release(1, true);
    constexpr auto wait = labels + 16;
    append({0xc0027900, 0x342, 0xc8020000u | Word(wait >> 32), Word(wait),
            0xc0079300, 0x13, Word(wait), Word(wait >> 32), Word(reference),
            Word(reference >> 32), UINT32_MAX, UINT32_MAX, 0x19, 0xc0017900, 0x342, 0xc8000000});
    release(3, true);
    append({0xc0027600, 0x20c, 0x8000, 3,
            0xc0017600, 0x22a, 0xabc, 0xc0017600, 0x22a, 0xdef,
            0xc0027600, 0x212, 0x402c0101, 0x1394, 0xc0017600, 0x228, 0,
            0xc0037600, 0x207, 4, 4, 4, 0xc00a7600, 0x240});
    for (Word i = 0; i < 10; ++i) w.push_back(100 + i);
    append({0xc0031500, 16, 16, 16, 0x41, 0xc0004600, 0x407,
            0xc0065800, 0, 0, 0, 0, 0, 0x19, 0x103e0});
    release(4, false, reference + 1);
    release(5, true);
    release(6, false, reference + 2);
    return capture;
}

void pending_checkpoint() {
    struct File {
        char path[32] = "scoped-volume-XXXXXX";
        File() {
            const int fd = mkstemp(path);
            check(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
        }
        ~File() { std::remove(path); }
    } file;
    ScopedPendingCompute pending{0x700000, fixture()};
    constexpr Address code = (Address{3} << 40) | 0x800000;
    pending.capture.resources = {{code - 0x1000, std::vector<uint8_t>(96, 0x23)},
                                 {code, {0, 0, 0x81, 0xbf}}};
    const auto pc = pending.capture.submit_pc;
    std::array<uint32_t, compute_end> serials{};
    serials[compute_begin] = pending.capture.sequence;
    auto save = [&](const File& out) {
        checkpoint::Archive{}.save(out.path, {}, [&](auto& ar) { pending.checkpoint(ar, pc, serials); });
    };
    ScopedPendingCompute restored{};
    auto load = [&](uint64_t expected_pc) {
        checkpoint::Archive{}.load(file.path, {}, [&](auto& ar) {
            restored.checkpoint(ar, expected_pc, serials);
        });
    };
    auto rejected = [](auto&& action) {
        try { action(); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "checkpoint_invalid_pending_compute");
            return;
        }
        throw std::runtime_error("invalid pending compute accepted");
    };
    save(file);
    rejected([&] { load(pc + 2); });
    ++serials[compute_begin];
    rejected([&] { load(pc); });
    --serials[compute_begin];
    check(!restored.descriptor && restored.capture == gpu::SubmissionCapture{});
    load(pc);
    check(restored.descriptor == pending.descriptor && restored.capture == pending.capture);

    serials[0] = 3;
    check(scoped_queue_totals(serials, 3, 1, true));
    check(scoped_queue_totals(serials, 4, 1, false));
    check(!scoped_queue_totals(serials, 4, 1, true));
    check(!scoped_queue_totals(serials, 3, 1, false));
    check(!scoped_queue_totals(serials, UINT64_MAX, 1, true));
    check(!scoped_queue_totals(serials, 1, 4, false));
    pending.capture.fragment = {0x900000, {1}};
    File extra;
    rejected([&] { save(extra); });
    pending.capture.fragment = {};
    pending.capture.commands.words[21] ^= 1; // Corrupt the wait comparison.
    File invalid;
    rejected([&] { save(invalid); });
}

void ordered_plan() {
    auto capture = fixture();
    const auto before = capture;
    check(matches_scoped_volume(capture));
    const auto [grid, effects] = plan_scoped_volume(capture);
    check(before == capture);
    check(grid.offset == 74 && grid.x == 16 && grid.y == 16 && grid.z == 16 && grid.control == 0x41);
    auto reg = [&](Word index) { return gpu::register_value(grid.registers, 0x2c00 + index); };
    check(reg(0x20c) == 0x8000 && reg(0x20d) == 3 && reg(0x22a) == 0xdef);
    check(reg(0x228) == 0 && reg(0x207) == 4 && reg(0x208) == 4 && reg(0x209) == 4);
    for (Word i = 0; i < 10; ++i) check(reg(0x240 + i) == 100 + i);
    check(!reg(0x24a));
    constexpr size_t offsets[] = {0, 8, 16, 32, 79, 81, 89, 97, 105};
    check(effects.size() == std::size(offsets));
    for (size_t i = 0; i < effects.size(); ++i) {
        const auto& s = effects[i];
        check(s.offset == offsets[i] && !s.interrupt);
        if (i == 4 || i == 5) {
            check(s.kind == (i == 4 ? SyncStep::event : SyncStep::acquire));
            check(!s.address && s.length == (i == 4 ? 2u : 8u) && s.value == (i == 4 ? 0x407u : 0x103e0u));
            continue;
        }
        check(s.address == labels + 8 * (i < 4 ? i : i - 2) && s.mask == UINT64_MAX);
        if (i == 2) {
            check(s.kind == SyncStep::wait && s.length == 16 && s.value == reference);
        } else {
            check(s.kind == SyncStep::release && s.length == 8);
            check(s.timestamp == (i != 6 && i != 8));
            check(s.value == (s.timestamp ? 0 : reference + (i == 6 ? 1 : 2)));
        }
    }
}

void reject(const gpu::SubmissionCapture& capture) {
    const auto before = capture;
    check(!matches_scoped_volume(capture));
    try { (void)plan_scoped_volume(capture); }
    catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "invalid_scoped_volume_plan" && capture == before);
        return;
    }
    throw std::runtime_error("invalid volume submission accepted");
}

void prefixed() {
    auto capture = fixture();
    auto& w = capture.commands.words;
    w.insert(w.begin(),{0xc00a7600,0x240,0,1,2,3,4,5,6,7,8,9});
    const auto plan = plan_scoped_volume(capture);
    check(plan.grid.offset == 86 && plan.effects.size() == 9);
    const auto plain = plan_scoped_volume(fixture());
    for (size_t i=0; i<plan.effects.size(); ++i)
        check(plan.effects[i].offset == plain.effects[i].offset + 12);
    for (Word i=0; i<10; ++i)
        check(gpu::register_value(plan.grid.registers,0x2e40+i) == 100+i);
    w[1] = 0x241;
    reject(capture); // Leaves one stale user slot.
    w[1] = 0x240;
    w[0] ^= 0x10000;
    reject(capture);
    w[0] ^= 0x10000;
    w[15] = Word(capture.commands.address+120*4);
    w[16] = 0;
    reject(capture); // Release overlaps the last words of the original stream.
}

void malformed() {
    const auto valid = fixture();
    auto change = [&](auto edit) {
        auto copy = valid;
        edit(copy);
        reject(copy);
    };
    change([](auto& c) { c.origin = gpu::Origin::generated; });
    change([](auto& c) { c.queue_id = compute_begin; });
    change([](auto& c) { c.queue_id = compute_end + 1; });
    change([](auto& c) { c.sequence = 0; });
    change([](auto& c) { c.commands.address = (Address{1} << 48) - 4; });
    change([](auto& c) { c.commands.address = labels + 4; });
    change([](auto& c) { c.commands.words.push_back(0x80000000); });
    for (size_t length = 0; length < valid.commands.words.size(); ++length)
        change([&](auto& c) { c.commands.words.resize(length); });
    // Timestamp payload, mismatched wait tags, non-equality operation,
    // partial masks, shifted register ranges, grid, event and acquire.
    for (size_t index : {0, 1, 2, 3, 5, 7, 16, 17, 18, 19, 20, 21, 22, 23, 26, 27, 28, 29,
                         30, 31, 32, 41, 45, 48, 51, 52, 53, 55, 56, 58, 59, 60, 61, 62, 63,
                         74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 91, 99, 112})
        change([&](auto& c) { c.commands.words[index] ^= 1; });
    change([](auto& c) { c.commands.words[4] = 0x10000; });
    change([](auto& c) { c.commands.words[3] = c.commands.words[22]; });
    change([](auto& c) { c.commands.words[43] = 0x100; });
    change([](auto& c) { c.commands.words[42] = c.commands.words[43] = 0; });
    change([](auto& c) { std::swap(c.commands.words[91], c.commands.words[99]); });
    change([](auto& c) { c.commands.words[107] |= 2u << 24; });
    change([](auto& c) { c.commands.words[108] = c.commands.words[92]; });
}
}

int main() {
    pending_checkpoint();
    ordered_plan();
    prefixed();
    malformed();
}
