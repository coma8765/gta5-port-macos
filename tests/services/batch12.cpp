#include "scoped_bsearch.hpp"
#include "scoped_finalize.hpp"
#include "scoped_qsort.hpp"
#include "scoped_json_init.hpp"
#include "scoped_providers.hpp"
#include "services/batch11.hpp"
#include "services/scoped_map.hpp"
#include "services/scoped_memory.hpp"
#include <chrono>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
using Limit = services::ScopedSort::Limit;
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("batch12 line " + std::to_string(line));
}
void rejects(std::string_view why, auto fn) {
    try {
        fn();
    } catch (const std::runtime_error& e) {
        check(e.what() == why);
        return;
    }
    check(false);
}

constexpr uint64_t code = 0x400000, service = code + 64, compare = code + 96, stub = code + 128;
constexpr uint64_t data = 0x1234560000ull, key = data + 64, array = data + 128, top = data + 4096;
void guest_backtrace() {
    auto engine = cpu::unicorn();
    engine->map(data, 4096, 6);
    engine->map(code, 4096, 5);
    auto& memory = engine->memory();
    constexpr auto lib = code + 8192, fp = data + 256, count = data + 384, total = data + 392, out = data + 512;
    std::array<loader::Mapping, 2> images{};
    images[0].name = "main.elf";
    images[0].module.segments = {{0, code, 256, 4096, 5}};
    images[1].name = "Modules/example.prx";
    images[1].bias = lib;
    images[1].module.segments = {{0, 0, 64, 128, 5}, {0, 128, 64, 128, 7}};
    auto put = [&](uint64_t at, uint64_t v) {
        engine->write(at, std::bit_cast<std::array<uint8_t, 8>>(v));
    };
    auto word = [&](uint64_t at) {
        std::array<uint8_t, 8> bytes{};
        check(memory.read(at, bytes) == cpu::CopyResult::ok);
        return std::bit_cast<uint64_t>(bytes);
    };
    auto run = [&](bool query, int limit, uint64_t buffer, uint64_t bytes, uint64_t n, uint64_t frame = data + 256) {
        cpu::Registers regs{.rsp=data+8, .rdi=uint32_t(limit), .rsi=query ? n : buffer,
                            .rdx=query ? buffer : bytes, .rcx=n, .rbp=frame};
        return scoped_backtrace(backtrace_nids[!query], memory, regs, lib + 7, data, top, images);
    };
    put(fp, fp); // Stop on a cycle after consuming this frame's return.
    put(fp + 8, code + 42);
    put(count, UINT64_MAX);
    for (int limit : {0, 1, 2, -1, 500}) {
        const auto expected = limit == 0 ? 0u : limit == 1 ? 1u : 2u;
        check(!run(true, limit, total, 0, count));
        check(uint32_t(word(count)) == expected && word(count) >> 32 == UINT32_MAX && word(total) == 32 * expected);
        check(!run(false, limit, out, word(total), count) && uint32_t(word(count)) == expected);
    }
    check(word(out) == out + 32 && word(out + 8) == 7 && word(out + 32) == 0 && word(out + 40) == 42);
    std::array<uint8_t, 16> bytes{};
    check(memory.read(out + 16, bytes) == cpu::CopyResult::ok &&
          std::string_view(reinterpret_cast<const char*>(bytes.data()), 11) == "example.prx" &&
          std::ranges::all_of(bytes.begin() + 11, bytes.end(), [](auto b) { return !b; }));
    put(out + 32, UINT64_MAX);
    check(!run(false, -1, out, 63, count) && uint32_t(word(count)) == 1 &&
          !word(out) && word(out + 32) == UINT64_MAX);
    put(out, UINT64_MAX);
    check(!run(false, -1, out, 31, count) && !uint32_t(word(count)) && word(out) == UINT64_MAX);
    for (auto frame : {data, fp+1, top-8, top, UINT64_MAX})
        check(!run(true, -1, total, 0, count, frame) && uint32_t(word(count)) == 1);
    for (auto pc : {data, lib+64, lib+128, code+256}) {
        put(fp + 8, pc);
        check(!run(true, -1, total, 0, count) && uint32_t(word(count)) == 1);
    }
    put(count, 1234);
    put(top - 8, 2345);
    for (bool query : {true, false}) {
        check(run(query, -1, 0, 32, count) == 1 && run(query, -1, out, 32, 0) == 1);
        rejects("invalid_backtrace_count", [&] { run(query, -1, out, 32, code); });
        rejects("invalid_backtrace_output", [&] { run(query, -1, top - 4, 32, count); });
        check(word(count) == 1234 && word(top-8) == 2345 && word(out) == UINT64_MAX);
    }
    rejects("invalid_backtrace_output", [&] { run(false, -1, UINT64_MAX - 3, 32, count); });
    check(word(count) == 1234);
    engine->map(top, 8192, 6);
    for (unsigned i = 0; i != 260; ++i) {
        put(top + 16*i, top + 16*i + 16);
        put(top + 16*i + 8, code + 42);
    }
    const cpu::Registers deep{.rsp=data+8, .rdi=UINT32_MAX, .rsi=count, .rdx=total, .rbp=top};
    check(!scoped_backtrace(backtrace_nids[0], memory, deep, lib+7, data, top+8192, images));
    check(word(count) == 256 && word(total) == 256 * 32);
    rejects("unsupported_backtrace_caller", [&] {
        scoped_backtrace(backtrace_nids[0], memory, deep, data, data, top+8192, images);
    });
}

