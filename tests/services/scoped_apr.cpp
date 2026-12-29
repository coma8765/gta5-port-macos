#include "services/scoped_apr.hpp"
#include "scoped_live.hpp"
#include "scoped_validation.hpp"
#include "services/batch4.hpp"

#include <algorithm>
#include <unistd.h>
#include <fstream>

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("APR check at line " + std::to_string(line));
}
void rejects(auto action, std::string_view reason) {
    try { action(); }
    catch (const std::runtime_error& e) { check(e.what() == reason); return; }
    throw std::logic_error("APR unexpectedly accepted");
}

constexpr uint64_t large = (1ull << 34) + 23;
struct Tree : content::Tree {
    mutable unsigned stats{};
    std::optional<content::Entry> stat(std::string_view name) const override {
        ++stats;
        if (name == "dir/a") return content::Entry{"a", large};
        if (name == "dir/b") return content::Entry{"b", 0};
        if (name == "dir") return content::Entry{"dir", 0, true};
        if (name == "dir/a/b") throw std::runtime_error("not_directory");
        if (name == "broken") throw std::runtime_error("source_io");
        if (name.size() == 1017) return content::Entry{"long", 8};
        return {};
    }
    std::vector<content::Entry> list(std::string_view) const override {
        throw std::logic_error("unexpected list");
    }
    content::Bytes read(std::string_view name, uint64_t at, size_t size) const override {
        check(name == "dir/a");
        if (at == 0x12345678 && size == 4) return {1, 2, 3, 4};
        if (at == large - 2 && size == 2) return {5, 6};
        if (at == 7) throw std::runtime_error("source_io");
        throw std::logic_error("unexpected file read range");
    }
};

