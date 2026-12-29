#include "loader/native_image.hpp"
#include "runtime/native_startup.hpp"
#include "runtime/startup.hpp"
#include "runtime/generated_startup.hpp"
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

void verify_header(const loader::Module& m, std::span<const uint8_t> file, uint16_t type) {
    require(m.elf_type == type && m.abi == 0x209, "native_abi_unverified");
    require(loader::native_image(m) && m.elf_offset <= file.size() && file.size() - m.elf_offset >= 64,
            "native_image_mismatch");
    const auto header = file.data() + m.elf_offset;
    require(!std::memcmp(header, "\x7f" "ELF", 4) &&
            !std::memcmp(header + 7, &m.abi, 2) && !std::memcmp(header + 16, &m.elf_type, 2) &&
            !std::memcmp(header + 24, &m.entry, 8), "native_image_mismatch");
    if (type == 0xfe18) {
        constexpr uint16_t amd64 = 62;
        require(file.size() == m.entry_size && !std::memcmp(header + 4, "\x02\x01\x01", 3) &&
                !std::memcmp(header + 18, &amd64, 2) &&
                !std::memcmp(header + 56, &m.program_headers, 2), "native_image_mismatch");
    }
}

void verify_layout(const loader::Plan& plan, crt::Capabilities capabilities,
                   const NativeDependencies* dependencies) {
    require(!plan.modules.empty() && (plan.modules.size() == 1 || dependencies),
            "native_dependency_startup_unverified");
    for (const auto& image : std::span(plan.modules).subspan(1)) {
        const auto& prx = image.module;
        const auto found = dependencies->find(image.name);
        require(found != dependencies->end() && image.native_imports.valid &&
                image.native_imports.abi == prx.abi && prx.native_exports &&
                (prx.soname.empty() || image.name == "Media/Modules/" + prx.soname ||
                 image.name == "sce_module/" + prx.soname),
                "native_dependency_startup_unverified");
        verify_header(prx, found->second, 0xfe18);
        require(!prx.tls || capabilities.tls_resolver, "native_tls_template_unverified");
        if (prx.init) crt::text(prx, found->second, *prx.init, 1);
    }
    const auto& m = plan.modules.front().module;
    require(!m.tls || capabilities.tls_resolver, "native_tls_template_unverified");
    require(m.init && !m.unsupported_preinit && !m.init_array_size,
            "native_initializers_unverified");
}

void write(cpu::Engine& engine, uint64_t address, std::span<const uint8_t> data) {
    require(engine.memory().write(address, data) == cpu::CopyResult::ok, "native_write_denied");
}
}

static NativePrefix import_call(const loader::Plan& plan, std::span<const uint8_t> file,
                                crt::Call call, bool indirect = false, bool eager = false) {
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    auto slot = call.target;
    if (!indirect) {
        auto jump = crt::text(m, file, slot, 6).first(6);
        require(jump[0] == 0xff && jump[1] == 0x25, "native_plt_unverified");
        slot = crt::relative(jump, slot + 6);
    }
    require(slot <= UINT64_MAX - image.bias, "native_text_unverified");
    const auto relocation = std::ranges::find(m.relocations, slot, &loader::Relocation::vaddr);
    require(relocation != m.relocations.end() &&
            std::ranges::count(m.relocations, slot, &loader::Relocation::vaddr) == 1,
            "native_slot_unverified");
    const auto& r = *relocation;
    require(((r.type == 7 && r.plt) || (eager && r.type == 6 && !r.plt)) &&
            !r.addend && r.symbol && r.symbol < m.symbols.size() && !m.symbols[r.symbol].name.empty(),
            "native_slot_unverified");
    const auto target = image.bias + slot;
    const auto binding = std::ranges::find(plan.bindings, target, &loader::Binding::target);
    require(binding != plan.bindings.end() &&
            std::ranges::count(plan.bindings, target, &loader::Binding::target) == 1 &&
            binding->module == image.name && binding->offset == slot && binding->type == r.type &&
            !binding->addend && binding->symbol_index == r.symbol && binding->symbol == m.symbols[r.symbol].name &&
            binding->decision == (binding->deferred ? loader::BindingDecision::deferred :
                                                      loader::BindingDecision::bound),
            "native_slot_unverified");
    return {target, image.bias + call.resume};
}

static crt::Entry native_crt(const loader::Plan& plan, std::span<const uint8_t> file,
                             crt::Capabilities capabilities = {},
                             const NativeDependencies* dependencies = nullptr) {
    verify_layout(plan, capabilities, dependencies);
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    verify_header(m, file, 0xfe10);
    auto entry = crt::decode(plan, file, capabilities, dependencies != nullptr);
    require(m.entry_size == file.size(), "native_image_mismatch");
    return entry;
}