void finalize_callbacks() {
    auto engine = cpu::unicorn();
    auto& e = *engine;
    e.map(code, 4096, 5);
    e.map(data, 4096, 6);
    e.write(code, std::array<uint8_t, 6>{0xe8, 59, 0, 0, 0, 0xcc});
    e.write(service, std::array<uint8_t, 2>{0xcc, 0xc3});
    // The newest callback tail calls __cxa_finalize on the same DSO.
    e.write(compare, std::array<uint8_t, 2>{0xeb, 0xde});
    // Append each object's low nibble in guest memory before trapping.
    e.write(compare + 8, std::to_array<uint8_t>({0x48,0xb8})); // movabs rax,data
    e.write(compare + 10, std::bit_cast<std::array<uint8_t,8>>(data));
    constexpr auto logged = compare + 23;
    e.write(compare + 18, std::to_array<uint8_t>({0xc1,0x20,4, 0x09,0x38, 0xcc,0xc3}));
    auto effects = [&] {
        uint32_t value{};
        check(services::scoped_io::get(e.memory(), data, value));
        return value;
    };
    loader::Plan plan;
    plan.modules.emplace_back().module.segments.push_back({0, code, 4096, 4096, 5});
    services::ScopedCxx cxx(plan, uint64_t{});
    ScopedFinalize h;
    h.install(e, stub);
    auto add = [&](uint64_t fn, uint64_t arg, uint64_t dso) {
        cxx.dispatch(services::cxa_atexit_nid, e.memory(), {.rdi=fn, .rsi=arg, .rdx=dso});
    };
    cxx.dispatch(services::atexit_nid, e.memory(), {.rdi=compare});
    add(compare+8, 10, 2);
    add(compare+8, 9, 7);
    add(compare+8, 11, 7);
    add(compare, 7, 7);
    auto t = e.create({.rip=code, .rsp=top, .rax=42, .rdi=7});
    auto run = [&](uint64_t pc) {
        auto x = e.run(t, 64, std::chrono::steady_clock::now() + std::chrono::seconds(2));
        check(x.reason == cpu::Reason::service && x.trap_pc == pc);
        return x.state;
    };
    auto start = [&](auto r, uint64_t caller) {
        return h.begin(cxx, e, t, r, caller, data, top, stub);
    };
    auto outer = run(service);
    rejects("invalid_finalize_entry", [&] { start(outer, code+6); });
    check(!h.active() && cxx.exit_count() == 5);
    check(start(outer, code+5) && cxx.exit_count() == 4);
    auto inner = run(service);
    check(inner.rdi == 7 && h.accepts(t, inner, stub+15));
    check(start(inner, stub+15) && cxx.exit_count() == 3);
    check(run(logged).rdi == 11 && effects() == 0xb);
    add(compare+8, 12, 7);
    auto stop = ScopedFinalize::stop(stub);
    auto r = run(stop);
    auto stale = r;
    ++stale.fs;
    rejects("invalid_finalize_return", [&] { h.resume(cxx, e, t, stale, data, top); });
    rejects("unsolicited_finalize_return", [&] { h.resume(cxx, e, t+1, r, data, top); });
    check(!h.resume(cxx, e, t, r, data, top));
    check(run(logged).rdi == 12 && effects() == 0xbc);
    check(!h.resume(cxx, e, t, run(stop), data, top));
    check(run(logged).rdi == 9 && effects() == 0xbc9);
    check(h.resume(cxx, e, t, run(stop), data, top) && h.active(t));
    check(h.resume(cxx, e, t, run(stop), data, top) && !h.active());
    auto done = run(code+5);
    check(done.rax == 42 && done.rsp == top && cxx.exit_count() == 2);
    t = e.create({.rip=code, .rsp=top, .rdi=0});
    check(start(run(service), code+5));
    check(run(logged).rdi == 10 && effects() == 0xbc9a);
    check(h.resume(cxx, e, t, run(stop), data, top));
    check(run(code+5).rsp == top && cxx.exit_count() == 1);
    t = e.create({.rip=code, .rsp=top, .rdi=0});
    check(!start(run(service), code+5) && !h.active() && !cxx.take_exit()->takes_argument);
    check(!cxx.exit_count() && effects() == 0xbc9a);
}

// Alternate two paused searches on distinct stacks. No admitted owner here:
// even an exact live body must execute, including later changes and faults.
void search_fallback(bool specialize) {
    auto engine = cpu::unicorn();
    auto& e = *engine;
    e.map(code, 4096, 5);
    e.map(data, 4096, 6);
    e.write(code, std::array<uint8_t, 6>{0xe8,59,0,0,0,0xcc});
    e.write(service, std::array<uint8_t, 2>{0xcc,0xc3});
    e.write(compare, services::ascending_u32_key);
    ScopedBsearch h;
    h.install(e, stub);
    loader::Mapping image{};
    image.bias = code;
    image.module.segments = {{0, 0, 4096, 4096, 5}};
    auto put = [&](uint64_t at, uint32_t v) { e.write(at, std::bit_cast<std::array<uint8_t,4>>(v)); };
    for (unsigned i = 0; i < 3; ++i) put(array + i * 5, i + 1);
    put(key, 1);
    put(key + 4, 3);
    auto run = [&](unsigned t) {
        return e.run(t, 64, std::chrono::steady_clock::now() + std::chrono::seconds(2));
    };
    auto start = [&](uint64_t sp, uint64_t k, uint64_t base) {
        auto t = e.create({.rip=code, .rsp=sp, .rdi=k, .rsi=base, .rdx=3, .rcx=5, .r8=compare});
        auto x = run(t);
        check(x.reason == cpu::Reason::service && x.trap_pc == service);
        auto begin = [&](auto r) {
            return h.begin(e, t, r, code + 5, data, top, stub, std::span(&image, 1), specialize);
        };
        auto overflow = x.state;
        overflow.rsi = UINT64_MAX - 13;
        rejects("invalid_bsearch_range", [&] { begin(overflow); });
        check(!begin(x.state) && h.active(t));
        return t;
    };
    auto step = [&](unsigned t, uint64_t k, unsigned i, bool done) {
        auto x = run(t);
        check(x.reason == cpu::Reason::service && x.trap_pc == h.stop(stub));
        check(x.state.rdi == k && x.state.rsi == array + i * 5);
        check(h.resume(e, t, x.state, data, top) == done);
        if (done) {
            auto end = run(t);
            check(end.trap_pc == code + 5 && end.state.rax == array + i * 5);
        }
    };
    auto a = start(top, key, array);
    auto b = start(top - 256, key + 4, array);
    step(a, key, 1, false);
    step(b, key + 4, 1, false);
    step(b, key + 4, 2, true);
    step(a, key, 0, true);
    check(!h.active());
    // Replace the same entry with a comparator that always reports a hit.
    e.write(compare, std::array<uint8_t,3>{0x31,0xc0,0xc3});
    step(start(top, key, array), key, 1, true);
    e.write(compare, services::ascending_u32_key);
    // Both addresses inaccessible. The first load must fault on the key.
    auto fault = run(start(top, top, top + 16));
    check(fault.reason == cpu::Reason::fault && fault.fault_address == top);
}

