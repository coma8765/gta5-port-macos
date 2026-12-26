#include "scoped_offscreen_programs.hpp"
#include <cstring>
#include <iostream>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("offscreen program assertion at " + std::to_string(line));
}
constexpr uint32_t output = 0x100000, header = output + 256, code = 0x200000;
constexpr uint32_t page = 0x4000, flags = 0x12340000;
constexpr size_t allocation = 512, entry = 256;
}

int main() try {
    auto engine = cpu::unicorn();
    engine->map(output, page, 6);
    engine->map(code, page, 6);
    services::ScopedShader registry;
    gpu::SubmissionCapture capture{};
    auto owned = [](uint64_t address, size_t size, bool executable) {
        const auto base = executable ? code : header;
        return address >= base && address - base < page && size <= page - (address - base);
    };
    auto snapshot = [&](uint64_t addr, size_t bytes) {
        auto& r = capture.resources.emplace_back(gpu::Resource{addr,std::vector<uint8_t>(bytes)});
        check(engine->memory().read(addr,r.bytes) == cpu::CopyResult::ok);
    };
    auto stage = [&](uint32_t type, uint32_t reg) {
        const auto h = header + 256*type;
        const auto base = code + allocation*type;
        std::array<uint32_t,28> image{};
        image[0]=0x34333231; image[1]=0x18; image[8]=96-32;
        image[16]=sizeof(image); image[17]=allocation;
        image[22]=type<<16; image[23]=2;
        const auto high = type == 2 ? 0u : flags;
        image[24]=reg; image[25]=entry>>8; image[26]=reg+1; image[27]=high;
        engine->write(h,std::bit_cast<std::array<uint8_t,sizeof(image)>>(image));
        engine->write(base+entry,std::array<uint8_t,4>{0,0,0x81,0xbf});
        check(!registry.create(engine->memory(),output,h,base,owned));
        snapshot(h,sizeof(image));
        snapshot(base,allocation);
        auto& w = capture.commands.words;
        w.insert(w.end(),{0xc0027600,reg,uint32_t((base+entry)>>8),high});
    };
    stage(2,0xc8);
    stage(1,8);
    auto& w = capture.commands.words;
    w.insert(w.end(),{0xc0002f00,1,0xc0012600,0x300000,0,0xc0001300,6,
                      0xc0017a00,0x20000243,0x400,0xc0033500,6,0,6,0,
                      0xc0004600,0x407});
    stage(0,0x20c);
    const auto grid = w.size();
    w.insert(w.end(),{0xc0031500,2,2,1,0x41});
    auto reduce = [&] { return gpu::CommandReducer{}.reduce_indexed({w,{}},0x400000); };
    const auto queue = reduce();
    const auto draw = std::get<gpu::IndexedDrawStep>(queue.steps.front()).indices.draw_offset;
    auto verify = [&] { return verify_scoped_offscreen_programs(*engine,registry,capture,queue,owned); };
    auto reject = [&](auto run, std::string_view reason, size_t offset) {
        try { run(); }
        catch (const gpu::Error& e) {
            check(e.reason == reason && e.offset == offset);
            return;
        }
        throw std::runtime_error("accepted stale offscreen shader");
    };
    // Ownership alone is insufficient without GPU visibility of code.
    reject(verify,"unverified_offscreen_program",draw);
    engine->protect_data(code,page,6);
    const auto programs = verify();
    check(programs.size() == capture.resources.size());
    for (const auto& r : capture.resources) {
        check(programs.contains(r.address));
        const bool executable = r.address >= code;
        const auto offset = r.address == code || r.address == header ? grid : draw;
        reject([&] {
            verify_scoped_offscreen_programs(*engine,registry,capture,queue,
                [&](uint64_t a, size_t n, bool is_code) {
                    if (a != r.address) return owned(a,n,is_code);
                    check(is_code == executable && n == r.bytes.size());
                    return false;
                });
        },"unverified_offscreen_program",offset);
        // Byte zero is before the entry. The allocation prefix still matters.
        engine->write(r.address,std::array<uint8_t,1>{uint8_t(r.bytes.front()^1)});
        reject(verify,executable ? "changed_offscreen_program" : "unverified_offscreen_program",offset);
        engine->write(r.address,r.bytes);
    }
    capture.resources[0].bytes[72] ^= 1; // Structurally valid but changed metadata.
    reject(verify,"changed_offscreen_program",draw);
    capture.resources[0].bytes[72] ^= 1;
    capture.resources.back().bytes.back() ^= 1;
    reject(verify,"changed_offscreen_program",grid);
    capture.resources.back().bytes.back() ^= 1;
    // The captured header and command agree about HI, but the live pair differs.
    capture.resources[2].bytes[109] ^= 1;
    w[7] ^= 0x100;
    reject([&] { verify_scoped_offscreen_programs(*engine,registry,capture,reduce(),owned); },
           "unverified_offscreen_program",draw);
    capture.resources[2].bytes[109] ^= 1;
    w[7] ^= 0x100;
    verify();
    {
        // A taken depth call inherits a bound PS but clears the CX masks.
        // The child has no PS packet and the root has no draws of its own.
        auto depth = capture;
        using gpu::Word;
        constexpr Word predicate = 0x50000, child = 0x60000;
        auto add = [&](Word address, std::vector<Word> words) {
            auto& r = depth.resources.emplace_back(gpu::Resource{address,std::vector<uint8_t>(words.size()*4)});
            std::memcpy(r.bytes.data(),words.data(),r.bytes.size());
        };
        add(predicate,{1,0});
        add(0x70000,{0,0x60, 0x200,0, 0x202,0, 2,0, 0x10,0x183, 0x11,0x181,
                     0x12,0x4000, 0x14,0x4000, 0x13,0x6000, 0x15,0x6000,
                     0x1a,1, 0x1b,1, 0x1c,1, 0x1d,1});
        add(0x71000,{0xc8,w[2],0xc9,w[3]});
        add(0x72000,{0x242,17});
        add(child,{0xc0031068,3,0,0,0, 0xc0004600,0x2c,
                   0xc0039f00,0x70000,0,0x80000000,14,
                   0xc0036300,0x71000,0,0x80000000,2,
                   0xc0036400,0x72000,0,0x80000000,1,
                   0xc0002f00,1,0xc0012d00,3,2,0xc0011068,2,0});
        depth.commands.address = 0x40000;
        depth.queue_id = depth.sequence = 1;
        depth.commands.words = {0xc0027600,8,w[6],w[7],
            0xc0022000,0x31100,predicate,0,0xc0023f01,child,0,0x0f200000u | Word(depth.resources.back().bytes.size()/4),
            0xc0022000,0x1100,0,0};
        services::ScopedMap mappings;
        ScopedRegisterHistory history(true,true);
        history.submit(*engine,mappings,registry,depth);
        std::vector<gpu::Snapshot> memory;
        for (const auto& r : depth.resources) memory.push_back({r.address,r.bytes});
        const auto plan = gpu::plan_indexed_segments({depth.commands.words,memory},depth.commands.address);
        check(plan.depth_entries.size() == 1 && plan.draws == 0);
        const auto& q = plan.segments.front().queue;
        auto authenticate = [&] { return verify_scoped_offscreen_programs(*engine,registry,depth,q,owned,&plan); };
        reject(authenticate,"unsupported_depth_program",4);
        const std::array<Word,6> exports{0xbf900009,0xf8000941,0,0xf80008cf,0x03020100,0xbf810000};
        auto& primitive = depth.resources[1];
        std::memcpy(primitive.bytes.data()+entry,exports.data(),sizeof(exports));
        engine->write(primitive.address,primitive.bytes);
        auto verified = authenticate();
        check(verified.size() == 4);
        auto commit = [&] { check_scoped_depth_programs(depth,plan,verified,history); };
        commit();
        for (size_t i=0; i<4; ++i) {
            const auto address = depth.resources[i].address;
            check(verified.erase(address) == 1);
            reject(commit,"unverified_offscreen_program",4);
            verified.insert(address);
        }
        depth.resources[3].bytes[entry] ^= 1;
        reject(authenticate,"changed_offscreen_program",4);
        engine->write(primitive.address,capture.resources[1].bytes);
    }
    capture.resources.back().bytes.pop_back();
    reject(verify,"invalid_indexed_program",grid);
} catch (const gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
}