struct Memory : cpu::GuestMemory {
    content::Bytes data = content::Bytes(131072, 0xab);
    bool writable = true;
    uint64_t denied = UINT64_MAX;
    cpu::CopyResult read(uint64_t at, std::span<uint8_t> out) override {
        if (at > data.size() || out.size() > data.size() - at) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), data.data() + at, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t at, std::span<const uint8_t> in) override {
        if (!writable || at == denied) return cpu::CopyResult::protected_access;
        if (at > data.size() || in.size() > data.size() - at) return cpu::CopyResult::unmapped;
        std::memcpy(data.data() + at, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
    void put(size_t at, uint64_t value) { std::memcpy(data.data() + at, &value, 8); }
    void text(size_t at, std::string value) { std::memcpy(data.data() + at, value.c_str(), value.size() + 1); }
    template<class T = uint32_t> T get(size_t at) const {
        T v;
        std::memcpy(&v, data.data() + at, sizeof(v));
        return v;
    }
};

void high_offset_reads(const std::filesystem::path& root, const std::filesystem::path& path,
                       uint64_t offset) {
    using namespace services;
    const auto low = uint32_t(offset);
    {
        // Sparse sentinels share all 32 low bits. Only one byte remains at the high offset.
        std::ofstream file(path, std::ios::binary);
        file.seekp(low).write("abcd", 4);
        file.seekp(offset).put('Z');
        file.close();
        check(file.good());
    }
    auto tree = content::open_tree(root);
    GuestFiles files(*tree);
    ScopedApr apr(files);
    constexpr uint32_t object=64, commands=96, ticket=224, result=232, paths=240, id=248, out=512;
    struct Sink final : Memory {
        std::vector<uint64_t> writes;
        cpu::CopyResult write(uint64_t at, std::span<const uint8_t> bytes) override {
            writes.push_back(at);
            return Memory::write(at, bytes);
        }
    } m;
    m.put(paths, 256);
    m.text(256, "/app0/dir/a");
    check(!apr.dispatch("WT-5NKy42fw", m, {.rdi=paths, .rsi=1, .rdx=id}) && !m.get(id));
    const auto& [submit, with_id, with_result, wait] = scoped_apr_submit_nids;
    const auto first = (low << 12) & 0x3ffff000u;
    const auto packed = low & 0xfffc0000u;
    // Dropping the first read leaves two ordinary reads. Three use the directory run.
    std::array<uint32_t, 24> ops{
        0x428 | first, 3, 0, out+8, packed,
        0x428 | first, 3, 0, out, packed,
        0x528 | first, 3, 0, out+4, packed, uint32_t(offset >> 32),
        2, 32, out+16, 0, 1, 0, 0, 0
    };
    auto issue = [&](bool staged) {
        const auto skip = staged ? 0u : 20u;
        m.put(object, (sizeof(ops)-skip) << 32);
        m.put(object+8, sizeof(ops) << 32);
        m.put(object+16, commands+skip);
        std::memcpy(m.data.data()+commands, ops.data(), sizeof(ops));
        m.writes.clear();
        return apr.dispatch(with_result, m, {.rdi=object, .rdx=result, .rcx=ticket});
    };
    auto status = [&] { return apr.dispatch(wait, m, {.rdi=m.get(ticket)}); };
    for (bool staged : {false, true}) {
        std::fill_n(m.data.begin()+out, 24, 0xab);
        check(!issue(staged) && !status() && !m.get(result));
        std::vector<uint64_t> expected{ticket, result};
        if (staged) expected.push_back(out+8);
        expected.insert(expected.end(), {out, out+4, out+16});
        check(m.writes == expected && m.get(out)==0x64636261 && m.get(out+4)=='Z');
        check(m.get(out+8)==(staged ? 0x64636261u : 0xababababu) && m.get(out+12)==0xabababab);
        check(m.get<uint64_t>(out+16)==1);
    }
    ops[15] = 0x100;
    rejects([&] { issue(true); }, "unsupported_apr_read_flags");
    check(m.writes.empty());
    ops[15] = uint32_t(offset >> 32);
    // Invalidate the resolved size. No staged bytes may escape, but completion still runs.
    std::filesystem::resize_file(path, uint64_t(low) + 4);
    std::fill_n(m.data.begin()+out, 24, 0xab);
    check(!issue(false) && status()==0x80020005);
    check(m.writes == std::vector<uint64_t>{ticket, result, out, out+16});
    check(m.get(out)==0x64636261 && m.get(out+4)==0xabababab);
    std::fill_n(m.data.begin()+out, 24, 0xab);
    check(!issue(true) && status()==0x80020005);
    check(m.writes == std::vector<uint64_t>{ticket, result, out+16} && m.get<uint64_t>(out+16)==1);
}

void consecutive_reads() {
    using namespace services;
    constexpr uint64_t object=64, commands=96, ticket=160, paths=192, id=208, out=512;
    auto exercise = [&](const content::Tree& tree, const std::filesystem::path& path) {
        Memory m;
        GuestFiles files(tree);
        ScopedApr apr(files);
        m.put(paths,256);
        m.text(256,"/app0/dir/a");
        check(!apr.dispatch("WT-5NKy42fw",m,{.rdi=paths,.rsi=1,.rdx=id}) && !m.get(id));
        m.put(object,uint64_t{60}<<32);
        m.put(object+8,uint64_t{60}<<32);
        m.put(object+16,commands);
        for (unsigned i=0; i<3; ++i) {
            std::array<uint32_t,5> read{0x428u | (i<<12),3,0,uint32_t(out+4*i),0};
            std::memcpy(m.data.data()+commands+20*i, read.data(), 20);
        }
        auto submit = [&] {
            std::fill_n(m.data.begin()+out,12,0xab);
            check(!apr.dispatch("qvMUCyyaCSI",m,{.rdi=object,.rdx=ticket}));
            return apr.dispatch("rqwFKI4PAiM",m,{.rdi=m.get(ticket)});
        };
        if (path.empty()) {
            // The non-directory adapter fails the middle source read.
            check(submit() == 0x80020005 && m.get(out)==1 && m.get(out+4)==0xabababab && m.get(out+8)==3);
            return;
        }
        m.denied = out+4;
        check(submit() == 0x8002000e && m.get(out)==0x64636261 && m.get(out+4)==0xabababab &&
              m.get(out+8)==0x6463);
        m.denied = UINT64_MAX;
        // A new submission resolves a fresh file, even under the same ID.
        std::ofstream(path.parent_path()/"next") << "1234";
        std::filesystem::rename(path.parent_path()/"next",path);
        check(!submit() && m.get(out)==0x34333231 && m.get(out+4)==0x343332 && m.get(out+8)==0x3433);
        std::filesystem::resize_file(path,3);
        check(submit()==0x80020005 && m.get(out)==0xabababab && m.get(out+4)==0xabababab &&
              m.get(out+8)==0xabababab);
    };
    struct Source final : Tree {
        content::Bytes read(std::string_view, uint64_t at, size_t count) const override {
            if (at==1) throw std::runtime_error("source_io");
            check(count==4);
            return {uint8_t(at+1),0,0,0};
        }
    } source;
    exercise(source,{});
    auto tmp = (std::filesystem::temp_directory_path()/"apr-read-XXXXXX").string();
    check(mkdtemp(tmp.data()));
    const auto path = std::filesystem::path(tmp)/"dir"/"a";
    std::filesystem::create_directory(path.parent_path());
    std::ofstream(path) << "abcd";
    exercise(*content::open_tree(tmp),path);
    high_offset_reads(tmp, path, (200ull << 30) + 0x12345678);
    high_offset_reads(tmp, path, (1ull << 40) - 1);
    std::filesystem::remove_all(tmp);
}

services::AprReadBudget automatic_apr_reads() {
    using services::AprReadBudget;
    using runtime::live_profile::Checkpoints;
    Checkpoints options;
    check(options.apr_read_budget() == AprReadBudget::ordinary);
    options.apply_automatic_defaults();
    check(options.apr_read_budget() == AprReadBudget::automatic && !options.large_mappings);
    for (auto native : {Checkpoints{.load="previous", .native_checkpoint=true},
                        Checkpoints{.save="next", .native_checkpoint=true, .initialized=true}}) {
        native.apply_automatic_defaults();
        check(native.apr_read_budget() == options.apr_read_budget());
    }
    Checkpoints extended{.extended_mappings=true};
    extended.apply_automatic_defaults();
    check(extended.apr_read_budget() == AprReadBudget::ordinary);
    check(Checkpoints{.large_mappings=true}.apr_read_budget() == AprReadBudget::large);
    for (auto checkpoint : {Checkpoints{.load="previous"}, Checkpoints{.save="next", .initialized=true},
                            Checkpoints{.observe=1}}) {
        checkpoint.apply_automatic_defaults();
        check(checkpoint.apr_read_budget() == AprReadBudget::ordinary);
    }
    return options.apr_read_budget();
}

// Four maximum reads total exactly 16 GiB. Missing IDs stop before staging.
void automatic_boundary(services::AprReadBudget budget) {
    using namespace services;
    Memory memory;
    struct Source final : Tree {
        mutable unsigned attempts{};
        content::Bytes read(std::string_view, uint64_t, size_t) const override {
            ++attempts;
            return {42};
        }
    } source;
    GuestFiles files(source);
    ScopedApr apr(files,nullptr,nullptr,budget);
    constexpr uint64_t object=64, commands=96, ticket=224, paths=240, id=248;
    using Packet = std::array<uint32_t,5>;
    std::array<Packet,5> reads;
    reads.fill(Packet{0x428,UINT32_MAX,99,512,0});
    reads.front() = Packet{0x428,0,0,512,0};
    static_assert(commands + sizeof(reads) <= ticket);
    std::memcpy(memory.data.data()+commands,reads.data(),sizeof(reads));
    memory.put(object,uint64_t(sizeof(reads))<<32);
    memory.put(object+8,uint64_t(sizeof(reads))<<32);
    memory.put(object+16,commands);
    memory.put(paths,256);
    memory.text(256,"/app0/dir/a");
    check(!apr.dispatch("WT-5NKy42fw",memory,{.rdi=paths,.rsi=1,.rdx=id}) && !memory.get(id));
    const auto& [submit,with_id,with_result,wait]=scoped_apr_submit_nids;
    auto issue = [&] { return apr.dispatch(with_id,memory,{.rdi=object,.rdx=ticket}); };
    const auto before = memory.data;
    try {
        issue();
        throw std::logic_error("APR accepted 16 GiB plus one byte");
    } catch (const AprReadBudgetError& error) {
        check(memory.data == before && !source.attempts);
        runtime::live_profile::ScopedValidation validation;
        validation.apr_read_budget = error;
        std::ostringstream report;
        validation.report(report,error.what(),1,0);
        check(report.str().find(R"("apr_read_budget":{"ordinal":5,"requested_bytes":4294967296,"remaining_bytes":4294967295,"limit_bytes":17179869184})") != std::string::npos);
    }
    // Skip the leading one-byte read, keeping all four maximum packets.
    memory.put(object,uint64_t(sizeof(reads)-sizeof(Packet))<<32);
    memory.put(object+8,uint64_t(sizeof(reads)-sizeof(Packet))<<32);
    memory.put(object+16,commands+sizeof(Packet));
    check(!issue() && memory.get(ticket)==1);
    check(apr.dispatch(wait,memory,{.rdi=memory.get(ticket)})==0x80020002);
}

void large_reads(services::AprReadBudget budget) {
    using namespace services;
    constexpr uint32_t mib=1u<<20, chunk=4*mib, source_size=64*mib+17, request=source_size+16;
    constexpr uint64_t destination=0x100010000;
    struct Source final : Tree {
        mutable size_t consumed{};
        bool fail_last{}, exhaust{};
        std::optional<content::Entry> stat(std::string_view name) const override {
            check(name=="dir/a");
            return content::Entry{"a", source_size};
        }
        content::Bytes read(std::string_view name,uint64_t at,size_t n) const override {
            check(name=="dir/a" && at==consumed && n && n<=chunk && at+n<=source_size);
            if (exhaust) throw std::bad_alloc();
            consumed+=n;
            if (fail_last && consumed==source_size) throw std::runtime_error("late_source_io");
            return content::Bytes(n,uint8_t(1+at/chunk));
        }
    } source;
    // Validate a single atomic store without allocating a second 64 MiB buffer.
    struct Sink final : Memory {
        unsigned writes{};
        cpu::CopyResult write(uint64_t at,std::span<const uint8_t> bytes) override {
            if (at!=destination) return Memory::write(at,bytes);
            ++writes;
            check(bytes.size()==request);
            for (size_t i=0;i<source_size;i+=chunk)
                check(bytes[i]==1+i/chunk && bytes[i+std::min<size_t>(chunk,source_size-i)-1]==bytes[i]);
            check(std::ranges::all_of(bytes.subspan(source_size),[](uint8_t c) {return !c;}));
            return cpu::CopyResult::ok;
        }
    } memory;
    GuestFiles files(source);
    ScopedApr ordinary(files), expanded(files,nullptr,nullptr,true), automatic(files,nullptr,nullptr,budget);
    constexpr uint64_t object=64, commands=96, ticket=160, paths=192, id=208;
    memory.put(paths,256);
    memory.text(256,"/app0/dir/a");
    check(!automatic.dispatch("WT-5NKy42fw",memory,{.rdi=paths,.rsi=1,.rdx=id}) && !memory.get(id));
    auto install=[&](uint64_t size,uint64_t extra=0,uint32_t file=0) {
        std::array<uint32_t,10> reads{
            0x428,uint32_t(size-1),file,uint32_t(destination),uint32_t(destination>>32),
            0x428,uint32_t(extra-1),file,uint32_t(destination),uint32_t(destination>>32)};
        memory.put(object,uint64_t(extra ? 40 : 20)<<32);
        memory.put(object+8,uint64_t{40}<<32);
        memory.put(object+16,commands);
        std::memcpy(memory.data.data()+commands,reads.data(),sizeof(reads));
    };
    const auto& [submit,with_id,with_result,wait]=scoped_apr_submit_nids;
    auto issue=[&](ScopedApr& session) {
        return session.dispatch(with_id,memory,{.rdi=object,.rdx=ticket});
    };
    auto status=[&](ScopedApr& session) {return session.dispatch(wait,memory,{.rdi=memory.get(ticket)});};
    auto refused = [&](ScopedApr& session, std::string_view expected) {
        const auto before = memory.data;
        try { issue(session); }
        catch (const AprReadBudgetError& error) {
            check(std::string_view(error.what()) == "apr_read_budget");
            check(memory.data == before && !source.consumed && !memory.writes);
            runtime::live_profile::ScopedValidation validation;
            validation.apr_read_budget = error;
            std::ostringstream report;
            validation.report(report, error.what(), 1, 0);
            check(report.str().find(expected) != std::string::npos);
            std::ostringstream replaced;
            validation.report(replaced, "source_changed", 1, 0);
            check(replaced.str().find("apr_read_budget") == std::string::npos);
            return;
        }
        throw std::logic_error("APR unexpectedly accepted");
    };
    install(request);
    refused(ordinary, R"("apr_read_budget":{"ordinal":1,"requested_bytes":67108897,"remaining_bytes":67108864,"limit_bytes":67108864})");
    install(128*mib,128*mib+1);
    refused(expanded, R"("apr_read_budget":{"ordinal":2,"requested_bytes":134217729,"remaining_bytes":134217728,"limit_bytes":268435456})");
    // A preceding write neither counts as a read nor commits on refusal.
    // The largest encoded read expands to 4 GiB, even in a short packet.
    const std::array<uint32_t,13> mixed{
        2,32,512,0,42,0,0,0,
        0x428,UINT32_MAX,0,uint32_t(destination),uint32_t(destination>>32)};
    memory.put(object,uint64_t(sizeof(mixed))<<32);
    memory.put(object+8,uint64_t(sizeof(mixed))<<32);
    std::memcpy(memory.data.data()+commands,mixed.data(),sizeof(mixed));
    refused(ordinary, R"("apr_read_budget":{"ordinal":1,"requested_bytes":4294967296,"remaining_bytes":67108864,"limit_bytes":67108864})");
    check(memory.get(ticket)==0xabababab);
    // Invalid file IDs exercise exact aggregate caps without a large allocation.
    install(64*mib,0,1);
    check(!issue(ordinary) && memory.get(ticket)==1);
    install(128*mib,128*mib,1);
    check(!issue(expanded) && memory.get(ticket)==1 && status(expanded)==0x80020002);
    constexpr uint64_t max_read = 1ULL << 32;
    install(max_read,0,1);
    check(!issue(automatic) && memory.get(ticket)==1 && status(automatic)==0x80020002);
    install(max_read/2,max_read/2,1);
    check(!issue(automatic) && status(automatic)==0x80020002);
    install(257*mib);
    check(!issue(automatic) && status(automatic)==0x8002000e && !source.consumed && !memory.writes);
    install(request);
    source.exhaust=true;
    check(!issue(automatic) && status(automatic)==0x8002000c && !source.consumed && !memory.writes);
    source.exhaust=false;
    source.fail_last=true;
    check(!issue(automatic) && status(automatic)==0x80020005 && source.consumed==source_size && !memory.writes);
    source.fail_last=false;
    source.consumed=0;
    check(!issue(automatic) && !status(automatic) && source.consumed==source_size && memory.writes==1);
}

void counter_commands(services::AprReadBudget budget) {
    using namespace services;
    struct FaultMemory : Memory {
        uint64_t fail_at = UINT64_MAX;
        cpu::CopyResult read(uint64_t at, std::span<uint8_t> out) override {
            if (at == fail_at) throw std::bad_alloc();
            return Memory::read(at, out);
        }
    } m;
    Tree tree;
    GuestFiles files(tree);
    Batch4 amm, other;
    ScopedApr apr(files, nullptr, &amm.counters, budget);
    ScopedApr isolated(files, nullptr, &other.counters);
    ScopedApr detached(files);
    constexpr uint64_t producer = 64, consumer = 128, stack = 256;
    constexpr uint64_t src = 512, dst = 1024, output = 2048, ticket = 2080;
    auto descriptor = [&](uint64_t slot, uint64_t base) {
        check(Batch4::write(m, slot, ampr_detail::Buffer{1, 5, 0, 0, 512, base}));
    };
    auto record = [&](std::string_view nid, cpu::Registers r) { check(!amm.dispatch(nid, m, r)); };
    auto submit = [&](ScopedApr& session) {
        return session.dispatch("eE4Szl8sil8", m, {.rdi=consumer, .rsi=1, .r8=1});
    };
    descriptor(producer, src);
    descriptor(consumer, dst);
    m.put(stack + 8, 0);
    m.put(stack + 16, 0);
    record("jK+yuYCI7MA", {.rdi=producer, .rdx=1, .rcx=1});
    record("cQb8Zr8Q0Y0", {.rsp=stack, .rdi=consumer, .rdx=1, .r8=1});
    record("j0+3uJMxYJY", {.rdi=consumer, .rsi=output, .rdx=2, .r8=1});
    check(m.get(consumer + 4) == 72 && m.get(dst) == 5 && m.get(dst + 40) == 2);
    auto before = m.data;
    rejects([&] { submit(detached); }, "missing_apr_counters");
    rejects([&] { submit(apr); }, "apr_counter_would_block");
    record("lwS-7y3jcBI", {.rdi=src, .rsi=24, .r8=1});
    rejects([&] { submit(isolated); }, "apr_counter_would_block");
    check(m.data == before && !other.counters[0] && amm.counters[0] == 1);
    check(!submit(apr) && m.get<uint64_t>(output) == 2);
    m.put(dst + 8, 1);
    rejects([&] { submit(apr); }, "invalid_apr_counter");
    m.put(dst + 8, 0);
    m.put(consumer, uint64_t{39} << 32);
    rejects([&] { submit(apr); }, "truncated_apr_command");

    // APR updates a byte within the AMM counter. A failed later store
    // must not publish the new value, the earlier store, or a ticket.
    descriptor(consumer, dst);
    record("jK+yuYCI7MA", {.rdi=consumer, .rdx=5, .rcx=0x5a});
    record("j0+3uJMxYJY", {.rdi=consumer, .rsi=output, .rdx=3});
    record("j0+3uJMxYJY", {.rdi=consumer, .rsi=output + 8, .rdx=4});
    auto issue = [&] { return apr.dispatch("qvMUCyyaCSI", m, {.rdi=consumer, .rdx=ticket}); };
    m.denied = output + 8;
    before = m.data;
    rejects(issue, "apr_write_address_denied");
    check(m.data == before && amm.counters[0] == 1);
    m.denied = UINT64_MAX;
    m.fail_at = output + 8;
    check(issue() == UINT32_MAX && apr.last_error() == 12);
    check(m.data == before && amm.counters[0] == 1);
    m.fail_at = UINT64_MAX;
    check(!issue() && m.get(ticket) == 2 && amm.counters[0] == 0x5a01 && !other.counters[0]);
    check(m.get<uint64_t>(output) == 3 && m.get<uint64_t>(output + 8) == 4);
    descriptor(producer, src);
    record("cQb8Zr8Q0Y0", {.rsp=stack, .rdi=producer, .rdx=1, .rcx=0x5a01});
    record("lwS-7y3jcBI", {.rdi=src, .rsi=40});
}
}