void search(bool library) {
    auto engine = cpu::unicorn();
    auto& e = *engine;
    e.map(code, 4096, 5);
    e.map(data, 4096, 6);
    std::array<uint8_t, 129> bytes{};
    const auto left = data + 512, right = left + 256;
    e.write(left, bytes);
    e.write(right, bytes);
    auto cmp = [&](uint64_t a, uint64_t b) { return services::scoped_memcmp(e.memory(), a, b, bytes.size()); };
    check(!cmp(left, right));
    for (unsigned i : {128, 127, 64, 63, 0}) {
        bytes[i] = uint8_t(i + 1);
        e.write(right, bytes);
        check(cmp(left, right) == uint32_t(-int(bytes[i])) && cmp(right, left) == bytes[i]);
    }
    check(cmp(top - 1, right) == UINT32_MAX);
    rejects("fallback_libc_read_denied", [&] { cmp(top - 1, left); });
    // Call the import, stop at its caller. Compare signed low 32-bit values
    // by subtraction. Both operands above 4 GiB catch pointer truncation.
    e.write(code, std::array<uint8_t, 6>{0xe8, 59, 0, 0, 0, 0xcc});
    e.write(service, std::array<uint8_t, 2>{0xcc, 0xc3});
    constexpr auto dependency = code + 0x2000;
    const auto comparator = library ? dependency + 16 : compare;
    std::array<loader::Mapping, 2> images{};
    images[0].bias = code;
    images[0].module.segments = {{0, 0, 4096, 4096, 5}};
    images[1].bias = dependency;
    images[1].module.segments = {{0, 16, 5, 64, 5}, {0, 128, 16, 16, 7}, {0, 160, 16, 16, 4}};
    e.map(dependency, 4096, 5);
    e.write(comparator, std::array<uint8_t, 5>{0x8b, 0x07, 0x2b, 0x06, 0xc3});
    e.write(array, std::bit_cast<std::array<uint8_t, 20>>(std::array<int, 5>{2, 4, 6, 8, 10}));
    ScopedBsearch h;
    h.install(e, stub);
    for (int n : {6, 2, 10, 7, -1, 11}) {
        e.write(key, std::bit_cast<std::array<uint8_t, 4>>(n));
        auto t = e.create({.rip = code, .rsp = top, .rdi = key, .rsi = array, .rdx = 5, .rcx = 4, .r8 = comparator});
        auto run = [&](uint64_t pc) {
            auto x = e.run(t, 64, std::chrono::steady_clock::now() + std::chrono::seconds(2));
            check(x.reason == cpu::Reason::service && x.trap_pc == pc);
            return x.state;
        };
        auto r = run(service);
        auto begin = [&](auto regs) { h.begin(e, t, regs, code + 5, data, top, stub, images); };
        if (!library) {
            auto invalid = r;
            invalid.rdx = UINT64_MAX;
            rejects("invalid_bsearch_range", [&] { begin(invalid); });
            check(!h.active());
        }
        for (auto target : {uint64_t{}, data, dependency + 15, dependency + 21,
                            dependency + 128, dependency + 160, dependency + 4096}) {
            auto invalid = r;
            invalid.r8 = target;
            rejects("invalid_bsearch_target", [&] { begin(invalid); });
            check(!h.active());
        }
        begin(r);
        rejects("unsupported_nested_bsearch", [&] { begin(r); });
        constexpr auto link = ScopedComparator::link(stub);
        auto tail = r;
        tail.rsp -= 32;
        check(h.accepts(t, tail, link) && !h.accepts(t + 1, tail, link));
        check(!h.accepts(t, tail, link + 1) && !h.accepts(t, r, link));
        auto wrong = tail;
        ++wrong.fs;
        check(!h.accepts(t, wrong, link));
        for (unsigned i = 0;; ++i) {
            check(i < 3 && h.active(t));
            auto next = run(ScopedBsearch::stop(stub));
            auto stale = next;
            ++stale.fs;
            rejects("invalid_bsearch_return", [&] { h.resume(e, t, stale, data, top); });
            rejects("unsolicited_bsearch_return", [&] { h.resume(e, t + 1, next, data, top); });
            if (h.resume(e, t, next, data, top)) break;
        }
        auto done = run(code + 5);
        check(!h.active() && done.rsp == top && done.rax == (n % 2 ? 0 : array + 4 * (n / 2 - 1)));
        check(!h.accepts(t, tail, link));
    }
}

