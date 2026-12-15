#include "runtime/agc_draw_inputs.hpp"
#include "../gpu/filter_submission.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5;
using namespace gpu;
using services::DirectMemory;
constexpr Address base = DirectMemory::base, page = 16384, scratch = 0x80000;
constexpr Address parameters = base + page - 8, constants = base + 0x1000;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

// Generate registered shader records in memory. Relocate only the indirect
// scalar loads, including inherited bindings after each draw restart.
SubmissionCapture fixture(bool filter, Address pair = parameters) {
    auto c = observed_fixture();
    if (filter) set_filter_submission(c,FilterAxis::horizontal);
    c.origin = Origin::live;
    c.queue_id = 4;
    c.sequence = 17;
    for (auto& r : c.resources) {
        if (r.address == 0x12000) r.address = base;
        if (r.address == 0x13000) r.address = base+8;
        if (r.address == 0x14000) r.address = base+16;
        if (r.address == 0x15570 || r.address == 0x15584) r.address += constants-0x15000;
        if (r.address == 0x16000) r.address = pair;
        if (r.address != 0x30000 && r.address != 0x33000 && r.address != 0x36000) continue;
        for (size_t pos = 0; pos+8 <= r.bytes.size(); pos += 8) {
            Word reg, value;
            std::memcpy(&reg,r.bytes.data()+pos,4);
            switch (reg) {
            case 0x96: value = base; break;
            case 0x8c: value = base+8; break;
            case 0x90: value = base+16; break;
            case 0x18: value = constants; break;
            case 0x1c: value = Word(pair); break;
            default: continue;
            }
            std::memcpy(r.bytes.data()+pos+4,&value,4);
        }
    }
    std::erase_if(c.resources,[&](const Resource& r) {
        return filter && (r.address == pair || r.address == constants+0x570);
    });
    return c;
}

struct Paused {
    std::unique_ptr<cpu::Engine> engine = cpu::unicorn();
    DirectMemory direct;
    Paused() {
        engine->map(scratch,page,6);
        for (Address physical : {0u,16384u,32768u}) {
            auto& memory = engine->memory();
            direct.allocate(memory,page,page,12,scratch);
            check(!direct.gpu_contains(base+physical,4) && !direct.gpu_contains(8,4),
                  "unmapped allocation authorized");
            engine->write(scratch+8,std::array<uint8_t,8>{});
            const bool cpu_only = physical == 2*page;
            direct.map_named(memory,scratch+8,page,cpu_only ? 2 : 0x32,0,physical,page,scratch+16,
                [&](Address address, auto data) { engine->map(address,data.size(),6); },cpu_only);
        }
        check(direct.mapped(base,page) && !direct.mapped(base+4,8) && !direct.mapped(base,2*page),
              "whole mapping check changed");
        check(direct.gpu_contains(base,page) && direct.gpu_contains(parameters,8) &&
              direct.gpu_contains(base+page,4), "valid subrange rejected");
        check(!direct.gpu_contains(base,0) && !direct.gpu_contains(base-1,2) &&
              !direct.gpu_contains(base+page-4,8) && !direct.gpu_contains(base,2*page) &&
              !direct.gpu_contains(UINT64_MAX-3,8) && !direct.gpu_contains(base,UINT64_MAX),
              "invalid subrange authorized");
        check(direct.cpu_contains(base+2*page,4) && !direct.gpu_contains(base+2*page,4),
              "CPU-only mapping authorized");
    }

    SubmissionCapture strip(const SubmissionCapture& original) {
        auto c = original;
        std::erase_if(c.resources,[&](const auto& r) {
            if (r.address < base || r.address >= base+page) return false;
            engine->write(r.address,r.bytes);
            return true;
        });
        return c;
    }

    void reject(const SubmissionCapture& c, std::string_view reason, Address address = 0) {
        const auto saved = c;
        try {
            (void)runtime::capture_agc_draw_inputs(*engine,direct,c);
        } catch (const Error& e) {
            if (e.reason != reason || (address && address != e.address)) throw;
            check(c == saved,"failed staging modified input");
            return;
        }
        throw std::runtime_error("invalid scalar capture accepted");
    }
};
}

int main() try {
    Paused paused;
    auto& engine = *paused.engine;
    auto original = fixture(false);
    auto missing = paused.strip(original);
    paused.reject(missing,"draw_input_not_visible",base);
    paused.reject(original,"draw_input_not_visible",base);
    engine.protect_data(base,page,6);
    paused.reject(fixture(false,base+page),"draw_input_not_visible",base+page);
    engine.protect_data(base+page,page,6);
    check(engine.gpu_readable(base+page-4,8),"adjacency control");
    for (Address address : {base+page-4, base+page*2}) {
        auto misplaced = fixture(false,address);
        paused.reject(misplaced,"unowned_draw_input",address);
        std::erase_if(misplaced.resources,[&](const auto& r){ return r.address == address; });
        paused.reject(misplaced,"unowned_draw_input",address);
    }
    auto bad = missing;
    bad.origin = Origin::generated;
    paused.reject(bad,"expected_live_submission");
    bad = missing;
    std::erase_if(bad.resources,[](const auto& r){ return r.address == 0x300050000; });
    paused.reject(bad,"missing_fragment_header");

    // GPU-visible pages cannot authorize a read for a different session.
    try {
        (void)runtime::capture_agc_draw_inputs(engine,DirectMemory{},original);
        throw std::runtime_error("non-owned present scalars accepted");
    } catch (const Error& e) {
        if (std::string_view(e.reason) != "unowned_draw_input") throw;
    }
    for (bool filter : {false,true}) {
        original = fixture(filter);
        missing = paused.strip(original);
        const auto saved = missing;
        const auto result = runtime::capture_agc_draw_inputs(engine,paused.direct,missing);
        check(missing == saved && result.resources.size() == original.resources.size(),"incorrect staging");
        for (const auto& r : original.resources)
            check(std::ranges::find(result.resources,r) != result.resources.end(),"wrong captured range");
        check(decode_submission(encode_submission(result)) == result,"roundtrip failed");
        check(runtime::capture_agc_draw_inputs(engine,paused.direct,result) == result,
              "existing active ranges duplicated");
        auto normalized = result;
        normalized.resources = original.resources;
        check(normalized == original,"capture metadata changed");

        // A one-byte change in the high selector is stale even when every
        // scalar was captured. No previously checked input is trusted.
        engine.write(base+7,std::array<uint8_t,1>{1});
        paused.reject(result,"stale_draw_input",base);
        engine.write(base+7,std::array<uint8_t,1>{0});

        // A wider existing snapshot supplies only the active scalar. Its
        // unrelated padding is not another authorization to inspect memory.
        const Address active = constants + (filter ? 0x584 : 0x570);
        auto it = std::ranges::find(result.resources,active,&Resource::address);
        check(it != result.resources.end() && it->bytes.size() == 4,"missing scalar");
        Resource padded{active-4,std::vector<uint8_t>(12,0xcd)};
        std::memcpy(padded.bytes.data()+4,it->bytes.data(),4);
        missing.resources.push_back(padded);
        auto restored = runtime::capture_agc_draw_inputs(engine,paused.direct,missing);
        check(std::ranges::find(restored.resources,padded) != restored.resources.end(),"padding changed");
        engine.write(active+3,std::array<uint8_t,1>{0xff});
        paused.reject(missing,"stale_draw_input",active);
        paused.reject(result,"stale_draw_input",active);
    }
    check(!engine.began_execution(),"capture ran guest code");
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::cerr << e.what() << '\n';
    return 1;
}