NativeProcess verify_native_process(const loader::Plan& plan, std::span<const uint8_t> file,
                                    crt::Capabilities capabilities, const NativeDependencies* dependencies) {
    if (auto blockers = startup_blockers(plan, capabilities.tls_resolver); !blockers.empty())
        throw std::runtime_error(blockers.front());
    auto entry = native_crt(plan, file, capabilities, dependencies);
    const auto& image = plan.modules.front();
    const auto prefix = import_call(plan, file, entry.environment, entry.indirect_environment,
                                    capabilities.eager_environment);
    return {plan.modules, prefix, image.bias + image.module.entry, image.bias + entry.init.resume,
            native_tls_layout(plan.modules, main_thread_fs), entry.frame_bytes, std::move(entry.initializers)};
}

NativePrefix verify_callback_prefix(const loader::Plan& plan, std::span<const uint8_t> file) {
    const auto entry = native_crt(plan, file);
    const auto first = import_call(plan, file, entry.environment);
    const auto next = import_call(plan, file, entry.forward);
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
    const auto first = import_call(plan, file, entry.environment);
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    const auto second = import_call(plan, file, entry.forward);
    const auto third = import_call(plan, file, entry.registration);
    require(second.slot != first.slot && second.slot == third.slot, "native_atexit_slot_mismatch");
    auto binding = std::ranges::find(plan.bindings, second.slot, &loader::Binding::target);
    require(binding != plan.bindings.end() && binding->module == image.name &&
            services::atexit_binding(*binding, binding->value), "native_atexit_unbound");
    // RIP-relative LEA forms an address without reading the callback body.
    const auto callback = entry.callback_operand;
    crt::text(m, file, callback, 1);
    // Alignment NOPs can separate the registration return from the DT_INIT call.
    return {second.slot, image.bias + callback, image.bias + entry.init.resume - 5,
            second.resume_pc, third.resume_pc};
}

AtexitPrefix verify_atexit_prefix(const loader::Plan& plan, std::span<const uint8_t> file) {
    return verify_atexit(plan, file, native_crt(plan, file));
}

MainCall verify_main_call(const loader::Plan& plan, std::span<const uint8_t> file) {
    const auto entry = native_crt(plan, file);
    verify_atexit(plan, file, entry);
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    crt::Cursor code{crt::text(m, file, entry.init.resume, 1), entry.init.resume, "native_main_unverified"};
    bool argc = false, argv = false, envp = false;
    while (!argc || !argv || !envp) {
        code.padding();
        if (!argc && code.move(7, entry.argc_reg, false)) argc = true;
        else if (!argv && code.move(6, entry.argv_reg, true)) argv = true;
        else if (!envp && (code.match({0x31, 0xd2}) || code.match({0x33, 0xd2}))) envp = true;
        else throw std::runtime_error("native_main_unverified");
    }
    const auto [target, ret] = code.call();
    code.require(target < m.entry || target >= ret);
    require(target != *m.init, "duplicate_initializer");
    crt::text(m, file, target, 1);
    return {image.bias + target, image.bias + ret};
}

void install_native_process(cpu::Engine& engine, const NativeProcess& process,
                            uint64_t top, uint64_t size, uint64_t callbacks, PreparedStartup& startup) {
    const auto& image = process.images.front();
    require(size >= 2 * page && size <= top && !(size % page), "native_stack_invalid");
    engine.map(callbacks, page, 5);
    engine.write(callbacks, std::array<uint8_t, 2>{0xcc, 0xcc});
    engine.map(top - size, size, 6);
    const auto fs = install_native_tls(engine, process.images, main_thread_fs, process.tls);
    startup.entry = native_entry(engine, process, std::span(&image.name, 1), top, fs,
                                 callbacks, callbacks + 1, &startup.argument_record);
}

cpu::Registers native_entry(cpu::Engine& engine, const NativeProcess& process,
                            std::span<const std::string> argv,
                            uint64_t top, uint64_t fs, uint64_t return_trap, uint64_t exit_callback,
                            std::vector<uint64_t>* argument_record) {
    const auto prefix = process.environment;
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
    // AnyPS5 7251c7a8 core/relinker/relinker/tests/test_linux_entry_argv.py
    // RDI points to argc and inline argv. RSI holds the exit callback.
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
    if (argument_record) *argument_record = std::move(words);
    const auto args = top - page + offset;
    return {.rip = process.entry_pc, .rsp = args - 8,
            .fs = fs, .rdi = args, .rsi = exit_callback};
}
}
