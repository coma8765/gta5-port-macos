#include "loader/initializers.hpp"
#include "runtime/native_startup.hpp"
#include "runtime/startup.hpp"
#include "services/atexit.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace ps5::runtime {
namespace {
constexpr uint64_t page = 4096;
using Word = std::array<uint8_t, 8>;
static_assert(std::endian::native == std::endian::little);

void require(bool valid, const char* reason) {
    if (!valid) throw std::runtime_error(reason);
}

void verify_layout(const loader::Plan& plan) {
    require(plan.modules.size() == 1, "native_dependency_startup_unverified");
    const auto& m = plan.modules.front().module;
    require(!m.tls, "native_tls_template_unverified");
    require(m.init && !m.unsupported_preinit && !m.init_array_size,
            "native_initializers_unverified");
}

// Bounded reads of file-backed, immutable guest instructions, including
// execute-only text. Relative offsets are signed and independent of load bias.
std::span<const uint8_t> code(const loader::Module& m, std::span<const uint8_t> file,
                              uint64_t pc, size_t length) {
    for (const auto& s : m.segments) {
        if ((s.flags & 3) != 1 || pc < s.vaddr || length > s.filesz ||
            pc - s.vaddr > s.filesz - length) continue;
        require(s.offset <= file.size() && s.filesz <= file.size() - s.offset,
                "native_text_truncated");
        return file.subspan(s.offset + (pc - s.vaddr), length);
    }
    throw std::runtime_error("native_text_unverified");
}

uint64_t relative(std::span<const uint8_t> instruction, uint64_t next) {
    int32_t displacement;
    std::memcpy(&displacement, instruction.last(4).data(), 4);
    return next + displacement;
}

void write(cpu::Engine& engine, uint64_t address, std::span<const uint8_t> data) {
    require(engine.memory().write(address, data) == cpu::CopyResult::ok, "native_write_denied");
}
}

static NativePrefix import_call(const loader::Mapping& image, std::span<const uint8_t> file,
                                size_t offset) {
    const auto& m = image.module;
    auto call = code(m, file, m.entry + offset, 5);
    const uint64_t resume = m.entry + offset + 5;
    const auto plt = relative(call, resume);
    auto jump = code(m, file, plt, 6);
    require(jump[0] == 0xff && jump[1] == 0x25, "native_plt_unverified");
    const auto slot = relative(jump, plt + 6);
    require(std::ranges::count_if(m.relocations, [&](const auto& r) {
        return r.vaddr == slot && r.type == 7 && r.plt && !r.addend && r.symbol &&
               r.symbol < m.symbols.size() && !m.symbols[r.symbol].name.empty();
    }) == 1, "native_slot_unverified");
    return {image.bias + slot, image.bias + resume};
}

NativePrefix verify_native_prefix(const loader::Plan& plan, std::span<const uint8_t> file) {
    verify_layout(plan);
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    require(m.elf_type == 0xfe10 && m.abi == 0x209, "native_abi_unverified");
    code(m, file, *m.init, 1);

    // Narrow x86-64 startup profile. No branches, TLS references or other
    // memory accesses before the first call except the frame and argc.
    auto entry = code(m, file, m.entry, 50);
    auto expect = [&](size_t offset, std::initializer_list<uint8_t> bytes) {
        require(std::ranges::equal(entry.subspan(offset, bytes.size()), bytes),
                "native_entry_unverified");
    };
    expect(0, {0x55, 0x48, 0x89, 0xe5});       // Frame pointer.
    expect(4, {0x41, 0x57, 0x41, 0x56});       // Save R15 and R14.
    expect(8, {0x53, 0x50});                   // Save RBX and align for CALL.
    expect(10, {0x44, 0x8b, 0x37});            // argc = *(int32_t*)RDI
    expect(13, {0x48, 0x89, 0xf3});            // Preserve RSI callback.
    expect(16, {0x4c, 0x8d, 0x7f, 8});         // argv = RDI + 8
    expect(20, {0xe8});
    // The entry stub forwards the callback and invokes DT_INIT itself.
    // Check ownership without treating any later call as qualified to run.
    expect(25, {0x48, 0x89, 0xdf});
    expect(28, {0xe8});
    expect(33, {0x48, 0x8d, 0x3d});
    expect(40, {0xe8});
    expect(45, {0xe8});
    const auto target = relative(entry, m.entry + entry.size());
    require(target < m.entry || target >= m.entry + entry.size(), "native_init_owner_unverified");
    const auto steps = loader::initializer_plan(plan, target);
    require(steps.front().owner == loader::InitializerOwner::entry, "native_init_owner_unverified");
    for (size_t end : {25, 33, 45})
        require(relative(entry.first(end), m.entry + end) != target, "duplicate_initializer");
    return import_call(image, file, 20);
}

