// Exercise the real generated entry tables without a JIT or guest assets.
#include "cpu/arm_native.hpp"
#include "cpu/native_threads.hpp"
#include <CommonCrypto/CommonDigest.h>
#include <cstring>
#include <stdexcept>

using namespace ps5::cpu;

namespace {
constexpr uint64_t shared = 0x100fff, other = 0x200000;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Session {
    FexMemory memory;
    arm_native::Dispatcher dispatcher;
    uint8_t* code;
    uint8_t *extra, *tail, *last;

    explicit Session(unsigned permissions = 5, bool split = false, unsigned tail_permissions = 5)
        : code(memory.map(shared - 4095, 8192, permissions) + 4095),
          extra(memory.map(other, split ? 4096 : 12288, 5)),
          tail(split ? memory.map(other + 4096, 8192, tail_permissions) : extra + 4096),
          last(tail + 4096) {}

    void load(uint8_t value, bool third = false) {
        code[0] = 0xb8;
        code[1] = value;
        extra[0] = third ? 0xb8 : 0;
        extra[1] = 33;
        extra[62] = 0xeb; // JMP to the graph root at +64.
        constexpr uint8_t stores[]{0x48,0x89,0x06,0x48,0x89,0x46,0x08,0xeb,0x00,0xff,0xe2};
        std::memcpy(extra + 64, stores, sizeof(stores));
        extra[80] = 0xe8;
        constexpr uint32_t displacement = 8200 - 85;
        std::memcpy(extra + 81, &displacement, sizeof(displacement));
        constexpr uint8_t compare[]{0x8b,0x07,0x89,0x02,0x2b,0x06,0xc3};
        std::memcpy(extra + 128, compare, sizeof(compare));
        std::memcpy(extra + 160, compare, sizeof(compare)); // Identical uncompiled target.
        extra[4094] = 0x90;
        extra[4095] = 0xc5;
        tail[0] = 0xfa;
        tail[1] = 0x2c;
        tail[2] = 0xc1;
        tail[3] = 0xff;
        tail[4] = 0xc8;
        tail[4093] = tail[4094] = 0x90;
        tail[4095] = 0xe8;
        last[0] = 4;
        last[4] = 0x90;
        last[8] = 0xc3;
        memory.bump_text_epoch();
    }

    void run(arm_native::Block block, uint64_t pc, uint64_t expected) {
        const auto start = pc;
        uint64_t regs[16]{};
        uint8_t low[256]{}, high[256]{}, cancel{};
        uint32_t flags = 2, mxcsr = 0x1f80;
        uint16_t dirty{};
        const auto count = dispatcher.execute(block, memory, regs, low, high, mxcsr, dirty,
                                              flags, pc, 8, 0, 0, cancel);
        check(count == (expected ? 1 : 0) && pc == start + 5 * count && regs[0] == expected,
              "unexpected native execution");
    }

    arm_native::Block select(uint64_t pc, uint64_t expected, bool warm) {
        check(dispatcher.validate_generation(memory), "unique program rejected");
        const auto hints = dispatcher.warm_sites();
        check(warm ? hints.size() == 1 && hints.front() == pc : hints.empty(), "wrong warm hints");
        const auto block = dispatcher.lookup(pc);
        check(block && !dispatcher.lookup(pc + 5), "missing entry or unexpected continuation");
        check(!dispatcher.lookup(pc == shared ? other : shared), "foreign entry exposed");
        run(block, pc, expected);
        return block;
    }

    void fallback() {
        check(!dispatcher.validate_generation(memory), "non-unique selection accepted");
        check(!dispatcher.lookup(shared) && !dispatcher.lookup(other), "fallback retained entry");
        check(dispatcher.warm_sites().empty(), "fallback retained warm hints");
    }

    void owner_graph() {
        constexpr uint64_t data = 0x400000;
        auto* end = memory.map(data, 4096, 6) + 4088;
        uint64_t regs[16]{42};
        regs[6] = data + 4088;
        uint8_t low[256]{}, high[256]{}, cancel{};
        uint32_t flags = 2, mxcsr = 0x1f80;
        uint16_t dirty{};
        dispatcher.data_offsets = true;
        auto run = [&](bool owned, uint64_t expected) {
            uint64_t pc = other + 64, saved{};
            std::memset(end, 0, 8);
            const auto count = dispatcher.execute(dispatcher.lookup(pc), memory, regs, low, high,
                mxcsr, dirty, flags, pc, 8, 0, 0, cancel, false, owned);
            std::memcpy(&saved, end, sizeof(saved));
            check(count == expected && pc == other + 64 + expected * 3 &&
                  saved == expected * 42, "wrong owner graph or committed prefix");
        };
        run(true, 0); // Matching ordinary text alone cannot admit the owner.
        check(dispatcher.admit(memory), "graph admission");
        dispatcher.trace_links = true;
        run(false, 0);
        check(!dispatcher.links.regions, "ordinary lookup entered a graph");
        run(true, 1);
        check(dispatcher.links.regions == 1, "owner skipped its graph");
        run(false, 0);

        // A finite direct edge also goes through the public wrapper. Check
        // the exact budget and both guards before either store can execute.
        regs[6] -= 8;
        auto jump = [&](uint64_t budget, uint64_t stop, uint64_t service, bool stores) {
            uint64_t pc = other + 62, saved[2]{};
            std::memset(end - 8, 0, 16);
            const auto count = dispatcher.execute(dispatcher.lookup(pc), memory, regs, low, high,
                mxcsr, dirty, flags, pc, budget, stop, service, cancel);
            std::memcpy(saved, end - 8, sizeof(saved));
            check(count == (stores ? 4u : 1u) && pc == other + (stores ? 73 : 64) &&
                  saved[0] == (stores ? 42u : 0u) && saved[1] == saved[0] &&
                  dispatcher.links.regions == 1, "finite edge bypassed ordinary guards");
        };
        jump(3, 0, 0, false);
        jump(4, other + 67, 0, false);
        jump(4, 0, other + 67, false);
        jump(4, 0, 0, true);
        dispatcher.trace_links = false;
    }

    void page_bridge() {
        using namespace arm_native;
        constexpr auto gap = other + 4095, end = gap + 6;
        check(!dispatcher.lookup(gap) && dispatcher.admit(memory), "bridge admission");
        uint64_t regs[16]{77};
        uint32_t low[64]{}, high[64]{};
        low[4] = 0x3fe00000; // 1.75f in XMM1.
        high[4] = 123;
        uint8_t cancel{};
        uint16_t dirty{};
        uint64_t pc = gap - 1;
        uint32_t flags = 3, mxcsr = 0x1f80;
        check(dispatcher.execute(dispatcher.lookup(pc), memory, regs, low, high, mxcsr,
                                 dirty, flags, pc, 3, end, 0, cancel) == 1 && pc == gap,
              "ordinary dispatch used a bridge");
        unsigned calls{};
        Bank bank{regs, low, high, gap - 1, 3, 999, flags, mxcsr, true, 2};
        auto execute = [&] {
            return dispatcher.run(bank, memory, end, 0, cancel, false, false, &calls,
                                  [](void* opaque, Bank&) {
                                      ++*static_cast<unsigned*>(opaque);
                                      return false;
                                  });
        };
        const auto entries = dispatcher.entries;
        check(execute() == arm_native::Exit::stop && bank.pc == end && !bank.left && !calls &&
              dispatcher.entries == entries + 1 && regs[0] == 0 && bank.flags == 0x47 &&
              bank.dirty == 2 && bank.mxcsr == mxcsr && bank.tls == 999 &&
              low[4] == 0x3fe00000 && high[4] == 123, "bridged state or accounting");
        regs[0] = 77;
        bank.pc = gap;
        bank.left = 1;
        bank.fp_enabled = false;
        check(execute() == arm_native::Exit::unsupported && bank.pc == gap && bank.left == 1 &&
              calls == 1 && regs[0] == 77 && bank.dirty == 2, "declined bridge made progress");
        bank.fp_enabled = true;
        check(execute() == arm_native::Exit::yield && bank.pc == gap + 4 && !bank.left &&
              calls == 1 && regs[0] == 1, "bridge exceeded budget");
        // A single changed byte invalidates the whole RX identity, including
        // the uncompiled gap and either half of a supplemental bridge.
        for (auto* byte : {extra + 2048, extra + 4095, tail + 2}) {
            *byte ^= 1;
            memory.bump_text_epoch();
            check(execute() == arm_native::Exit::invalidated && !dispatcher.validate_generation(memory) &&
                  !dispatcher.lookup(other) && !dispatcher.admit(memory) && execute() == arm_native::Exit::invalidated,
                  "stale program on changed text");
            *byte ^= 1;
            memory.bump_text_epoch();
            check(dispatcher.admit(memory), "restored bridge rejected");
        }
    }

    void call_bridge() {
        using arm_native::Exit;
        constexpr auto prefix = other + 8190, resume = prefix + 6, callee = resume + 4;
        constexpr uint64_t slot = 0x300000;
        auto* stack = memory.map(slot, 4096, 6);
        auto saved = [&] {
            uint64_t value;
            std::memcpy(&value, stack, sizeof(value));
            return value;
        };
        uint64_t regs[16]{};
        regs[4] = slot + 8;
        uint8_t low[256]{}, high[256]{}, cancel{};
        unsigned calls{};
        arm_native::Bank bank{regs, low, high, prefix - 1, 5, 0, 3, 0x1f80, true};
        auto run = [&](uint64_t stop, uint64_t charges) {
            const auto before = dispatcher.charges;
            const auto result = dispatcher.run(bank, memory, stop, 0, cancel, false, false, &calls,
                                               [](void* opaque, arm_native::Bank&) {
                                                   ++*static_cast<unsigned*>(opaque);
                                                   return false;
                                               });
            check(dispatcher.charges == before + charges, "cross-page CALL charges");
            return result;
        };
        const auto entries = dispatcher.entries;
        check(run(resume + 1, 5) == Exit::stop && !bank.left && bank.pc == resume + 1 &&
              regs[4] == slot + 8 && saved() == resume && !calls && dispatcher.entries == entries + 1,
              "cross-page CALL and RET");
        bank.pc = prefix;
        bank.left = 1;
        check(run(0, 0) == Exit::unsupported && calls == 1 && bank.pc == prefix &&
              bank.left == 1 && regs[4] == slot + 8, "short budget entered recovered prefix");
        bank.left = 2;
        check(run(0, 2) == Exit::yield && bank.pc == callee && !bank.left &&
              regs[4] == slot && saved() == resume, "CALL did not stop before RET");
        std::memcpy(stack, &other, sizeof(other));
        bank.left = 2;
        check(run(other + 5, 2) == Exit::stop && !bank.left && regs[0] == 33 &&
              regs[4] == slot + 8 && calls == 1, "RET ignored changed live slot");
        memory.protect(slot, 4096, 4);
        check(dispatcher.current(memory), "text after stack protection");
        bank.pc = prefix;
        bank.left = 2;
        check(run(0, 1) == Exit::unsupported && calls == 2 && bank.pc == prefix + 1 &&
              bank.left == 1 && regs[4] == slot + 8 && saved() == other, "CALL wrote protected stack");
    }
};

// Start at the state left by the checked CALL. The continuation is executable
// but outside the generated entry table, just like the pair trampoline.
void comparator_checks() {
    using namespace arm_native;
    Session session;
    session.load(44, true);
    auto& d = session.dispatcher;
    auto& memory = session.memory;
    constexpr uint64_t data = 0x300000, target = other + 128, link = other + 192;
    auto* bytes = memory.map(data, 4096, 6);
    const uint32_t operands[]{9, 2};
    std::memcpy(bytes, operands, sizeof(operands));
    std::memcpy(bytes + 8, &link, sizeof(link));
    check(d.admit(memory) && d.lookup(target) && !d.lookup(target + 32), "comparison admission");
    d.trace_links = true;
    uint64_t regs[16]{};
    uint8_t lo[256]{}, hi[256]{}, cancel{};
    Bank bank{regs, lo, hi, target, 8, 123, 0x43, 0x1f80, true};
    regs[0] = target;
    regs[2] = data + 16;
    regs[4] = data + 8;
    regs[6] = data + 4;
    regs[7] = data;
    regs[12] = 42;
    auto expected = std::to_array(regs);
    expected[0] = 7;
    expected[4] += 8;
    unsigned fallbacks{};
    auto run = [&](uint64_t stop = link, bool pending = false) {
        return d.run(bank, memory, stop, 0, cancel, pending, false, &fallbacks,
                     [](void* p, Bank&) { ++*static_cast<unsigned*>(p); return false; });
    };
    check(run(target) == arm_native::Exit::stop, "entry stop");
    cancel = 1;
    check(run() == arm_native::Exit::cancelled, "entry cancellation");
    cancel = 0;
    bank.left = 0;
    check(run() == arm_native::Exit::yield, "empty comparison budget");
    bank.left = 8;
    check(run(link, true) == arm_native::Exit::fence && !d.probes && !fallbacks && bank.left == 8 &&
          bank.pc == target && bank.flags == 0x43 && !bytes[16], "comparison crossed boundary");
    check(run() == arm_native::Exit::stop && d.probes == 1 && d.entries == 1 && d.charges == 4 &&
          d.progress.dynamic_misses == 1 && !fallbacks && bank.pc == link && bank.left == 4 &&
          std::ranges::equal(regs, expected) && bank.flags == 2 && bank.tls == 123 &&
          !bank.dirty && !std::memcmp(bytes + 8, &link, sizeof(link)) &&
          !std::memcmp(bytes + 16, operands, sizeof(uint32_t)),
          "unexpected comparison dispatch");

    // Reuse the frame with a different target, then a short budget.
    regs[4] = data + 8;
    bytes[16] = 0;
    bank.pc = regs[0] = target + 32;
    check(run() == arm_native::Exit::unsupported && fallbacks == 1 && d.progress.missing == 1 &&
          bank.pc == target + 32 && bank.left == 4 && !bytes[16], "target miss consumed work");
    bank.pc = regs[0] = target;
    bank.left = 1;
    check(run() == arm_native::Exit::unsupported && fallbacks == 2 && bank.left == 1 &&
          bank.pc == target && !bytes[16], "short comparison partially committed");

    // A failed rhs load after the write must offer exactly that instruction
    // to checked execution. A later epoch change must not replay the prefix.
    regs[6] = data + 4096;
    bank.left = 8;
    check(run() == arm_native::Exit::unsupported && fallbacks == 3 && bank.left == 6 &&
          bank.pc == target + 4 && regs[0] == 9 && regs[4] == data + 8 &&
          bytes[16] == 9 && d.charges == 6, "lost committed comparison prefix");
    bytes[16] = 42;
    memory.bump_text_epoch();
    check(run() == arm_native::Exit::invalidated && bank.pc == target + 4 && bank.left == 6 &&
          fallbacks == 3 && bytes[16] == 42, "invalidated comparison replayed");
}

void library_checks() {
    using namespace arm_native;
    Session session(5, true);
    session.load(44, true);
    auto& memory = session.memory;
    auto image = [&](uint64_t base, uint32_t size) {
        Image result{base, size};
        CC_SHA256(memory.text(base), size, result.sha256.data());
        return result;
    };
    auto owner = Dispatcher::linked_programs().back();
    owner.descriptor.image = image(other, 4096);
    const Image library = image(other + 4099, 8201 - 4099);
    owner.libraries = {&library, 1};
    // The optional page bridges include a span crossing the gap between
    // allocations. Its bytes match but no one image owns that instruction.
    auto admitted = [&](Program p) {
        return Dispatcher(std::make_shared<Program>(p)).admit(memory);
    };
    check(!admitted(owner), "cross-image bridge admitted");
    owner.bridges = {};
    owner.bridge_text = {};
    Dispatcher d(std::make_shared<Program>(owner));
    constexpr uint64_t stack = 0x300000;
    memory.map(stack, 4096, 6);
    check(d.admit(memory), "disjoint owner images rejected");
    Dispatcher::ImageWatch watch;
    watch.observe(memory);
    const auto initial = d.validations;
    memory.protect(stack, 4096, 4);
    check(d.current(memory, watch) && d.validations == initial, "unrelated data reread the image");
    check(!memory.lookup(stack, 1, 2), "write access survived protection");
    memory.protect(stack, 4096, 6);
    memory.protect(stack, 4096, 4);
    memory.protect(stack, 4096, 6);
    check(d.current(memory, watch) && d.validations == initial, "batched data changes reread the image");
    for (unsigned i = 0; i <= watch.changes->ring.size(); ++i)
        memory.protect(stack, 4096, 6);
    check(d.current(memory, watch) && d.validations == initial+1, "lost history reused admission");
    memory.unmap_data(stack, 4096, [] {});
    memory.map(stack, 4096, 6);
    check(d.current(memory, watch) && d.validations == initial+2, "unmap skipped validation");
    memory.bump_text_epoch(cold::Mutation::protect, other + 4100, 1);
    check(d.current(memory, watch) && d.validations == initial+3, "overlapping event reused admission");

    uint64_t regs[16]{};
    regs[4] = stack + 8;
    uint8_t lo[256]{}, hi[256]{}, cancel{};
    Bank bank{regs, lo, hi, other + 80, 2, 0, 2, 0x1f80, true};
    check(d.run(bank, memory, other + 85, 0, cancel, false, false, nullptr,
                [](void*, Bank&) { return false; }) == arm_native::Exit::stop &&
          !bank.left && regs[4] == stack + 8, "library CALL and RET");

    // Repeat the same CALL after revoking its previously writable stack.
    const auto validated = d.validations;
    memory.protect(stack, 4096, 4);
    check(d.current(memory, watch) && d.validations == validated, "stack change reread text");
    bank.pc = other + 80;
    bank.left = 2;
    check(d.run(bank, memory, other + 85, 0, cancel, false, false, nullptr,
                [](void*, Bank&) { return false; }) == arm_native::Exit::unsupported &&
          bank.pc == other + 80 && bank.left == 2 && regs[4] == stack + 8,
          "renewed owner kept a stale stack write grant");

    for (auto byte : {session.extra + 512, session.tail + 512}) {
        *byte ^= 1;
        memory.bump_text_epoch();
        memory.protect(stack, 4096, 6);
        check(!d.current(memory, watch) && !d.lookup(other) && !d.lookup(other + 8200),
              "changed image gap retained owner");
        *byte ^= 1;
        memory.bump_text_epoch();
        check(d.current(memory, watch), "restored owner images rejected");
    }
    // A checked-only library has no entries or compiled spans, but its entire
    // immutable image must still be revalidated on a mapping change.
    constexpr uint64_t checked_base = 0x400000;
    auto* checked = memory.map(checked_base, 4096, 5);
    checked[0] = 0x0f;
    checked[1] = 0x0b;
    const Image images[]{library, image(checked_base, 2)};
    auto mixed = owner;
    mixed.libraries = images;
    using Kind = Callback::Kind;
    const auto pc = mixed.code.front().pc;
    const auto offset = static_cast<uint32_t>(pc - other);
    Callback records[]{{offset, 0, 0, Kind::bsearch, 2}, {offset, 0, 0, Kind::qsort, 2},
                       {0, Callback::no_entry, 2, Kind::atexit, 0}};
    mixed.callbacks = records;
    check(mixed.compatible(), "typed and checked-only callbacks");
    const auto first = records[0];
    auto reject = [&](Callback bad) {
        records[0] = bad;
        check(!mixed.compatible(), "invalid callback accepted");
        records[0] = first;
    };
    reject(records[1]); // Duplicate key.
    reject({offset, 0, 0, Kind::thread_create, 0}); // Out of order.
    reject({offset, 0, 0, Kind(255), 0});
    reject({offset, 0, 0, Kind::atexit, 4});
    reject({offset, 0, 0, Kind::bsearch, 3});
    reject({offset, 1, 0, Kind::bsearch, 4});
    reject({offset, UINT32_MAX-1, 0, Kind::bsearch, 4});
    records[2].image = 3;
    check(!mixed.compatible(), "unknown callback image");
    records[2].image = 2;
    records[2].offset = 2;
    check(!mixed.compatible(), "callback beyond image");
    records[2].offset = 0;
    Dispatcher fallback(std::make_shared<Program>(mixed));
    using Status = CallbackProof::Status;
    const CallbackTarget search{other, 4096, pc, Kind::bsearch};
    const CallbackTarget sort{other, 4096, pc, Kind::qsort};
    check(fallback.callback(memory, sort).status == Status::no_owner, "unadmitted proof");
    check(fallback.admit(memory) && !fallback.lookup(checked_base), "checked-only library");
    check(fallback.callback(memory, sort).unsigned_key == 2, "missing admitted proof");
    check(fallback.callback(memory, search).unsigned_key == 2 &&
          fallback.callback(memory, {other, 4096, pc+1, Kind::bsearch}).status == Status::absent &&
          fallback.callback(memory, {other, 4095, pc, Kind::bsearch}).status == Status::wrong_image &&
          fallback.callback(memory, {checked_base, 2, checked_base, Kind::bsearch}).status == Status::wrong_abi,
          "bsearch proof mismatch");
    check(fallback.callback(memory, {other, 4096, pc+1, Kind::qsort}).status == Status::absent,
          "changed argument retained proof");
    // The same compiled entry can have multiple signatures. A matching
    // lifecycle descriptor still grants no comparison, even next to a proof.
    for (auto kind : {Kind::atexit, Kind::cxa_atexit, Kind::posix_thread_create, Kind::thread_create}) {
        const CallbackTarget lifecycle{other, 4096, pc, kind};
        auto refused = fallback.callback(memory, lifecycle);
        check(refused.status == Status::wrong_abi && !refused.unsigned_key, "wrong callback ABI");
        Callback aliases[]{records[1], {offset, 0, 0, kind, 0}};
        if (kind < Kind::qsort) std::swap(aliases[0], aliases[1]);
        auto program = mixed;
        program.callbacks = aliases;
        Dispatcher typed(std::make_shared<Program>(program));
        check(typed.admit(memory) && typed.lookup(pc) && typed.callback(memory, sort).unsigned_key == 2,
              "missing shared compiled target");
        refused = typed.callback(memory, lifecycle);
        check(refused.status == Status::unsupported && !refused.unsigned_key,
              "compiled lifecycle entry inherited adjacent proof");
        refused = typed.callback(memory, search);
        check(refused.status == Status::wrong_abi && !refused.unsigned_key, "unregistered comparator ABI");
    }
    check(fallback.callback(memory, {other, 4095, pc, Kind::qsort}).status == Status::wrong_image &&
          fallback.callback(memory, {other, 4096, checked_base, Kind::qsort}).status == Status::wrong_image,
          "foreign image retained proof");
    check(fallback.callback(memory, {checked_base, 2, checked_base, Kind::atexit}).status == Status::unsupported,
          "unproved library callback");
    // A fresh session at the same PC, with identical image bytes and no
    // descriptors, cannot inherit the preceding session's decision.
    Dispatcher fresh(std::make_shared<Program>(owner));
    check(fresh.admit(memory) && fresh.callback(memory, sort).status == Status::absent &&
          fallback.callback(memory, sort).unsigned_key == 2, "proof crossed sessions");
    auto remap = [&](unsigned flags) {
        std::array<uint8_t,4096> saved{};
        std::memcpy(saved.data(), session.extra, saved.size());
        memory.unmap_module_segment(other, saved.size(), [] {});
        session.extra = memory.map(other, saved.size(), flags);
        std::memcpy(session.extra, saved.data(), saved.size());
    };
    remap(1);
    check(fallback.callback(memory, search).status == Status::stale, "stale bsearch proof");
    check(fallback.callback(memory, sort).status == Status::stale && fallback.current(memory) &&
          fallback.callback(memory, sort).unsigned_key == 2, "execute-only readmission");
    remap(6);
    check(fallback.callback(memory, sort).status == Status::stale && !fallback.current(memory) &&
          !fallback.callback(memory, sort).unsigned_key, "writable proof");
    remap(5);
    check(fallback.current(memory), "restore callback image");
    watch.observe(memory);
    checked[1] ^= 1;
    memory.bump_text_epoch();
    memory.protect(stack, 4096, 4);
    check(!fallback.callback(memory, sort).unsigned_key && !fallback.current(memory, watch) &&
          !fallback.callback(memory, sort).unsigned_key, "changed checked-only library admitted");

    auto candidate = owner;
    const Image whole = Dispatcher::linked_programs().back().descriptor.image;
    candidate.descriptor.image = image(shared, 5);
    candidate.libraries = {&whole, 1};
    check(!admitted(candidate), "library assembled from split allocations");
    candidate = owner;
    std::array<Image, 128> excess{};
    for (size_t i = 0; i < excess.size(); ++i) excess[i] = {other + 8192 + i, 1};
    candidate.libraries = excess;
    check(!candidate.compatible(), "library count exceeded loader limit");
    candidate = owner;
    candidate.descriptor = {};
    check(!candidate.compatible(), "non-owner accepted libraries");
    candidate = owner;
    const Image duplicate[]{library, library};
    candidate.libraries = duplicate;
    check(!candidate.compatible(), "overlapping libraries");
    const Image overlap[]{owner.descriptor.image};
    candidate.libraries = overlap;
    check(!candidate.compatible(), "library overlaps main");
    Image invalid = library;
    candidate.libraries = {&invalid, 1};
    invalid.size = UINT64_MAX;
    check(!candidate.compatible(), "overflowing library");
    invalid = library;
    invalid.sha256[0] ^= 1;
    check(!admitted(candidate), "wrong library digest");
    Session writable(5, true, 7);
    writable.load(44, true);
    check(!Dispatcher(std::make_shared<Program>(owner)).admit(writable.memory), "writable library");
}

void interface_checks() {
    using namespace arm_native;
    Session session;
    session.load(44, true);
    const auto& linked = Dispatcher::linked_programs().back();
    const auto reject = [&](auto change) {
        auto candidate = std::make_shared<Program>(linked);
        change(*candidate);
        Dispatcher d(candidate);
        check(!d.admit(session.memory) && !d.lookup(other) && d.warm_sites().empty(),
              "incompatible program exposed an entry");
    };
    Dispatcher empty(std::shared_ptr<const Program>{});
    check(!empty.admit(session.memory), "null program selected the built-in registry");
    reject([](Program& p) { p.descriptor = {}; });
    reject([](Program& p) { ++p.descriptor.abi; });
    reject([](Program& p) { ++p.descriptor.generator; });
    reject([](Program& p) { p.descriptor.required_cpu |= 1ULL << 63; });
    reject([](Program& p) { p.descriptor.services = Services(99); });
    reject([](Program& p) { p.descriptor.image.sha256[0] ^= 1; });
    reject([](Program& p) { p.descriptor.image.size = UINT64_MAX; });
    const Relocation unresolved[]{{0, Relocation::Target::entry, 0}};
    reject([&](Program& p) { p.relocations = unresolved; });
    const Entry duplicate[]{linked.code.front(), linked.code.front()};
    reject([&](Program& p) { p.code = duplicate; });
    const Entry missing[]{{other + 2048, linked.code.front().run}};
    reject([&](Program& p) { p.code = missing; });

    auto program = std::make_shared<const Program>(linked);
    std::weak_ptr<const Program> lifetime = program;
    {
        Dispatcher d(std::move(program));
        check(d.admit(session.memory) && !lifetime.expired(), "missing program pin");
        Worker worker;
        auto job = [&] {
            uint64_t regs[16]{};
            uint8_t lo[256]{}, hi[256]{}, cancel{};
            Bank bank{regs, lo, hi, other, 1, 0, 2, 0x1f80, true};
            check(d.run(bank, session.memory, other+5, 0, cancel, false, false, nullptr,
                        [](void*, Bank&) { return false; }) == arm_native::Exit::stop &&
                  !bank.left && regs[0] == 33 && !lifetime.expired(), "worker lost program");
        };
        worker.invoke(job);
        check(d.validations == 1, "repeated admission during execution");
    }
    check(lifetime.expired(), "drained dispatcher retained the program");
}
}

