#include "scoped_release.hpp"
#include "scoped_history.hpp"
#include "checkpoint/compact.hpp"

#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <iostream>
#ifdef __APPLE__
#include <sys/clonefile.h>
#endif

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("history assertion at " + std::to_string(line));
}

void rejected(auto&& fn) {
    try { fn(); }
    catch (const std::runtime_error& e) {
        check(std::string_view(e.what()).starts_with("checkpoint_invalid"));
        return;
    }
    throw std::runtime_error("expected invalid checkpoint");
}

struct File {
    char path[32] = "scoped-history-XXXXXX";
    File() {
        const int fd = mkstemp(path);
        check(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    }
    ~File() { std::remove(path); }
    auto bytes() const {
        std::ifstream in(path, std::ios::binary);
        check(bool(in));
        return std::vector<char>(std::istreambuf_iterator<char>(in), {});
    }
};

void compact_archive() {
    File file;
    checkpoint::Digest identity{1,2,3};
    // Repeated bytes followed by a deterministic high-entropy tail.
    std::vector<uint8_t> data(200*1024,0x5a);
    uint32_t state = 0x12345678;
    for (size_t i=128*1024; i<data.size(); ++i) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        data[i] = uint8_t(state);
    }
    checkpoint::Archive{}.save_compact(file.path,identity,[&](auto& ar) {
        ar.bytes(data.data(),data.size());
    });
    const auto pristine = file.bytes();
    check(!pristine.empty() && pristine.size() < data.size());
    std::vector<uint8_t> restored(data.size());
    checkpoint::Archive{}.load_compact(file.path,identity,[&](auto& ar) {
        ar.bytes(restored.data(),17);
        ar.bytes(restored.data()+17,restored.size()-17);
    });
    check(restored == data);
    try {
        checkpoint::Archive{}.save_compact(file.path,identity,[](auto&) {});
        check(false);
    } catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "checkpoint_publish"); }
    check(file.bytes() == pristine);

    bool visited = false;
    auto visit = [&](auto&) { visited = true; };
    auto wrong = identity;
    wrong.back() ^= 1;
    try {
        checkpoint::Archive{}.load_compact(file.path,wrong,visit);
        check(false);
    } catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "checkpoint_incompatible"); }
    check(!visited);
    auto invalid = [&](auto mutate, bool extended = false) {
        auto bytes = pristine;
        mutate(bytes);
        File bad;
        std::ofstream out(bad.path,std::ios::binary);
        out.write(bytes.data(),bytes.size());
        out.close();
        check(bool(out));
        rejected([&] { checkpoint::Archive{extended}.load_compact(bad.path,identity,visit); });
        check(!visited);
    };
    invalid([](auto& bytes) { bytes[bytes.size()/2] ^= 1; });
    invalid([](auto& bytes) { bytes.pop_back(); });
    invalid([](auto& bytes) { bytes.push_back(0); });
    for (bool extended : {false, true}) {
        checkpoint::Archive limits(extended);
        check(limits.mapping_limit() == ((extended ? 6ull : 2ull) << 30));
        check(limits.mapping_count_limit() == (extended ? 393216 : 131072));
        invalid([&](auto& bytes) {
            const uint64_t oversized = ((extended ? 7ull : 3ull) << 30) + 1;
            std::memcpy(bytes.data()+bytes.size()-sizeof(oversized), &oversized, sizeof(oversized));
        }, extended);
    }
    // The block checksum alone cannot prove that the decoder consumed
    // every byte. Extend a compressed record and recompute its CRC.
    invalid([](auto& bytes) {
        const auto offset = checkpoint::compact::magic.size();
        uint32_t length;
        std::memcpy(&length,bytes.data()+offset,sizeof(length));
        check(length && length+1 < checkpoint::compact::block);
        bytes.insert(bytes.begin()+offset+8+length,0);
        ++length;
        const auto* payload = reinterpret_cast<const uint8_t*>(bytes.data()+offset+8);
        const uint32_t crc = crc32(checkpoint::compact::block,payload,length);
        std::memcpy(bytes.data()+offset,&length,4);
        std::memcpy(bytes.data()+offset+4,&crc,4);
    });
}