template<size_t Count, size_t Words>
void sort_records() {
    auto engine = cpu::unicorn();
    auto& e = *engine;
    e.map(code, 4096, 5);
    e.map(data, 4096, 6);
    constexpr auto records = top + 4096;
    e.map(records, 65536, 6);
    e.write(code, std::array<uint8_t,6>{0xe8,59,0,0,0,0xcc});
    e.write(service, std::array<uint8_t,2>{0xcc,0xc3});
    // Signed guest comparison by the final dword, not the leading payload.
    constexpr uint8_t offset = (Words-1)*4;
    e.write(compare, std::array<uint8_t,7>{0x8b,0x47,offset,0x2b,0x46,offset,0xc3});
    ScopedQsort sort(Count > 4096 ? Limit::live : Limit::standard);
    sort.install(e, stub);
    using Record = std::array<int32_t,Words>;
    using Table = std::array<Record,Count>;
    using Bytes = std::array<uint8_t,sizeof(Table)>;
    Table source{};
    for (int i=0; i<int(Count); ++i) {
        for (size_t j=0; j<Words-1; ++j) source[i][j] = i * int(j+1);
        source[i].back() = (i*17)%48 - 24;
    }
    auto expected = source;
    std::stable_sort(expected.begin(), expected.end(),
                     [](const Record& a, const Record& b) { return a.back() < b.back(); });
    e.write(records, std::bit_cast<Bytes>(source));
    constexpr uint64_t saved = 0x123456789abcdef0;
    const auto t = e.create({.rip=code, .rsp=top, .rax=saved, .rdi=records,
                             .rsi=source.size(), .rdx=sizeof(Record), .rcx=compare});
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    auto run = [&](uint64_t pc) {
        auto x = e.run(t, 64, deadline);
        check(x.reason == cpu::Reason::service && x.trap_pc == pc);
        return x.state;
    };
    const auto r = run(service);
    if constexpr (Count > 4096) {
        ScopedQsort ordinary;
        rejects("invalid_sort_extent", [&] { ordinary.begin(e,t,r,code+5,data,top,stub); });
        check(!ordinary.active());
    }
    auto begin = [&](cpu::Registers regs) { sort.begin(e,t,regs,code+5,data,top,stub); };
    auto invalid = r;
    invalid.rdi = r.rsp - 32;
    invalid.rsi = 2;
    rejects("invalid_qsort_entry", [&] { begin(invalid); });
    check(!sort.active());
    begin(r);
    rejects("unsupported_nested_qsort", [&] { begin(r); });
    for (unsigned n=0;; ++n) {
        check(n < Count*std::bit_width(Count-1) && sort.active(t));
        auto next = run(ScopedQsort::stop(stub));
        for (const auto operand : {next.rdi, next.rsi})
            check(operand >= records && operand < records + sizeof(Table) &&
                  (operand - records) % sizeof(Record) == 0);
        check(next.rdi != next.rsi && int32_t(next.rax) ==
              source[(next.rdi-records)/sizeof(Record)].back() -
              source[(next.rsi-records)/sizeof(Record)].back());
        if (!n) {
            auto stale = next;
            ++stale.fs;
            rejects("invalid_qsort_return", [&] { sort.resume(e,t,stale,data,top); });
            rejects("unsolicited_qsort_return", [&] { sort.resume(e,t+1,next,data,top); });
        }
        if (sort.resume(e,t,next,data,top)) break;
    }
    const auto done = run(code+5);
    Bytes result{};
    e.read(records,result);
    check(!sort.active() && done.rsp == top && done.rax == saved &&
          std::bit_cast<Table>(result) == expected);
}

enum class ComparatorCase { exact, modified, truncated, writable, disabled, automatic, no_image };