int main() {
    comparator_checks();
    interface_checks();
    library_checks();
    Session writable(7);
    writable.load(11);
    writable.fallback(); // Matching bytes in writable memory cannot qualify.
    Session split(5, true);
    split.load(44, true);
    split.fallback(); // Registry owners also require a single image allocation.
    Session first;
    first.load(44);
    first.fallback();
    first.load(11);
    auto a = first.select(shared, 11, true);
    {
        Session second;
        second.load(22);
        auto b = second.select(shared, 22, false);
        first.run(a, shared, 11);
        second.run(a, shared, 0);
        first.load(22);
        first.run(a, shared, 0); // Stale pointer presented before the next lookup.
        first.select(shared, 22, false);
        second.run(b, shared, 22);
    }
    first.load(11, true);
    first.fallback(); // A and C both match. Order must not break the tie.
    first.run(a, shared, 0);
    first.load(44, true);
    first.select(other, 33, true);
    first.owner_graph();
    first.page_bridge();
    first.call_bridge();
    first.load(11);
    check(!first.dispatcher.current(first.memory), "owner switched to a different image");
    first.select(shared, 11, true);
    check(!first.dispatcher.current(first.memory), "ordinary lookup readmitted a different image");
    first.load(44, true);
    check(first.dispatcher.current(first.memory), "original image failed to revalidate");
    Session fresh;
    fresh.load(22);
    fresh.select(shared, 22, false);
}