void seeded_archive() {
    constexpr size_t block = 128*1024;
    using Bytes = std::vector<uint8_t>;
    auto payload = [](size_t size) {
        Bytes data(size);
        for (size_t i=0; i<size; ++i) data[i] = uint8_t(i*37 + (i>>9));
        return data;
    };
    auto original = payload(block+65536+73);
    File seed;
    checkpoint::Archive{}.save(seed.path,{},[&](auto& ar) { ar.bytes(original.data(),original.size()); });
    const auto pristine = seed.bytes();
    bool available = false;
#ifdef __APPLE__
    File probe;
    const int fd = open(seed.path,O_RDONLY);
    struct stat info{};
    check(fd >= 0 && !fstat(fd,&info));
    char attr[sizeof("com.apple.provenance")];
    const auto n = flistxattr(fd,attr,sizeof(attr),0);
    available = (info.st_mode & 07777) == 0600 && !info.st_flags &&
        (!n || (n == sizeof(attr) && !std::memcmp(attr,"com.apple.provenance",sizeof(attr)))) &&
        !fclonefileat(fd,AT_FDCWD,probe.path,CLONE_NOOWNERCOPY);
    close(fd);
#endif
    // Split the body differently from the seed, including a write spanning
    // the first 128 KiB boundary after the 32-byte archive identity.
    auto split = [](auto& ar, Bytes& data) {
        constexpr size_t first = block-35;
        ar.bytes(data.data(),first);
        ar.bytes(data.data()+first,7);
        ar.bytes(data.data()+first+7,data.size()-first-7);
    };
    std::array<Bytes,4> cases{original,original,payload(block+11),payload(block*2+31)};
    std::array<File,4> outputs;
    for (size_t i=0; i<cases.size(); ++i) {
        auto& data = cases[i];
        if (i) {
            data[block-33] ^= 0xa5;
            data[block-32] ^= 0x3c;
            data.back() ^= 0x17;
        }
        File ordinary;
        auto visit = [&](auto& ar) { split(ar,data); };
        checkpoint::Archive{}.save(ordinary.path,{},visit);
        const bool cloned = checkpoint::Archive{}.save(outputs[i].path,{},visit,seed.path);
        check(!available || cloned);
        check(outputs[i].bytes() == ordinary.bytes() && seed.bytes() == pristine);
    }
    File failed;
    try {
        checkpoint::Archive{}.save(failed.path,{},[&](auto& ar) {
            split(ar,cases.back());
            throw std::runtime_error("visitor_failed");
        },seed.path);
        check(false);
    } catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "visitor_failed"); }
    check(access(failed.path,F_OK) == -1 && errno == ENOENT);
    auto changed = [&](auto& ar) { split(ar,cases.back()); };
    try {
        checkpoint::Archive{}.save(outputs.front().path,{},changed,seed.path);
        check(false);
    } catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "checkpoint_publish"); }
    check(outputs.front().bytes() == pristine && seed.bytes() == pristine);
    File restricted;
    check(chmod(seed.path,0400) == 0);
    check(!checkpoint::Archive{}.save(restricted.path,{},changed,seed.path));
    check(restricted.bytes() == outputs.back().bytes() && seed.bytes() == pristine);
    check(unlink(seed.path) == 0);
    File fallback;
    check(!checkpoint::Archive{}.save(fallback.path,{},changed,seed.path));
    check(fallback.bytes() == outputs.back().bytes());
    for (size_t i=0; i<cases.size(); ++i) {
        Bytes restored(cases[i].size());
        checkpoint::Archive{}.load(outputs[i].path,{},[&](auto& ar) { ar.bytes(restored.data(),restored.size()); });
        check(restored == cases[i]);
    }
}