int main() {
    const auto automatic = automatic_apr_reads();
    counter_commands(services::AprReadBudget::ordinary);
    counter_commands(automatic);
    large_reads(automatic);
    Memory m;
    Tree tree;
    services::GuestFiles files(tree);
    services::ScopedApr apr(files);
    constexpr uint64_t table = 64, ids = 128, sizes = 160, index = 192, prefix = 256;
    constexpr uint32_t untouched = 0xabababab;
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b, uint64_t c = 0, uint64_t d = 0,
                    uint64_t e = 0, uint64_t f = 0) {
        return apr.dispatch(nid, m, {.rdi = a, .rsi = b, .rdx = c, .rcx = d, .r8 = e, .r9 = f});
    };
    auto failed = [&](uint32_t result, uint32_t code) {
        return result == UINT32_MAX && apr.last_error() == code;
    };
    m.put(table, 320);
    m.put(table + 8, 352);
    m.put(table + 16, 384);
    m.text(320, "/app0/dir/a");
    m.text(352, "/app0/dir/b");
    m.text(384, "/app0/dir/a");
    check(call("gEpBkcwxUjw", table, 3, ids, sizes, index) == 0);
    check(m.get(ids) == 0 && m.get(ids + 4) == 1 && m.get(ids + 8) == 0 && m.get(ids + 12) == untouched);
    check(m.get<uint64_t>(sizes) == large && !m.get<uint64_t>(sizes + 8) &&
          m.get<uint64_t>(sizes + 16) == large && m.get(index) == untouched && tree.stats == 2);
    check(call("WvEu7yl3Ivg", 0, 512) == 0 && m.get<uint64_t>(512) == large);
    check(!files.stat(m, 320, 640));
    check(!call("ApkYaHb8Sek", 0, 800) && std::equal(m.data.begin()+640, m.data.begin()+760, m.data.begin()+800));
    for (auto nid : {"WvEu7yl3Ivg", "ApkYaHb8Sek"}) {
        check(failed(call(nid, 2, 0), 45) && failed(call(nid, 1, 0), 22));
        check(failed(call(nid, 1, UINT64_MAX), 14));
        m.writable = false;
        check(failed(call(nid, 0, 512), 14));
        m.writable = true;
    }
    check(!call("WT-5NKy42fw", table, 1, ids, index) && apr.last_error() == 14);
    m.text(prefix, "/app0/dir/");
    m.text(320, "b");
    m.text(352, "missing");
    m.put(ids + 8, 456);
    m.put(sizes + 16, 321);
    check(failed(call("w5fcCG+t31g", prefix, table, 3, ids, sizes, index), 2));
    check(m.get(ids) == 1 && m.get(ids + 4) == UINT32_MAX && m.get(ids + 8) == 456 &&
          m.get<uint64_t>(sizes + 8) == 0 && m.get<uint64_t>(sizes + 16) == 321 && m.get(index) == 1);
    check(failed(call("i3HWvW35jao", prefix, table, 2, ids, 0), 2));
    m.text(352, "a");
    check(!call("i3HWvW35jao", prefix, table, 2, ids, index) && m.get(ids + 4) == 0);
    check(!call("w5fcCG+t31g", prefix, table, 2, ids, 0, index));
    check(!call("i3HWvW35jao", UINT64_MAX, table, 0, ids, index));
    check(failed(call("i3HWvW35jao", UINT64_MAX, table, 1, ids, index), 14));
    check(failed(call("i3HWvW35jao", 0, table, 0, ids), 22));
    check(failed(call("WT-5NKy42fw", 0, 0, ids), 22) && failed(call("WT-5NKy42fw", table, 0, 0), 22));
    check(failed(call("gEpBkcwxUjw", table, 0, ids, 0), 22));
    check(failed(call("WT-5NKy42fw", UINT64_MAX, 1, ids, index), 14));
    m.put(table, UINT64_MAX);
    check(failed(call("WT-5NKy42fw", table, 1, ids, index), 14) && m.get(index) == 1 && m.get(ids) == 1);
    m.put(table, 0);
    check(failed(call("WT-5NKy42fw", table, 1, ids, index), 2) && !m.get(index) && m.get(ids) == UINT32_MAX);
    m.put(table, 1024);
    for (auto path : {"", "/app01/dir/a", "/app0/../dir/a", "/app0/dir//a", "/app0/dir/./a",
                      "/app0/dir\\a", "/app0/dir", "/app0/dir/a/b", "/app0/dir/A", "/temp0/file"}) {
        m.text(1024, path);
        check(failed(call("WT-5NKy42fw", table, 1, ids, index), 2));
    }
    check(failed(call("WT-5NKy42fw", table, 1, ids, UINT64_MAX), 14));
    m.text(1024, "/app0/broken");
    rejects([&] { call("WT-5NKy42fw", table, 1, ids); }, "source_io");
    m.text(1024, "/app0/dir/a");
    check(failed(call("gEpBkcwxUjw", table, 1, ids, UINT64_MAX, index), 14) && m.get(ids) == 0);
    check(failed(call("WT-5NKy42fw", table, 1, UINT64_MAX), 14));
    services::ScopedApr other(files);
    check(other.dispatch("WvEu7yl3Ivg", m, {.rsi = 512}) == UINT32_MAX && other.last_error() == 45);
    rejects([&] { call("eYAh2vlCY-U", table, 1, ids); }, "unsupported_apr_call");
    rejects([&] { call("WT-5NKy42fw", table, 65537, ids); }, "apr_batch_limit");
    std::string path = "/app0/";
    for (int i = 0; i < 3; ++i) path += std::string(254, 'x') + "/";
    path += std::string(252, 'y');
    check(path.size() == 1023);
    m.text(1024, path + "x");
    check(failed(call("WT-5NKy42fw", table, 1, ids, index), 2));
    m.text(1024, path);
    for (unsigned i = 0; i < 8193; ++i) m.put(4096 + 8*i, 1024);
    rejects([&] { call("WT-5NKy42fw", 4096, 8193, 80000); }, "apr_path_budget");
    check(m.get(80000) == 2 && m.get(80000 + 8191*4) == 2 && m.get(80000 + 8192*4) == untouched);

    constexpr uint64_t object = 120000, base = 121000, out = 122000, id = 123000, result = 124000;
    const auto& [submit, with_id, with_result, wait] = services::scoped_apr_submit_nids;
    auto descriptor = [&](uint32_t used, uint32_t capacity, uint64_t address) {
        m.put(object, uint64_t(used) << 32);
        m.put(object + 8, uint64_t(capacity) << 32);
        m.put(object + 16, address);
    };
    // First read clobbers the second command header in guest memory.
    // Second read starts two bytes before EOF at file offset 0x400000015.
    std::array<uint32_t, 11> commands{
        0x05678428, 3, 0, uint32_t(base + 20), 0x12340000,
        0x00015528, 3, 0, uint32_t(out), 0, 4
    };
    auto install = [&] {
        descriptor(sizeof(commands), 64, base);
        std::memcpy(m.data.data() + base, commands.data(), sizeof(commands));
    };
    install();
    check(!call("ASoW5WE-UPo", object, 2, result, id));
    check(m.get(id) == 1 && !m.get(result) && m.get(result + 4) == untouched);
    check(m.get(base + 20) == 0x04030201 && m.get(out) == 0x0605 && m.get(out + 4) == untouched);
    check(!call("rqwFKI4PAiM", 1, 0) && !call(wait, 99, 0));
    install();
    check(!call("eE4Szl8sil8", object, 0, UINT64_MAX, UINT64_MAX));
    commands[2] = 99;
    commands[8] = out + 4;
    install();
    check(!call("qvMUCyyaCSI", object, 1, id) && m.get(id) == 3 && m.get(out + 4) == 0x0605);
    check(call(wait, 3, 0) == 0x80020002 && call(wait, (1ull << 32) | 3, 0) == 0x80020002);
    commands[8] = uint32_t(m.data.size());
    install();
    check(!call(with_id, object, 0, id) && call(wait, m.get(id), 0) == 0x80020002);
    commands[2] = 0;
    install();
    check(!call(with_id, object, 0, id) && call(wait, m.get(id), 0) == 0x8002000e);
    commands[0] = 0x7428;
    commands[4] = 0;
    install();
    check(!call(with_id, object, 0, id) && call(wait, m.get(id), 0) == 0x80020005);

    check(failed(call(submit, 0, 0), 22) && failed(call(submit, UINT64_MAX, 0), 14));
    check(failed(call(with_id, object, 0), 22) && failed(call(with_result, object, 0, result), 22));
    check(failed(call(with_result, object, 0, 0, id), 22));
    descriptor(0, 0, 0);
    check(!call(with_id, object, 0, id) && m.get(id) == 7);
    check(failed(call(with_result, object, 0, UINT64_MAX, id), 14) && m.get(id) == 8);
    descriptor(24, 20, base);
    check(failed(call(submit, object, 0), 14));
    descriptor(24, 24, UINT64_MAX);
    check(failed(call(submit, object, 0), 14));
    descriptor(24, 24, m.data.size());
    check(failed(call(submit, object, 0), 14));
    descriptor(1u << 21, 1u << 21, base);
    rejects([&] { call(submit, object, 0); }, "apr_command_budget");
    commands[0] = 0x05678428;
    commands[4] = 0x12340000;
    auto reject_command = [&](size_t word, uint32_t bad, std::string_view reason) {
        install();
        std::memcpy(m.data.data() + base + word * 4, &bad, 4);
        const auto before = m.data;
        rejects([&] { call(with_result, object, 0, result, id); }, reason);
        check(m.data == before);
    };
    reject_command(5, 0x205, "unsupported_apr_command");
    reject_command(7, 0x80000000, "unsupported_apr_read_flags");
    reject_command(9, 0x10000, "unsupported_apr_read_flags");
    reject_command(10, 256, "unsupported_apr_read_flags");
    reject_command(9, 0xf000, "invalid_apr_read_range");
    reject_command(6, UINT32_MAX, "apr_read_budget");
    install();
    descriptor(43, 64, base);
    rejects([&] { call(submit, object, 0); }, "truncated_apr_command");

    // WriteAddress uses a 32-byte host packet and writes exactly one guest qword.
    constexpr uint64_t header = (32ull << 32) | 2, value = 0x87654321fedcba98ull;
    const auto last = m.data.size() - 8;
    auto packet = [&](uint64_t at, uint64_t target, uint64_t payload) {
        m.put(at, header);
        m.put(at + 8, target);
        m.put(at + 16, payload);
        m.put(at + 24, 0);
    };
    descriptor(32, 64, base);
    packet(base, last, value);
    check(!call(submit, object, 0) && m.get<uint64_t>(last) == value &&
          m.get(last - 4) == untouched);
    descriptor(64, 64, base);
    packet(base, base + 32, 0);
    packet(base + 32, out, value);
    check(!call(with_id, object, 0, id) && !call(wait, m.get(id), 0) &&
          !m.get<uint64_t>(base + 32) && m.get<uint64_t>(out) == value);

    // Decode the entire snapshot before publishing the ticket or executing an earlier write.
    auto malformed = [&](unsigned offset, uint64_t bad, std::string_view reason, unsigned size = 64) {
        descriptor(size, 64, base);
        packet(base, out, 0);
        packet(base + 32, last, value);
        m.put(base + 32 + offset, bad);
        const auto before = m.data;
        rejects([&] { call(with_id, object, 0, id); }, reason);
        check(m.data == before);
    };
    malformed(0, header, "truncated_apr_command", 63);
    malformed(0, (24ull << 32) | 2, "invalid_apr_write_address");
    malformed(8, 0, "invalid_apr_write_address");
    malformed(8, last + 1, "invalid_apr_write_address");
    malformed(24, 1ull << 32, "invalid_apr_write_address");
    malformed(24, 1, "unsupported_apr_write_flags");
    malformed(0, 0x205, "unsupported_apr_command");
    descriptor(32, 64, base);
    packet(base, m.data.size(), value);
    rejects([&] { call(submit, object, 0); }, "apr_write_address_denied");
    packet(base, last, 0);
    m.writable = false;
    rejects([&] { call(submit, object, 0); }, "apr_write_address_denied");
    check(m.get<uint64_t>(last) == value);
    automatic_boundary(automatic);
    consecutive_reads();
}
