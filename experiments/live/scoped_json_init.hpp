#pragma once
#include "scoped_comparator.hpp"
#include "services/scoped_json_resources.hpp"
#include "ps5/loader.hpp"

namespace ps5::runtime::live_profile {
// The guest allocator can call other services. Dispatch through a checked
// SysV thunk on the same guest thread, preserving the outer service RET.
class ScopedJsonInit : private ScopedComparator {
    using Resources = services::ScopedJsonResources;
    enum class Phase { allocate, notify, discard_tree, release };
    struct Call {
        cpu::Engine* engine;
        const loader::Mapping* image;
        unsigned thread;
        uint64_t sp, fs, caller, stub, parameter;
        std::string_view nid;
        Phase phase{};
        unsigned slot{}, release{};
        uint32_t result{};
    };
    Resources resources;
    std::optional<Call> pending;
    services::ScopedPosix local;
    services::ScopedPosix& posix;

    static constexpr std::array<uint8_t,31> thunk{
        0x48,0x83,0xec,0x30,         // sub rsp,48
        0x48,0x8b,0x3c,0x24,         // mov rdi,[rsp]
        0x48,0x8b,0x74,0x24,0x08,    // mov rsi,[rsp+8]
        0x48,0x8b,0x54,0x24,0x10,    // mov rdx,[rsp+16]
        0x48,0x8b,0x4c,0x24,0x18,    // mov rcx,[rsp+24]
        0xff,0xd0,                   // call rax
        0x48,0x83,0xc4,0x28,         // add rsp,40
        0xcc,0xc3
    };
    static uint64_t link(uint64_t stub) { return stub + 25; }
    static uint64_t word(cpu::GuestMemory& memory, uint64_t at) {
        if (!at || at > UINT64_MAX-7) throw std::runtime_error("invalid_json_memory");
        return read(memory,at,"invalid_json_memory");
    }
    void invoke(Call& c, unsigned index, uint64_t arg) {
        auto& memory = c.engine->memory();
        const auto allocator = resources.params[0], user = resources.params[1];
        const auto table = word(memory,allocator);
        if (!table || table > UINT64_MAX-39) throw std::runtime_error("invalid_json_callback_target");
        const auto target = word(memory,table + index*8);
        if (!target || target < c.image->bias ||
            !std::ranges::any_of(c.image->module.segments,[&](const auto& seg) {
                return (seg.flags & 3) == 1 && target-c.image->bias >= seg.vaddr &&
                       target-c.image->bias-seg.vaddr < seg.filesz;
            })) throw std::runtime_error("invalid_json_callback_target");
        const bool notify = index == 4;
        const std::array<uint64_t,6> frame{allocator,notify ? Resources::oom : arg,
                                            notify ? arg : user,notify ? user : 0,0,c.stub};
        if (memory.write(c.sp-40,std::bit_cast<std::array<uint8_t,48>>(frame)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_json_callback_stack");
        c.engine->set_rax(c.thread,target);
    }
    void release(Call& c) {
        c.phase = Phase::release;
        while (resources.skip_release(c.release)) ++c.release;
        c.slot = resources.release_slot(c.release);
        resources.before_free(c.engine->memory(),posix,c.slot);
        invoke(c,3,resources.blocks[c.slot]);
    }
    void finish(Call& c, services::ScopedJson& json, uint32_t result) {
        auto& memory = c.engine->memory();
        if (memory.write(c.sp,std::bit_cast<Word>(c.caller)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_json_callback_stack");
        if (!result) json.publish_legacy(memory,resources.self,c.phase != Phase::release);
        if (result || c.phase == Phase::release) resources = {};
        c.engine->set_rax(c.thread,result);
        pending.reset();
    }

public:
    ScopedJsonInit() : posix(local) {}
    explicit ScopedJsonInit(services::ScopedPosix& state) : posix(state) {}
    static constexpr uint64_t stop(uint64_t stub) { return stub + thunk.size()-2; }
    static void install(cpu::Engine& engine, uint64_t stub) {
        if (!stub || stub > UINT64_MAX-thunk.size()-1 || engine.began_execution())
            throw std::runtime_error("invalid_json_callback_stub");
        engine.write(stub,thunk);
        engine.write(stub+thunk.size(),std::array<uint8_t,1>{}); // immutable empty string
    }
    template<class A> void checkpoint(A& ar) { ar(resources); }
    bool active() const { return pending.has_value(); }
    bool active(unsigned thread) const { return pending && pending->thread == thread; }
    bool live() const { return resources.self != 0; }
    std::string_view nid() const {
        if (!pending) throw std::runtime_error("invalid_json_callback_return");
        return pending->nid;
    }
    bool accepts(unsigned thread, const cpu::Registers& r, uint64_t caller) const {
        return active(thread) && r.fs == pending->fs && r.rsp == pending->sp-48 && caller == link(pending->stub);
    }
    std::optional<uint64_t> begin(cpu::Engine& engine, unsigned thread, const cpu::Registers& r,
            uint64_t caller, uint64_t bottom, uint64_t top, uint64_t stub, const loader::Mapping& image,
            services::ScopedJson& json, std::string_view name, uint32_t sdk) {
        if (active()) throw std::runtime_error("nested_json_callback");
        const bool init = name == services::json_legacy_nid;
        auto& memory = engine.memory();
        if (init) {
            if (live()) return 0x80848111u;
            if (auto error = json.legacy_status(memory,r)) return error;
        } else {
            if (name != services::scoped_json_nids[6] && name != services::scoped_json_nids[8])
                throw std::runtime_error("unsupported_json_call");
            if (!live() || !json.owns(memory,r.rdi)) return name == services::scoped_json_nids[6] ? 0 : 0x80848110u;
            if (resources.self != r.rdi) throw std::runtime_error("invalid_json_initializer");
        }
        if (!valid_stack(r.rsp,bottom,top) || r.rsp-bottom < 48 || !stub ||
            stub > UINT64_MAX-thunk.size()-1 || !caller || word(memory,r.rsp) != caller ||
            Resources::overlaps(r.rdi,1,r.rsp-48,56))
            throw std::runtime_error("invalid_json_callback_stack");
        Call c{&engine,&image,thread,r.rsp,r.fs,caller,stub,r.rsi,
               init ? std::string_view(services::json_legacy_nid) :
               name == services::scoped_json_nids[6] ? services::scoped_json_nids[6] : services::scoped_json_nids[8]};
        if (init) {
            if (r.rsi > UINT64_MAX-23 || Resources::overlaps(r.rsi,24,r.rsp-48,56))
                throw std::runtime_error("invalid_json_memory");
            Resources next;
            next.self = r.rdi;
            next.modern = sdk >= 0x06000000 || (sdk >= 0x05508700 && sdk < 0x05510000);
            next.params = {word(memory,r.rsi),word(memory,r.rsi+8),0};
            resources = next;
            try { invoke(c,2,resources.size(0)); }
            catch (...) { resources = {}; throw; }
        } else release(c);
        pending = c;
        return std::nullopt;
    }
    bool resume(cpu::Engine& engine, unsigned thread, const cpu::Registers& r, uint64_t bottom, uint64_t top,
                services::ScopedJson& json) {
        if (!active(thread)) throw std::runtime_error("invalid_json_callback_return");
        auto& c = *pending;
        auto& memory = engine.memory();
        if (c.engine != &engine || r.fs != c.fs || r.rsp != c.sp || r.rip != stop(c.stub)+1 ||
            !valid_stack(c.sp,bottom,top) || c.sp-bottom < 48 || word(memory,c.sp) != c.stub ||
            word(memory,c.sp-48) != link(c.stub))
            throw std::runtime_error("invalid_json_callback_return");
        if (c.phase == Phase::release) {
            resources.blocks[c.slot] = 0;
            if (c.slot == Resources::text || c.slot == Resources::list || c.slot == Resources::tree)
                Resources::put(memory,resources.blocks[c.slot-1],uint64_t{});
            if (++c.release == std::size(Resources::releases)) {
                finish(c,json,c.result);
                return true;
            }
            release(c);
            return false;
        }
        if (c.phase == Phase::allocate) {
            if (!r.rax) {
                if (!c.slot) {
                    finish(c,json,Resources::oom);
                    return true;
                }
                c.phase = Phase::notify;
                invoke(c,4,resources.size(c.slot));
                return false;
            }
            if (!c.slot) resources.params[2] = word(memory,c.parameter+16);
            resources.allocated(memory,posix,c.slot,r.rax,c.stub+thunk.size(),c.parameter,c.sp);
        } else if (c.phase == Phase::notify && c.slot == Resources::root) {
            resources.before_free(memory,posix,Resources::tree);
            c.phase = Phase::discard_tree;
            invoke(c,3,resources.blocks[Resources::tree]);
            return false;
        } else if (c.phase == Phase::discard_tree) {
            resources.blocks[Resources::tree]=0;
            Resources::put(memory,resources.blocks[Resources::object],uint64_t{});
        } else if (c.slot == Resources::sentinel) {
            Resources::put(memory,resources.blocks[Resources::list],uint64_t{});
        }
        c.phase = Phase::allocate;
        do { ++c.slot; } while (c.slot < Resources::count && !resources.wanted(c.slot));
        if (c.slot < Resources::count) {
            invoke(c,2,resources.size(c.slot));
            return false;
        }
        if (!resources.required_ready() || (resources.modern && !resources.blocks[Resources::recovery])) {
            c.result = Resources::oom;
            release(c);
            return false;
        }
        finish(c,json,0);
        return true;
    }
};
}