void save(File& f, ScopedRegisterHistory& history, uint32_t serial, uint64_t count, bool store = true) {
    checkpoint::Archive{}.save(f.path, {}, [&](auto& ar) { history.checkpoint(ar, store, serial, count); });
}

void load(File& f, ScopedRegisterHistory& history, uint32_t serial, uint64_t count, bool store = true) {
    checkpoint::Archive{}.load(f.path, {}, [&](auto& ar) { history.checkpoint(ar, store, serial, count); });
}

// The register observer must resolve all packets from the supplied capture.
struct NoGuest final : cpu::Engine {
    cpu::GuestMemory& memory() override { std::abort(); }
    void map(uint64_t, uint64_t, unsigned) override { std::abort(); }
    void write(uint64_t, std::span<const uint8_t>) override { std::abort(); }
    void read(uint64_t, std::span<uint8_t>) override { std::abort(); }
    unsigned create(cpu::Registers) override { std::abort(); }
    void set_r11(unsigned, uint64_t) override { std::abort(); }
    cpu::Exit run(unsigned, uint64_t, std::chrono::steady_clock::time_point, uint64_t) override { std::abort(); }
    bool began_execution() const override { return false; }
    void cancel() override { std::abort(); }
};

struct Fixture {
    NoGuest engine;
    services::ScopedMap mappings;
    services::ScopedShader shaders;

    void submit(ScopedRegisterHistory& history, uint32_t sequence,
                std::vector<uint32_t> words = {0x80000000}, std::vector<gpu::Resource> resources = {}) {
        gpu::SubmissionCapture capture{gpu::Origin::live, 1, sequence, 0x7000,
                                       {0x30000, std::move(words)}, {}, {}, std::move(resources)};
        history.submit(engine, mappings, shaders, capture);
    }
};

void inherited(const ScopedRegisterHistory& history, uint32_t reg) {
    gpu::IndexedQueue queue;
    if (reg < 0x3000) queue.steps.emplace_back(gpu::GridStep{});
    else queue.steps.emplace_back(gpu::IndexedDrawStep{});
    try { history.check_defaults(queue); }
    catch (const gpu::Error& e) {
        check(std::string_view(e.reason) == "inherited_offscreen_state" && e.address == reg);
        return;
    }
    throw std::runtime_error("lost inherited register");
}

void roundtrip(Fixture& fixture) {
    ScopedRegisterHistory history(true, true);
    fixture.submit(history, 1, {0xc0016900, 0x81, 42, 0xc0031068, 3, 0, 0, 0,
                                0xc0017900, 0x24b, 8, 0xc0017600, 0x204, 1});
    File first, second;
    rejected([&] { save(first, history, 1, 1); });
    history.retire();
    // Suspends consume queue positions independently of the retirement count.
    save(first, history, 2, 1);
    ScopedRegisterHistory restored(true, true);
    load(first, restored, 2, 1);
    save(second, restored, 2, 1);
    check(first.bytes() == second.bytes());
    fixture.submit(restored, 3, {0xc0011068, 2, 0, 0xc0017900, 0x24b, 0});
    inherited(restored, 0xc24b);
    inherited(restored, 0x2e04);
    restored.retire();
    fixture.submit(restored, 4);
    inherited(restored, 0xa081);

    ScopedRegisterHistory wrong(true, true);
    rejected([&] { load(first, wrong, 3, 1); });
    rejected([&] { load(first, wrong, 2, 2); });
    load(first, wrong, 2, 1, false);

    // The ordinary archive checksum covers the new bytes too.
    std::fstream corrupt(first.path, std::ios::in | std::ios::out | std::ios::binary);
    corrupt.seekp(32);
    corrupt.put('X');
    corrupt.close();
    rejected([&] { load(first, wrong, 2, 1); });
}