template<size_t Count>
auto verified_records(ComparatorCase mode, bool execute_only = false,
                      std::span<const uint8_t> supplied = {}, size_t key_size = 4, bool reuse = false) {
    constexpr auto stub = code + 512;
    auto engine = cpu::unicorn();
    auto& e = *engine;
    const auto flags = execute_only ? 1u : 5u;
    e.map(code, 4096, flags);
    e.map(data, 4096, 6);
    e.map(top, 65536, 6);
    e.write(code, std::array<uint8_t,6>{0xe8,59,0,0,0,0xcc});
    e.write(service, std::array<uint8_t,2>{0xcc,0xc3});
    constexpr std::array<uint8_t,13> ascending{
        0x8b,0x07,0x3b,0x06,0x0f,0x97,0xc0,0x1c,0,0x0f,0xbe,0xc0,0xc3};
    std::vector<uint8_t> body(ascending.begin(),ascending.end());
    if (!supplied.empty()) body.assign(supplied.begin(),supplied.end());
    // Insert a NOP before RET to test exact validation of the last byte.
    if (mode == ComparatorCase::modified) {
        body.back() = 0x90;
        e.write(compare+body.size(), std::array<uint8_t,1>{0xc3});
    }
    e.write(compare, body);
    loader::Mapping image{};
    image.bias = code;
    const auto length = body.size() + (mode == ComparatorCase::modified);
    image.module.segments.push_back({0,compare-code,length,length,flags});
    auto& segment = image.module.segments.front();
    if (mode == ComparatorCase::truncated) --segment.filesz;
    if (mode == ComparatorCase::writable) segment.flags |= 2;
    using Record = std::array<uint32_t,2>;
    using Table = std::array<Record,Count>;
    using Bytes = std::array<uint8_t,sizeof(Table)>;
    Table source{};
    constexpr uint32_t keys[]{UINT32_MAX,1,0x80000000,0,1,0x7fffffff};
    for (uint32_t i=0; i<source.size(); ++i)
        source[i] = {keys[i%std::size(keys)], i};
    auto expected = source;
    std::stable_sort(expected.begin(), expected.end(),
                     [key_size](const Record& a, const Record& b) {
                         if (key_size == 2) return uint16_t(a.front()) < uint16_t(b.front());
                         return a.front() < b.front();
                     });
    // Unaligned guest records, with 64-bit addresses and distinct duplicate payloads.
    constexpr auto base = top + 11;
    e.write(base, std::bit_cast<Bytes>(source));
    ScopedQsort sort(mode == ComparatorCase::automatic ? Limit::automatic :
                     mode == ComparatorCase::disabled ? Limit::standard : Limit::live, reuse);
    sort.install(e, stub);
    constexpr uint64_t saved = 0x123456789abcdef0;
    const auto t = e.create({.rip=code, .rsp=top, .rax=saved, .rdi=base,
                             .rsi=Count, .rdx=sizeof(Record), .rcx=compare});
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    auto run = [&](uint64_t pc) {
        auto x = e.run(t, 64, deadline);
        check(x.reason == cpu::Reason::service && x.trap_pc == pc);
        return x.state;
    };
    const auto r = run(service);
    if (mode == ComparatorCase::automatic && supplied.empty()) {
        auto narrow = r;
        narrow.rdx = 4;
        narrow.rsi = 4096;
        check(services::verified_sort_u32(e.memory(), narrow));
        ++narrow.rsi;
        check(!services::verified_sort_u32(e.memory(), narrow));
    }
    CallbackProfile::SortChecks checks{};
    auto begin = [&](const cpu::Registers& args, uint64_t caller) {
        return sort.begin(e,t,args,caller,data,top,stub,
                          mode == ComparatorCase::no_image ? nullptr : &image, &checks);
    };
    auto alias = r;
    alias.rdi = r.rsp - 32;
    alias.rsi = 2;
    rejects("invalid_qsort_entry", [&] { begin(alias,code+5); });
    rejects("invalid_qsort_entry", [&] { begin(r,code+6); });
    check(!sort.active() && !checks.decodes && !checks.metadata);
    const auto completed = begin(r,code+5);
    check(!checks.metadata && checks.runtime == completed);
    if (completed) check(checks.decodes == 1 && checks.no_owner == reuse && checks.disabled == !reuse);
    std::vector<std::pair<uint64_t,uint64_t>> calls;
    check(completed == (mode == ComparatorCase::exact || mode == ComparatorCase::automatic));
    check(sort.active(t) == !completed);
    for (size_t n=0; sort.active(t); ++n) {
        check(n < Count*std::bit_width(Count-1));
        auto reply = run(ScopedQsort::stop(stub));
        calls.emplace_back(reply.rdi, reply.rsi);
        sort.resume(e,t,reply,data,top);
    }
    const auto done = run(code+5);
    if (execute_only)
        check(e.memory().read(compare,body) == cpu::CopyResult::protected_access);
    Bytes result{};
    e.read(base,result);
    check(done.rsp == top && done.rax == saved && done.fs == r.fs && std::bit_cast<Table>(result) == expected);
    return calls;
}

// Build two synthetic leaf functions. Vary the scratch locations, argument
// order and branch layout independently of the compiler that built the host.
void spilled_comparators() {
    using services::IntegerComparator;
    for (const unsigned width : {2,4}) {
        std::vector<uint8_t> body{
            0x48,0x89,0x74,0x24,0xd0, // Save RSI at RSP-48.
            0x48,0x89,0x7c,0x24,0xe8, // Save RDI at RSP-24.
            0x90
        };
        const auto compare_keys = [&] {
            body.insert(body.end(), {0x48,0x8b,0x44,0x24,0xe8});
            if (width == 2) {
                body.insert(body.end(), {0x0f,0xb7,0x00,0x48,0x8b,0x4c,0x24,0xd0,
                                         0x0f,0xb7,0x09,0x39,0xc8});
            } else {
                body.insert(body.end(), {0x8b,0x00,0x89,0x44,0x24,0xc0,
                                         0x48,0x8b,0x44,0x24,0xd0,0x8b,0x00,0x89,0x44,0x24,0xbc,
                                         0x8b,0x44,0x24,0xc0,0x3b,0x44,0x24,0xbc});
            }
        };
        compare_keys();
        const auto branch = body.size();
        body.insert(body.end(), {0x0f,uint8_t(width==2 ? 0x8d : 0x83),6,0,0,0, // JGE or JAE
                                 0xb8,0xff,0xff,0xff,0xff,0xc3}); // return -1
        if (width==2) compare_keys();
        else body.insert(body.end(), {0x8b,0x44,0x24,0xc0,0x3b,0x44,0x24,0xbc});
        body.insert(body.end(), {0x0f,uint8_t(width==2 ? 0x9f : 0x97),0xc0,0x24,1,
                                 0x0f,0xb6,0xc0,0x89,0x44,0x24,0x98,
                                 0xe9,1,0,0,0,0xcc,0x8b,0x44,0x24,0x98,0xc3});
        check(IntegerComparator::unsigned_key(body) == width);
        verified_records<48>(ComparatorCase::automatic,true,body,width);
        verified_records<48>(ComparatorCase::disabled,false,body,width);
        for (size_t len = 0; len < body.size(); ++len)
            check(!IntegerComparator::unsigned_key(std::span(body).first(len)));
        auto reject = [&](size_t i, uint8_t value) {
            auto bad = body;
            bad[i] = value;
            check(!IntegerComparator::unsigned_key(bad));
        };
        reject(4,0);             // Store over return address.
        reject(4,0xe8);          // Overlapping scratch slots.
        reject(4,0xe0);          // Uninitialized pointer reload.
        reject(3,0x27);          // Store through guest argument.
        reject(branch+2,0xff);   // Invalid forward edge.
        reject(branch+7,0);      // Wrong negative constant.
        reject(body.size()-8,1); // Out-of-range final branch.
        if (width==4) reject(branch+1,0x8d); // Signed comparison.
    }
}