NativePrefix verify_callback_prefix(const loader::Plan& plan, std::span<const uint8_t> file) {
    const auto first = verify_native_prefix(plan, file);
    const auto next = import_call(plan.modules.front(), file, 28);
    require(next.slot != first.slot, "native_callback_slot_alias");
    const auto binding = std::ranges::find(plan.bindings, next.slot, &loader::Binding::target);
    require(binding != plan.bindings.end() && binding->module == plan.modules.front().name &&
            binding->type == 7 && binding->deferred &&
            binding->decision == loader::BindingDecision::deferred,
            "native_callback_not_deferred");
    return next;
}

AtexitPrefix verify_atexit_prefix(const loader::Plan& plan, std::span<const uint8_t> file) {
    const auto first = verify_native_prefix(plan, file);
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    const auto second = import_call(image, file, 28);
    const auto third = import_call(image, file, 40);
    require(second.slot != first.slot && second.slot == third.slot, "native_atexit_slot_mismatch");
    auto binding = std::ranges::find(plan.bindings, second.slot, &loader::Binding::target);
    require(binding != plan.bindings.end() && binding->module == image.name &&
            services::atexit_binding(*binding, binding->value), "native_atexit_unbound");
    // RIP-relative LEA forms an address without reading the callback body.
    const auto callback = relative(code(m, file, m.entry + 33, 7), m.entry + 40);
    code(m, file, callback, 1);
    return {second.slot, image.bias + callback, third.resume_pc, second.resume_pc};
}

MainCall verify_main_call(const loader::Plan& plan, std::span<const uint8_t> file) {
    verify_atexit_prefix(plan, file);
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    auto setup = code(m, file, m.entry + 50, 13);
    // argc from R14D, argv from R15, null envp, direct relative CALL.
    constexpr uint8_t args[]{0x44, 0x89, 0xf7, 0x4c, 0x89, 0xfe, 0x31, 0xd2, 0xe8};
    require(std::ranges::equal(setup.first(sizeof args), args), "native_main_unverified");
    const auto ret = m.entry + 63;
    const auto target = relative(setup, ret);
    require(target != *m.init, "duplicate_initializer");
    code(m, file, target, 1);
    return {image.bias + target, image.bias + ret};
}

uint64_t native_tls(cpu::Engine& engine, const loader::Plan& plan, uint64_t base) {
    verify_layout(plan);
    require(base && !(base % page) && base <= (1ull << 47) - page, "native_tls_address");
    engine.map(base, page, 6);
    write(engine, base, std::bit_cast<Word>(base));
    return base;
}

cpu::Registers native_entry(cpu::Engine& engine, const loader::Plan& plan,
                            std::span<const uint8_t> file, std::span<const std::string> argv,
                            uint64_t top, uint64_t fs, uint64_t return_trap, uint64_t exit_callback,
                            std::vector<uint64_t>* argument_record) {
    if (auto blockers = startup_blockers(plan); !blockers.empty())
        throw std::runtime_error(blockers.front());
    const auto prefix = verify_native_prefix(plan, file);
    Word slot{};
    require(engine.memory().read(prefix.slot, slot) == cpu::CopyResult::ok,
            "native_slot_unreadable");
    const auto target = std::bit_cast<uint64_t>(slot);
    require(target && target != return_trap && target != exit_callback,
            "native_target_invalid");
    Word tcb{};
    require(fs && !(fs % page) && engine.memory().read(fs, tcb) == cpu::CopyResult::ok &&
            std::bit_cast<uint64_t>(tcb) == fs, "native_tls_uninitialized");
    require(return_trap && exit_callback && return_trap != exit_callback, "native_callback_invalid");
    for (auto pc : {return_trap, exit_callback, target}) {
        uint8_t opcode{};
        engine.read(pc, {&opcode, 1});
        require(opcode == 0xcc, pc == target ? "native_target_invalid" : "native_callback_invalid");
    }
    require(top >= 2 * page && top <= (1ull << 47) && !(top % page), "native_stack_invalid");
    require(!argv.empty() && argv.size() <= native_argument_limit, "native_argument_limit");
    // One page for strings, the argument record and the synthetic return
    // slot. Keep the lower page free for the guest's own call frames.
    std::array<uint8_t, page> data{};
    std::vector<uint64_t> words{argv.size()};
    size_t cursor = page;
    for (const auto& arg : argv) {
        require(arg.size() < cursor && arg.find('\0') == arg.npos, "native_argument_invalid");
        cursor -= arg.size() + 1;
        std::memcpy(data.data() + cursor, arg.c_str(), arg.size() + 1);
        words.push_back(top - page + cursor);
    }
    words.push_back(0);
    const size_t bytes = words.size() * sizeof(uint64_t);
    require(cursor >= bytes + 16, "native_argument_limit");
    const auto offset = (cursor - bytes) & ~size_t{15};
    std::memcpy(data.data() + offset, words.data(), bytes);
    std::memcpy(data.data() + offset - 8, &return_trap, 8);
    write(engine, top - page, data);
    const auto& image = plan.modules.front();
    if (argument_record) *argument_record = std::move(words);
    const auto args = top - page + offset;
    return {.rip = image.bias + image.module.entry, .rsp = args - 8,
            .fs = fs, .rdi = args, .rsi = exit_callback};
}
}