void branches(Fixture& fixture) {
    ScopedRegisterHistory history(true, true);
    const std::array<uint32_t, 3> words{0xc0016900, 0x206, 0};
    gpu::Resource nested{0x20000, std::vector<uint8_t>(sizeof(words))};
    std::memcpy(nested.bytes.data(), words.data(), sizeof(words));
    fixture.submit(history, 1, {0xc0023f01, 0x20000, 0, 0x0f200003}, {nested});
    history.retire();
    File file;
    save(file, history, 1, 1);
    ScopedRegisterHistory restored(true, true);
    load(file, restored, 1, 1);
    fixture.submit(restored, 2);
    inherited(restored, 0xa206); // Only the taken path disagrees with defaults.
}

void conditional_indirect(Fixture& fixture) {
    using Words = std::vector<uint32_t>;
    auto resource = [](gpu::Address address, const Words& words) {
        gpu::Resource result{address, std::vector<uint8_t>(words.size() * 4)};
        std::memcpy(result.bytes.data(), words.data(), result.bytes.size());
        return result;
    };
    // Neither the comparison address nor the else target is readable.
    const Words branch{0xc00c3f00, 1, 0x50000, 0, 0, 0, 0, 0,
                       0x20003, 0xabcd0010, 0x0f200003, 0x60000, 0, 3};
    const auto selected = gpu::decode_conditional_indirect(branch);
    check(selected && selected->address == 0x1000020000ull && selected->words == 3);
    check(!gpu::decode_conditional_indirect(std::span(branch).first(13)));
    const auto target = resource(selected->address, {0xc0016900, 0x206, 7});
    {
        Words guarded{0xc0032200, 0x50000, 0, 0, 14};
        guarded.insert(guarded.end(), branch.begin(), branch.end());
        gpu::SubmissionCapture capture{gpu::Origin::live, 1, 1, 0x7000,
                                       {0x30000, guarded}, {}, {}, {target, resource(0x50000, {1})}};
        ScopedResourceState state;
        bool refused = false;
        try { (void)capture_resources(fixture.engine, fixture.mappings, capture, fixture.shaders, &state); }
        catch (const gpu::Error& e) {
            refused = std::string_view(e.reason) == "unsupported_conditional_indirect" && e.offset == 5;
        }
        check(refused && state.paths.front().cx.empty());
    }
    for (uint32_t mode : {1, 2}) {
        auto segment = branch;
        segment[1] = mode;
        segment.insert(segment.end(), {0xc0016900, 0x206, 0x43f});
        gpu::SubmissionCapture capture{gpu::Origin::live, 1, 1, 0x7000,
                                       {0x30000, segment}, {}, {}, {target}};
        ScopedResourceState state;
        const auto reads = capture_resources(fixture.engine, fixture.mappings, capture, fixture.shaders, &state);
        check(reads.missing.empty() && state.paths.size() == 1 && state.paths[0].cx.at(0x206) == 7);
        ScopedRegisterHistory history(true, true);
        fixture.submit(history, 1, segment, {target});
        history.retire();
        fixture.submit(history, 2);
        inherited(history, 0xa206);
    }
    {
        // Replace only the called segment. Its caller must resume.
        auto segment = branch;
        segment.insert(segment.end(), {0xc0016900, 0x206, 0x43f});
        ScopedRegisterHistory history(true, true);
        fixture.submit(history, 1, {0xc0023f00, 0x40000, 0, uint32_t(segment.size()),
                                    0xc0017600, 0x204, 1}, {resource(0x40000, segment), target});
        history.retire();
        fixture.submit(history, 2);
        inherited(history, 0xa206);
        inherited(history, 0x2e04);
    }
    {
        auto empty = branch;
        empty[10] = 0;
        empty.insert(empty.end(), {0xc0016900, 0x206, 7});
        ScopedRegisterHistory history(true, true);
        fixture.submit(history, 1, empty);
        history.retire();
        fixture.submit(history, 2);
        inherited(history, 0xa206);
    }
    auto denied = [&](const Words& packet, std::vector<gpu::Resource> resources = {}) {
        ScopedRegisterHistory history(true, true);
        fixture.submit(history, 1, packet, std::move(resources));
        try { history.check_defaults({}); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "missing_offscreen_queue_history");
            return;
        }
        throw std::runtime_error("invalid conditional IB accepted");
    };
    for (auto [slot, value] : {std::pair{1u, 0u}, {1u, 3u}, {1u, 0x301u}, {0u, 0xc00c3f01u}}) {
        auto invalid = branch;
        invalid[slot] = value;
        check(!gpu::decode_conditional_indirect(invalid));
        denied(invalid, {target});
    }
    denied(branch); // missing target
    auto cycle = branch;
    cycle[10] = uint32_t(cycle.size());
    denied(cycle, {resource(selected->address, cycle)});
}