void sort_limits(Limit limit) {
    using Sort = services::ScopedSort;
    constexpr size_t count = 65536, width = 128;
    auto engine = cpu::unicorn();
    engine->map(data, count * width, 6);
    auto& memory = engine->memory();
    Sort sort;
    cpu::Registers args{.rdi=data, .rsi=count, .rdx=width, .rcx=compare};
    rejects("invalid_sort_extent", [&] { sort.begin(memory, args); });
    auto begin = [&] { sort.begin(memory, args, limit); };
    args.rsi = 3;
    args.rdx = count * width / 3 + 1; // Exactly one byte over 8 MiB.
    rejects("invalid_sort_extent", begin);
    args.rsi = count + 1;
    args.rdx = 1;
    rejects("invalid_sort_extent", begin);
    args.rsi = count;
    args.rdx = width + 1;
    rejects("invalid_sort_extent", begin);
    args.rdx = width;
    // Reverse order forces the maximum 16-bit index to travel to the front.
    std::vector<uint8_t> bytes(count * width);
    for (uint32_t i=0; i<count; ++i)
        std::memcpy(bytes.data() + i * width, &i, sizeof(i));
    engine->write(data, bytes);
    begin();
    for (unsigned steps=0;; ++steps) {
        check(steps < count * 16);
        auto [a,b] = sort.operands();
        check(a != b);
        if (sort.resume(memory, a < b ? 1 : -1)) break;
    }
    engine->read(data, bytes);
    for (uint32_t i=0; i<count; ++i) {
        uint32_t id;
        std::memcpy(&id, bytes.data() + i * width, sizeof(id));
        check(id == count - i - 1);
    }

    // A wide payload exceeds the ordinary byte limit even at a small count.
    args.rsi = 2341;
    args.rdx = 564;
    rejects("invalid_sort_extent", [&] { sort.begin(memory, args); });
    bytes.resize(args.rsi * args.rdx);
    for (uint32_t i=0; i<args.rsi; ++i) {
        auto record = bytes.data() + i * args.rdx;
        std::memset(record, i % 251, args.rdx);
        std::memcpy(record + sizeof(i), &i, sizeof(i)); // Distinguish tied records.
    }
    engine->write(data, bytes);
    begin();
    check(sort.operands() == std::pair{data, data + args.rdx});
    check(!sort.resume(memory, 1));
    // A callback changes only the final byte beyond the standard limit.
    bytes.back() ^= 1;
    engine->write(data + bytes.size() - 1, std::span(bytes).last(1));
    rejects("sort_input_changed", [&] {
        for (size_t i=0; i<args.rsi*16; ++i) if (sort.resume(memory, 1)) break;
    });
    std::vector<uint8_t> actual(bytes.size());
    engine->read(data, actual);
    check(actual == bytes);
    begin();
    if (limit == Limit::automatic) {
        for (size_t steps=0;; ++steps) {
            check(steps < args.rsi * 16);
            const auto [a,b] = sort.operands();
            for (auto p : {a,b})
                check(p >= data && p-data < bytes.size() && (p-data) % args.rdx == 0);
            if (sort.resume(memory, bytes[a-data] - bytes[b-data])) break;
        }
    } else sort.finish_unsigned_key(memory, 4);
    engine->read(data, actual);
    // Every trailing payload byte must follow the stable leading key order.
    std::vector<size_t> order(args.rsi);
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](size_t i, size_t j) { return i%251 < j%251; });
    for (size_t i=0; i<order.size(); ++i)
        check(!std::memcmp(actual.data() + i*args.rdx, bytes.data() + order[i]*args.rdx, args.rdx));
}

