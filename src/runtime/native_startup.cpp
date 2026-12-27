#include "runtime/native_crt.hpp"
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

void write(cpu::Engine& engine, uint64_t address, std::span<const uint8_t> data) {
    require(engine.memory().write(address, data) == cpu::CopyResult::ok, "native_write_denied");
}
}

static NativePrefix import_call(const loader::Mapping& image, std::span<const uint8_t> file,
                                crt::Call call) {
    const auto& m = image.module;
    const auto plt = call.target;
    auto jump = crt::text(m, file, plt, 6).first(6);
    require(jump[0] == 0xff && jump[1] == 0x25, "native_plt_unverified");
    const auto slot = crt::relative(jump, plt + 6);
    require(std::ranges::count_if(m.relocations, [&](const auto& r) {
        return r.vaddr == slot && r.type == 7 && r.plt && !r.addend && r.symbol &&
               r.symbol < m.symbols.size() && !m.symbols[r.symbol].name.empty();
    }) == 1, "native_slot_unverified");
    return {image.bias + slot, image.bias + call.resume};
}

static crt::Entry native_crt(const loader::Plan& plan, std::span<const uint8_t> file) {
    verify_layout(plan);
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    require(m.elf_type == 0xfe10 && m.abi == 0x209, "native_abi_unverified");
    return crt::decode(plan, file, crt::Callback::address);
}

NativePrefix verify_native_prefix(const loader::Plan& plan, std::span<const uint8_t> file) {
    const auto entry = native_crt(plan, file);
    return import_call(plan.modules.front(), file, entry.environment);
}

NativePrefix verify_callback_prefix(const loader::Plan& plan, std::span<const uint8_t> file) {
    const auto entry = native_crt(plan, file);
    const auto first = import_call(plan.modules.front(), file, entry.environment);
    const auto next = import_call(plan.modules.front(), file, entry.forward);
    require(next.slot != first.slot, "native_callback_slot_alias");
    const auto binding = std::ranges::find(plan.bindings, next.slot, &loader::Binding::target);
    require(binding != plan.bindings.end() && binding->module == plan.modules.front().name &&
            binding->type == 7 && binding->deferred &&
            binding->decision == loader::BindingDecision::deferred,
            "native_callback_not_deferred");
    return next;
}

static AtexitPrefix verify_atexit(const loader::Plan& plan, std::span<const uint8_t> file,
                                  const crt::Entry& entry) {
    const auto first = import_call(plan.modules.front(), file, entry.environment);
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    const auto second = import_call(image, file, entry.forward);
    const auto third = import_call(image, file, entry.registration);
    require(second.slot != first.slot && second.slot == third.slot, "native_atexit_slot_mismatch");
    auto binding = std::ranges::find(plan.bindings, second.slot, &loader::Binding::target);
    require(binding != plan.bindings.end() && binding->module == image.name &&
            services::atexit_binding(*binding, binding->value), "native_atexit_unbound");
    // RIP-relative LEA forms an address without reading the callback body.
    const auto callback = entry.callback_operand;
    crt::text(m, file, callback, 1);
    return {second.slot, image.bias + callback, third.resume_pc, second.resume_pc};
}

AtexitPrefix verify_atexit_prefix(const loader::Plan& plan, std::span<const uint8_t> file) {
    return verify_atexit(plan, file, native_crt(plan, file));
}

MainCall verify_main_call(const loader::Plan& plan, std::span<const uint8_t> file) {
    const auto entry = native_crt(plan, file);
    verify_atexit(plan, file, entry);
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    auto setup = crt::text(m, file, entry.init.resume, 13).first(13);
    // argc from R14D, argv from R15, null envp, direct relative CALL.
    constexpr uint8_t args[]{0x44, 0x89, 0xf7, 0x4c, 0x89, 0xfe, 0x31, 0xd2, 0xe8};
    require(std::ranges::equal(setup.first(sizeof args), args), "native_main_unverified");
    const auto ret = entry.init.resume + setup.size();
    const auto target = crt::relative(setup, ret);
    require(target != *m.init, "duplicate_initializer");
    crt::text(m, file, target, 1);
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