void legacy(Fixture& fixture) {
    File legacy, ordinary;
    checkpoint::Archive{}.save(legacy.path, {}, [](auto&) {});
    ScopedRegisterHistory startup(true, true);
    save(ordinary, startup, 0, 0, false);
    check(legacy.bytes() == ordinary.bytes());
    load(legacy, startup, 0, 0);
    fixture.submit(startup, 1);
    startup.check_defaults({});
    for (auto [serial, count] : {std::pair{0,1}, {1,0}, {1,1}}) {
        ScopedRegisterHistory late(true, true);
        load(legacy, late, serial, count);
        fixture.submit(late, serial+1);
        bool denied = false;
        try { late.check_defaults({}); }
        catch (const std::runtime_error& e) { denied = std::string_view(e.what()) == "missing_offscreen_queue_history"; }
        check(denied);
        File invalid;
        rejected([&] { save(invalid, late, serial, count); });
    }
}

void adjacent_depth_fill(Fixture& fixture) {
    constexpr uint64_t limit = uint64_t{1} << 48;
    constexpr size_t page = 32 * 1024, cap = 128 * 1024 * 1024;
    ScopedRegisterHistory history(true,true), restored(true,true);
    fixture.submit(history,1);
    history.depth_fill = gpu::BufferRange{limit-cap,cap};
    File file;
    rejected([&] { save(file,history,1,1); }); // still pending
    history.retire();
    rejected([&] { save(file,history,0,1); });
    rejected([&] { save(file,history,1,0); });
    rejected([&] { save(file,history,1,1,false); });
    rejected([&] {
        checkpoint::Archive{}.save(file.path,{},[&](auto& ar) {
            history.checkpoint(ar,true,1,1,true); // missing compute visitor
        });
    });
    save(file,history,1,1);
    rejected([&] { load(file,restored,1,1,false); });
    rejected([&] { load(file,restored,1,2); });
    load(file,restored,1,1);
    check(restored.depth_fill && restored.depth_fill->address == limit-cap && restored.depth_fill->bytes == cap);
    for (auto r : {gpu::BufferRange{0,page}, {page,0}, {page+1,page}, {page,page+1},
                   {page,cap+page}, {limit-page,2*page}, {uint64_t{0}-page,page}}) {
        history.depth_fill = r;
        File invalid;
        rejected([&] { save(invalid,history,1,1); });
        // Valid archive digest, malformed handoff. Keep the previous proof intact on failure.
        checkpoint::Archive{}.save(invalid.path,{},[&](auto& ar) {
            uint32_t words[] = {0x48524753,3,1,1,0,1,0,0,0};
            ar.bytes(words,sizeof(words));
            bool saved{};
            uint64_t size = r.bytes;
            ar(saved,r.address,size);
        });
        rejected([&] { load(invalid,restored,1,1); });
        check(restored.depth_fill && restored.depth_fill->address == limit-cap);
    }
    history.depth_fill.reset();
    File v1, legacy;
    save(v1,history,1,1);
    load(v1,restored,1,1);
    check(!restored.depth_fill);
    save(legacy,history,0,0,false);
    load(file,restored,1,1);
    load(legacy,restored,0,0);
    check(!restored.depth_fill);
}