void json_allocator() {
    auto engine = cpu::unicorn();
    auto& e = *engine;
    e.map(code, 4096, 5);
    e.map(data, 4096, 6);
    e.map(top, 4096, 6);
    constexpr auto allocate = code+256, release = code+288, notify = code+304;
    constexpr auto allocator = top, table = top+64, params = top+128, self = top+192, pool = top+256;
    constexpr uint64_t user = 0x123456789abcdef0;
    e.write(code, std::array<uint8_t,6>{0xe8,59,0,0,0,0xcc});
    e.write(service, std::array<uint8_t,2>{0xcc,0xc3});
    // A guest bump allocator with a caller-selected first return address.
    e.write(allocate, std::array<uint8_t,13>{
        0x48,0x8b,0x47,8,             // mov rax,[rdi+8]
        0x48,0x81,0x47,8,128,0,0,0,   // add qword [rdi+8],128
        0xc3});
    e.write(release, std::array<uint8_t,6>{0xb8,0x33,0,0,0,0xc3});
    e.write(notify, std::array<uint8_t,6>{0xb8,0x44,0,0,0,0xc3});
    auto put = [&](uint64_t at, uint64_t v) {
        e.write(at,std::bit_cast<std::array<uint8_t,8>>(v));
    };
    auto get = [&](uint64_t at) {
        std::array<uint8_t,8> bytes{};
        e.read(at,bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    put(allocator,table);
    put(table+24,release);
    put(table+32,notify);
    put(params,allocator);
    put(params+8,user);
    put(params+16,8192);
    put(self,0xdeadbeef00000000);
    loader::Mapping image{};
    image.bias = code;
    image.module.segments.push_back({0,0,4096,4096,5});
    services::ScopedJson json;
    ScopedJsonInit callbacks;
    callbacks.install(e,stub);
    constexpr std::array<uint64_t,12> sizes{24,8,24,8,32,48,8,32,104,32,8,8};
    auto invoke = [&](std::string_view nid, unsigned expected, uint64_t status) {
        const auto t=e.create({.rip=code,.rsp=top,.rdi=self,.rsi=params});
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
        auto run = [&](uint64_t pc) {
            auto result=e.run(t,64,deadline);
            check(result.reason==cpu::Reason::service && result.trap_pc==pc);
            return result.state;
        };
        auto r=run(service);
        auto begin = [&] { return callbacks.begin(e,t,r,code+5,data,top,stub,image,json,nid,0x06000000); };
        if (!get(table+16)) {
            rejects("invalid_json_callback_target",begin);
            check(!callbacks.active());
            put(table+16,allocate);
        }
        if (auto immediate=begin()) {
            check(!expected && !callbacks.active() && *immediate==status);
            return;
        }
        check(expected && callbacks.active());
        if (status) rejects("nested_json_callback",begin);
        constexpr std::array<unsigned,12> release_order{9,11,10,2,1,5,4,3,8,7,6,0};
        const bool fail_last=expected>sizes.size();
        for (unsigned i=0;i<expected;++i) {
            if (fail_last && i==sizes.size()-1) put(allocator+8,0);
            auto result=run(ScopedJsonInit::stop(stub));
            check(result.rdi==allocator);
            if (nid==services::json_legacy_nid && i<sizes.size()) {
                const bool failed=status && (i==0 ? !fail_last : i==sizes.size()-1);
                check(result.rsi==sizes[i] && result.rax==(failed ? 0 : pool+i*128) && result.rdx==user);
            } else if (fail_last && i==sizes.size()) {
                check(result.rax==0x44 && result.rsi==status && result.rdx==sizes.back() && result.rcx==user);
            } else {
                const auto slot=release_order.at(i-(fail_last ? sizes.size()+1 : 0));
                const auto address=fail_last && slot==sizes.size()-1 ? 0 : pool+slot*128;
                check(result.rax==0x33 && result.rsi==address && result.rdx==user);
            }
            if (!i && status) {
                auto stale=result;
                ++stale.fs;
                rejects("invalid_json_callback_return",[&] { callbacks.resume(e,t,stale,data,top,json); });
            }
            check(callbacks.resume(e,t,result,data,top,json)==(i+1==expected));
        }
        const auto done=run(code+5);
        check(!callbacks.active() && done.rax==status && done.rsp==top);
    };
    invoke(services::json_legacy_nid,1,0x80848102);
    check(get(self)==0xdeadbeef00000000 && get(allocator+8)==128);
    put(allocator+8,pool);
    // Failed recovery mutex allocation triggers notification and full cleanup.
    invoke(services::json_legacy_nid,2*sizes.size()+1,0x80848102);
    check(!callbacks.live() && get(self)==0xdeadbeef00000000);
    put(allocator+8,pool);
    invoke(services::json_legacy_nid,sizes.size(),0);
    check(get(self)==0xdeadbeef00000001 && get(pool)==allocator &&
          get(pool+8)==user && get(pool+16)==8192);
    const auto block = [](unsigned i) { return pool + i*128; };
    check(get(block(1))==block(2) && get(block(2)+8)==0);
    check(get(block(3))==block(4) && get(block(4))==block(5) &&
          get(block(5))==block(5) && get(block(5)+8)==block(5));
    check(get(block(6))==block(7) && get(block(7))==block(8) &&
          get(block(8))==block(8) && get(block(8)+16)==block(8));
    check(get(block(10)) && get(block(11)) && get(block(10))!=get(block(11)));
    invoke(services::json_legacy_nid,0,0x80848111);
    invoke(services::scoped_json_nids[8],sizes.size(),0);
    check(get(self)==0xdeadbeef00000000);
}

void large_fill() {
    using namespace services;
    auto engine = cpu::unicorn();
    auto& memory = engine->memory();
    Heap heap;
    auto fill = [&](uint64_t dst, uint64_t byte, uint64_t length, bool large = true) {
        return scoped_memory(memset_nid, heap, memory, {.rdi = dst, .rsi = byte, .rdx = length}, large);
    };
    auto verify = [&](uint64_t dst, uint64_t length, uint8_t byte) {
        std::array<uint8_t, 4096> block;
        while (length) {
            auto part = std::span(block).first(std::min<uint64_t>(length, block.size()));
            check(memory.read(dst, part) == cpu::CopyResult::ok);
            check(std::ranges::all_of(part, [=](uint8_t v) { return v == byte; }));
            length -= part.size();
            dst += part.size();
        }
    };
    // Unaligned start and a short final chunk across adjacent mappings.
    constexpr uint64_t base = 0x100000000, mb = 1 << 20, dst = base + 0x90, n = 2625536;
    engine->map(base, mb, 6);
    engine->map(base + mb, 2 * mb, 6);
    rejects("memset_limit", [&] { fill(dst, 0, n, false); });
    rejects("memset_limit", [&] { fill(dst, 0, scoped_large_fill_limit + 1); });
    rejects("invalid_scoped_memory_range", [&] { fill(UINT64_MAX - n + 2, 0, n); });
    rejects("invalid_scoped_memory_range", [&] { fill(0, 0, n); });
    check(fill(UINT64_MAX, 1, 0) == UINT64_MAX);
    check(fill(dst - 1, 0x1a5, n + 2) == dst - 1);
    verify(dst - 1, n + 2, 0xa5);

    loader::Mapping image{};
    image.bias = base - 0x4000;
    image.module.segments.push_back({0, 0x4000, dst - base, dst - base + n, 6});
    auto& segment = image.module.segments.front();
    auto zero = [&](uint64_t address, uint64_t count, uint64_t byte = 0) {
        return scoped_memory(memset_nid, heap, memory, {.rdi = address, .rsi = byte, .rdx = count},
                             false, &image);
    };
    rejects("memset_limit", [&] { zero(dst - 1, n); });
    rejects("memset_limit", [&] { zero(dst + 1, n); });
    rejects("memset_limit", [&] { zero(dst, n, 1); });
    rejects("invalid_scoped_memory_range", [&] { zero(UINT64_MAX - n + 2, n); });
    for (auto flags : {4, 5, 7}) {
        segment.flags = flags;
        rejects("memset_limit", [&] { zero(dst, n); });
    }
    segment.flags = 6;
    segment.memsz = 9 * mb;
    rejects("memset_limit", [&] { zero(dst, 8 * mb + 1); });
    verify(dst - 1, n + 2, 0xa5);
    segment.memsz = dst - base + n;
    check(zero(dst, n) == dst);
    verify(dst, n, 0);
    verify(dst - 1, 1, 0xa5);
    verify(dst + n, 1, 0xa5);

    check(fill(dst, 0xa5, n) == dst);
    check(fill(dst, 0, n) == dst);
    verify(dst, n, 0);
    verify(dst - 1, 1, 0xa5);
    verify(dst + n, 1, 0xa5);

    // No writable prefix may change on a hole or a protected final page.
    constexpr auto end = base + 3 * mb;
    rejects("memset_write_denied", [&] { fill(end - n + 1, 1, n); });
    verify(end - n + 1, 1, 0);
    segment.memsz = 3 * mb + 1;
    check(fill(end - n + 1, 0x5a, n - 1) == end - n + 1);
    rejects("memset_write_denied", [&] { zero(end - n + 1, n); });
    verify(end - n + 1, n - 1, 0x5a);
    engine->map(end, 4096, 4);
    rejects("memset_write_denied", [&] { zero(end - n + 1, n); });
    verify(end - n + 1, n - 1, 0x5a);
    rejects("memset_write_denied", [&] { fill(end - n + 1, 1, n); });
    verify(end - n + 1, n - 1, 0x5a);
    check(memory.fill(UINT64_MAX - 15, 1, 32) == cpu::CopyResult::overflow);
    auto allocation = heap.malloc(n - 1);
    rejects("invalid_scoped_memory_range", [&] { fill(allocation, 0, n); });

    auto maps = ScopedMap::large();
    constexpr uint64_t region = base + 8 * mb;
    engine->write(base, std::bit_cast<std::array<uint8_t, 8>>(region));
    check(!maps.map(*engine, {.rdi = base, .rsi = 3 * mb, .rdx = 3, .rcx = 0x10},
                    [](auto a, auto len) { return a == region && len == 3 * mb; },
                    [](auto a, auto len) { return !a && len == 3 * mb; }));
    check(maps.fill(memory, region, 0x142, n) == region);
    verify(region, n, 0x42);
    rejects("unowned_direct_fill", [&] { maps.fill(memory, region, 0, 3 * mb + 1); });
    engine->protect_data(region + 2 * mb, 16384, 4);
    rejects("memset_write_denied", [&] { maps.fill(memory, region, 0, n); });
    verify(region, n, 0x42);
}

void math() {
    auto e = cpu::unicorn();
    e->map(code, 4096, 5);
    auto t = e->create({.rip = code});
    auto primary = [&](std::string_view nid) {
        const auto a = std::ranges::find(adapters, nid, &Adapter::nid);
        check(a != adapters.end() && primary_scalar(*e, t, a->trap, nid, {}));
    };
    auto unary = [&](std::string_view nid, float expected) {
        e->set_scalar_result(t, 0.5f);
        primary(nid);
        check(e->scalar_args(t)[0] == expected);
    };
    unary("GZWjF-YIFFk", std::asin(.5f));
    unary("weDug8QD-lE", std::atan(.5f));
    unary("EH-x713A99c", std::atan2(.5f, 0.f));
    unary("-P6FNMzk2Kc", std::cos(.5f));
    unary("wuAQt-j+p4o", std::exp2(.5f));
    e->set_double_result(t, .5);
    primary("2WE3BTYVwKM");
    check(e->double_arg(t) == std::cos(.5));
    e->set_double_result(t, .5);
    primary("NVadfnzQhHQ");
    check(e->double_arg(t) == std::exp(.5));
    for (auto nid : {"HUbZmOnT-Dg", "QI-x0SL8jhw", "8zsu04XNsZ4"}) {
        using namespace loader;
        auto f = std::ranges::find(fallback_offers, nid, &FallbackOffer::nid);
        check(f != fallback_offers.end());
        Binding b{};
        b.symbol = std::string(nid) + "#A#B";
        b.required = {"libc.prx", 0x209, "257/1", SymbolKind::function, b.symbol};
        b.value = fallback_base + 2 * (f - fallback_offers.begin());
        b.selected = Provider{b.required, ProviderSource::runtime, b.value};
        b.decision = BindingDecision::bound;
        services::FallbackKernel kernel;
        const bool dbl = f->nid == "HUbZmOnT-Dg";
        if (dbl)
            e->set_double_result(t, .5);
        else
            e->set_scalar_result(t, .5f);
        check(fallback_dispatch(kernel, e->memory(), b.value, b, {.rax = 9}, nullptr, e.get(), t) == 9);
        if (dbl)
            check(e->double_arg(t) == std::atan2(.5, 0.));
        else
            check(e->scalar_args(t)[0] == (f->nid == "QI-x0SL8jhw" ? std::acos(.5f) : std::exp(.5f)));
    }
    services::Random sequence;
    sequence.seed(1);
    check(sequence.next() == 0x1851f42d);
    sequence.seed(0);
    check(sequence.next() == 0);
}
} // namespace
int main() try {
    guest_backtrace();
    finalize_callbacks();
    search_fallback(false);
    search_fallback(true);
    search(false);
    search(true);
    spilled_comparators();
    sort_records<48,4>();
    sort_records<4990,2>();
    sort_limits(Limit::automatic);
    sort_limits(Limit::live);
    verified_records<4097>(ComparatorCase::automatic);
    verified_records<4990>(ComparatorCase::exact);
    verified_records<4990>(ComparatorCase::exact, true);
    for (const auto mode : {ComparatorCase::exact, ComparatorCase::modified, ComparatorCase::truncated,
                            ComparatorCase::writable, ComparatorCase::disabled, ComparatorCase::no_image})
        for (bool execute_only : {false,true}) {
            const auto calls = verified_records<12>(mode,execute_only);
            check(calls == verified_records<12>(mode,execute_only,{},4,true));
        }
    json_allocator();
    large_fill();
    math();
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
