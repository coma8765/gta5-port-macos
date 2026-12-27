// Static x86-64 import references in the main executable. No guest execution.
#include "profile.hpp"
#include "scoped_providers.hpp"
#include "runtime/module_read.hpp"
#include "loader/module.hpp"
#include <capstone/capstone.h>
#include <iostream>
#include <map>
#include <memory>

using namespace ps5;
using Address = uint64_t;
struct Edge {
    Address pc, next, target;
    bool indirect, jump;
};

using namespace ps5::runtime::live_profile;

std::string route(const loader::Binding& b, bool scoped) {
    if (b.deferred) return "missing";
    if (!b.selected || b.decision != loader::BindingDecision::bound)
        throw std::runtime_error("unexpected binding");
    if (auto index = services::progression_index(b, b.value)) {
        const auto& entry = services::progression_imports[*index];
        if (entry.group == services::ProviderGroup::terminal) return "terminal";
        switch (entry.tier()) {
            case services::ProgressionTier::local: return "local";
            case services::ProgressionTier::adapted: return "adapted";
            case services::ProgressionTier::offline: return "offline";
        }
    }
    if (scoped) {
        for (auto& c : scoped_calls)
            if (c.pc == b.value) return c.terminal ? "terminal" : "scoped";
        if (b.value >= fallback_base && b.value < fallback_end) return "fallback";
    }
    return "primary";
}

int main(int argc, char** argv) try {
    if (argc != 2) throw std::runtime_error("usage: service_sites GAME_IMAGE");
    auto tree = content::open_tree(argv[1]);
    auto entry = content::describe(*tree).entry;
    auto budget = runtime::module_read_budget;
    auto bytes = runtime::read_planned_module(*tree, entry, budget);
    if (!bytes) throw std::runtime_error("missing entry");
    const auto module = loader::inspect(*bytes);
    const Address bias = module.elf_type == 2 ? 0 : 0x800000;
    std::map<Address, std::string> slots;
    for (auto& r : module.relocations) {
        if (r.plt && r.type == 7)
            slots.emplace(bias + r.vaddr, module.symbols.at(r.symbol).name);
    }
    if (slots.empty()) throw std::runtime_error("no JUMP_SLOT imports");
    auto libc = runtime::read_planned_module(*tree, "sce_module/libc.prx", budget);
    if (!libc) throw std::runtime_error("missing libc");
    services::NativeObjects objects(*libc, object_base);
    std::map<Address, std::string> routes[2];
    for (bool scoped : {false, true}) {
        auto options = scoped ? scoped_profile(&objects) : profile(Through::launch, true, true, true);
        auto remaining = runtime::module_read_budget;
        const auto plan = loader::plan_typed(entry, [&](std::string_view path) {
            return runtime::read_planned_module(*tree, path, remaining);
        }, options);
        if (!plan.blockers.empty()) throw std::runtime_error(plan.blockers.front());
        for (const auto& binding : plan.bindings) {
            if (binding.type != 7) continue;
            if (slots.at(binding.target) != binding.symbol) throw std::runtime_error("slot mismatch");
            routes[scoped].emplace(binding.target, route(binding, scoped));
        }
    }
    csh handle{};
    if (cs_open(CS_ARCH_X86, CS_MODE_64, &handle) != CS_ERR_OK ||
        cs_option(handle, CS_OPT_DETAIL, CS_OPT_ON) != CS_ERR_OK)
        throw std::runtime_error("capstone initialization failed");
    auto release = [](cs_insn* ptr) { cs_free(ptr, 1); };
    std::unique_ptr<cs_insn, decltype(release)> ins(cs_malloc(handle), release);
    if (!ins) throw std::bad_alloc();
    std::vector<Edge> edges;
    size_t skipped = 0;
    for (auto& s : module.segments) {
        if (!(s.flags & 1) || !s.filesz) continue;
        if (s.offset > bytes->size() || s.filesz > bytes->size() - s.offset)
            throw std::runtime_error("invalid executable segment");
        const uint8_t* data = bytes->data() + s.offset;
        size_t remaining = s.filesz;
        Address pc = bias + s.vaddr;
        while (remaining) {
            if (!cs_disasm_iter(handle, &data, &remaining, &pc, ins.get())) {
                ++skipped;
                ++data;
                ++pc;
                --remaining;
                continue;
            }
            bool jump = ins->id == X86_INS_JMP;
            if (!jump && ins->id != X86_INS_CALL) continue;
            const auto& x = ins->detail->x86;
            if (x.op_count != 1) continue;
            const auto& op = x.operands[0];
            if (op.type == X86_OP_IMM)
                edges.push_back({ins->address, pc, Address(op.imm), false, jump});
            else if (op.type == X86_OP_MEM && op.mem.base == X86_REG_RIP &&
                     op.mem.index == X86_REG_INVALID && slots.contains(pc + op.mem.disp))
                edges.push_back({ins->address, pc, pc + op.mem.disp, true, jump});
        }
    }
    ins.reset();
    cs_close(&handle);
    // A RIP-relative jump through a slot is a possible import thunk.
    // Count incoming calls/jumps separately, never count the thunk as a caller.
    std::map<Address, Address> thunks;
    for (auto& e : edges)
        if (e.indirect && e.jump) thunks.emplace(e.pc, e.target);
    std::cerr << "slots=" << slots.size() << " jump_thunks=" << thunks.size()
              << " undecodable_bytes=" << skipped << '\n';
    std::cout << "slot,kind,pc,next,target,interactive,scoped,symbol\n" << std::hex;
    for (auto& [slot, symbol] : slots) {
        if (symbol.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+-#") !=
            std::string::npos) throw std::runtime_error("unexpected import name");
        std::cout << "0x" << slot << ",import,,,," << routes[0].at(slot) << ','
                  << routes[1].at(slot) << ',' << symbol << '\n';
    }
    for (auto& e : edges) {
        if (!e.indirect && !thunks.contains(e.target)) continue;
        auto slot = e.indirect ? e.target : thunks.at(e.target);
        auto kind = e.indirect ? (e.jump ? "thunk" : "call_slot") :
                                 (e.jump ? "jump_thunk" : "call_thunk");
        std::cout << "0x" << slot << ',' << kind << ",0x" << e.pc
                  << ",0x" << e.next << ",0x" << e.target
                  << ",,," << '\n';
    }
    return std::cout ? 0 : 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