void pending_depth_fill() {
    ScopedRegisterHistory history(true,true), restored(true,true);
    constexpr size_t page = 32 * 1024;
    history.depth_fill = gpu::BufferRange{4*page,page};
    uint32_t payload = 47;
    auto visit = [&](auto& ar) {
        auto& h = ar.loading() ? restored : history;
        h.checkpoint(ar,true,1,2,!ar.loading(),[&] { ar(payload); });
    };
    File file;
    checkpoint::Archive{}.save(file.path,{},visit);
    rejected([&] { load(file,restored,1,2); }); // no compute visitor
    rejected([&] {
        checkpoint::Archive{}.load(file.path,{},[&](auto& ar) {
            restored.checkpoint(ar,false,1,2,false,[] { std::abort(); });
        });
    });
    payload = 0;
    checkpoint::Archive{}.load(file.path,{},visit);
    check(payload == 47 && restored.depth_fill && restored.depth_fill->address == 4*page &&
          restored.depth_fill->bytes == page);

    // Independent v4 wire order with a valid digest. The compute visitor
    // must see its own word before the malformed fill is rejected.
    File invalid;
    checkpoint::Archive{}.save(invalid.path,{},[&](auto& ar) {
        uint32_t words[] = {0x48524753,4,1,2,0,1,0,0,0};
        ar.bytes(words,sizeof(words));
        bool saved{};
        uint32_t wait = 91;
        uint64_t address = page+1, bytes = page;
        ar(saved,wait,address,bytes);
    });
    rejected([&] { checkpoint::Archive{}.load(invalid.path,{},visit); });
    check(payload == 91 && restored.depth_fill && restored.depth_fill->address == 4*page);
}

void malformed() {
    // Recompute a valid outer SHA-256 so these failures test the decoder.
    auto invalid = [](std::vector<uint32_t> words, std::vector<uint8_t> tail = {0}) {
        File f;
        checkpoint::Archive{}.save(f.path, {}, [&](auto& ar) {
            ar.bytes(words.data(), words.size() * 4);
            ar.bytes(tail.data(), tail.size());
        });
        ScopedRegisterHistory restored(true, true);
        rejected([&] { load(f, restored, 1, 1); });
    };
    constexpr uint32_t tag = 0x48524753;
    invalid({tag+1,1,1,1,0,1,0,0,0});
    invalid({tag,2,1,1,0,1,0,0,0});
    invalid({tag,1,1,1,0,0}, {});
    invalid({tag,1,1,1,0,9});
    invalid({tag,1,1,1,0,1,1025});
    invalid({tag,1,1,1,0,1,1,0x400,0,0,0});
    invalid({tag,1,1,1,0,1,2,1,0,1,1,0,0});
    invalid({tag,1,1,1,0,1,2,2,0,1,1,0,0});
    invalid({tag,1,1,1,0,1,0,0,0}, {}); // missing saved flag
    invalid({tag,1,1,1,0,1,0,0,0}, {2}); // noncanonical bool
    invalid({tag,1,1,1,0,1,0,0,0}, {0,0}); // trailing byte
    invalid({tag,1,1,1,0,2,0,0,0}, std::vector<uint8_t>(14)); // duplicate paths
}
}

int main() try {
    compact_archive();
    seeded_archive();
    for (uint8_t tag : {3, 4}) { // Truncated async banks and unknown version.
        File bad;
        ScopedQueueRegisters regs;
        checkpoint::Archive{}.save(bad.path, {}, [&](auto& ar) {
            ar(regs.words, tag, regs.present, regs.pixel, regs.pixel_present, regs.vertex, regs.vertex_present);
        });
        rejected([&] { checkpoint::Archive{}.load(bad.path, {}, [&](auto& ar) { ar(regs); }); });
    }
    for (bool first : {false, true}) {
        File old, v2, current;
        ScopedQueueRegisters regs;
        regs.present[0] = first;
        regs.present[15] = true;
        std::array<uint32_t,20> ps{};
        std::array<uint32_t,8> vs{};
        std::array<bool,20> ps_set{};
        std::array<bool,8> vs_set{};
        ps.back() = 91;
        ps_set.back() = vs_set.back() = true;
        uint32_t tail = 44;
        checkpoint::Archive{}.save(old.path, {}, [&](auto& ar) {
            ar(regs.words, regs.present, ps, ps_set, vs, vs_set, tail);
        });
        regs.pixel_present.fill(true);
        regs.vertex.fill(17);
        auto restore = [&](File& file) {
            tail = 0;
            checkpoint::Archive{}.load(file.path, {}, [&](auto& ar) { ar(regs, tail); });
            check(tail == 44 && regs.present[0] == first && regs.present[15]);
            check(regs.pixel_present[19] && regs.pixel[19] == 91 &&
                  regs.vertex_present[7] && !regs.vertex[7]);
        };
        regs.present[0] = !first;
        regs.present[15] = false;
        restore(old);
        check(!regs.pixel_present[20] && !regs.vertex_present[8] && !regs.vertex[31]);
        regs.vertex_present[31] = regs.pixel_present[31] = true;
        regs.vertex[31] = 88;
        uint8_t version = 2;
        checkpoint::Archive{}.save(v2.path, {}, [&](auto& ar) {
            ar(regs.words,version,regs.present,regs.pixel,regs.pixel_present,regs.vertex,regs.vertex_present,tail);
        });
        regs.async.front().present[0] = true;
        regs.async.back().words[15] = 99;
        restore(v2);
        check(!regs.async.front().present[0] && !regs.async.back().words[15]);
        regs.async.front().present[0] = regs.async.back().present[15] = true;
        regs.async.front().words[0] = 31;
        regs.async.back().words[15] = 97;
        checkpoint::Archive{}.save(current.path, {}, [&](auto& ar) { ar(regs, tail); });
        regs = {};
        restore(current);
        check(regs.async.front().present[0] && regs.async.front().words[0] == 31 &&
              regs.async.back().present[15] && regs.async.back().words[15] == 97);
        check(regs.vertex_present[31] && regs.vertex[31] == 88 &&
              regs.pixel_present[31] && !regs.pixel[31]);
    }
    {
        ScopedRegisterHistory history(true,true);
        File file;
        uint32_t payload = 47;
        auto visit = [&](auto& ar) {
            history.checkpoint(ar, true, 0, 0, !ar.loading(), [&] { ar(payload); });
        };
        checkpoint::Archive{}.save(file.path, {}, visit);
        rejected([&] { load(file,history,0,0); });
        rejected([&] { load(file,history,0,0,false); });
        payload = 0;
        history.depth_fill = gpu::BufferRange{32768,32768};
        checkpoint::Archive{}.load(file.path, {}, visit);
        check(payload == 47 && !history.depth_fill);
        File legacy;
        save(legacy,history,0,0);
        payload = 99;
        checkpoint::Archive{}.load(legacy.path, {}, visit);
        check(payload == 99);
    }
    malformed();
    Fixture fixture;
    adjacent_depth_fill(fixture);
    pending_depth_fill();
    legacy(fixture);
    roundtrip(fixture);
    {
        ScopedRegisterHistory history(true,true);
        fixture.submit(history,1,{0xc0017600,8,0x1234,0xc0031068,3,0,0,0});
        history.retire();
        fixture.submit(history,2,{0xc0011068,2,0});
        try { history.check_depth_entry(); return 1; }
        catch (const gpu::Error& e) { check(std::string_view(e.reason) == "unproven_depth_shader_state"); }
        history.retire();
        fixture.submit(history,3);
        history.check_depth_entry(); // PS alone does not imply a nested context.
    }
    branches(fixture);
    conditional_indirect(fixture);
    for (bool pop : {true,false}) {
        ScopedRegisterHistory history(true,true);
        if (pop) fixture.submit(history,1,{0xc0001200,2});
        else fixture.submit(history,1,{0xc0001200,1,0xc0001200,3});
        history.retire();
        File file;
        rejected([&] { save(file,history,1,1); });
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
