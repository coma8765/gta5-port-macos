#include "services/dialogs.hpp"

#include <array>

using namespace ps5;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("dialog check failed");
}

void rejects(std::string_view reason, auto invoke) {
    try {
        invoke();
    } catch (const std::runtime_error& error) {
        check(error.what() == reason);
        return;
    }
    throw std::runtime_error("missing dialog diagnostic");
}

void bindings() {
    using namespace loader;
    struct Import {
        const char* dependency;
        const char* symbol;
        bool (*matches)(const Binding&, uint64_t);
    };
    constexpr std::array imports{
        Import{"libSceSaveData.native.prx", "TywrFKCoLGY#A#D", services::save_data_initialize_binding},
        Import{"libSceCommonDialog.prx", "uoUpLGNkygk#B#E", services::common_dialog_initialize_binding},
        Import{"libSceSaveDataDialog.native.prx", "s9e3+YpRnzw#C#F", services::save_dialog_initialize_binding},
        Import{"libSceSaveDataDialog.native.prx", "KK3Bdg1RWK0#P#Q", services::save_dialog_update_binding},
    };
    constexpr uint64_t trap = 0x70000020;
    for (const auto& entry : imports) {
        Binding binding{};
        binding.type = 7;
        binding.value = trap;
        binding.symbol = entry.symbol;
        binding.decision = BindingDecision::bound;
        binding.required = {entry.dependency, 0x209, "257/1", SymbolKind::function, entry.symbol};
        binding.selected = Provider{binding.required, ProviderSource::runtime, trap};
        for (const auto& other : imports)
            check(other.matches(binding, trap) == (&entry == &other));
        check(!entry.matches(binding, trap + 1));
        binding.deferred = true;
        check(!entry.matches(binding, trap));
        binding.deferred = false;
        binding.selected->identity.version = "257/2";
        check(!entry.matches(binding, trap));
        binding.selected->identity = binding.required;
        binding.required.abi = 0x109;
        check(!entry.matches(binding, trap));
        binding.required = binding.selected->identity;
        binding.required.module = binding.selected->identity.module = "libSceSaveData.prx";
        check(!entry.matches(binding, trap));
    }
}
}

int main() {
    bindings();
    services::Dialogs session, other;
    rejects("unsupported_save_data_parameters", [&] { session.initialize_save_data(1); });
    rejects("invalid_save_dialog_setup", [&] { session.initialize_save_dialog(true); });
    check(!session.save_data_initialized() && !session.common_initialized() && !session.save_dialog_initialized());

    check(session.initialize_save_data(0) == 0 && session.save_data_initialized());
    rejects("invalid_save_dialog_setup", [&] { session.initialize_save_dialog(true); });
    check(session.initialize_common() == 0 && session.common_initialized());
    rejects("invalid_save_dialog_setup", [&] { session.initialize_save_dialog(false); });
    rejects("save_dialog_not_initialized", [&] { session.update_save_dialog(); });
    check(!session.save_dialog_initialized());
    check(session.initialize_save_dialog(true) == 0 && session.save_dialog_initialized());
    check(session.update_save_dialog() == 1 && session.update_save_dialog() == 1);
    rejects("save_data_already_initialized", [&] { session.initialize_save_data(0); });
    rejects("common_dialog_already_initialized", [&] { session.initialize_common(); });
    rejects("save_dialog_already_initialized", [&] { session.initialize_save_dialog(true); });
    check(session.save_data_initialized() && session.common_initialized() && session.save_dialog_initialized());

    check(!other.save_data_initialized() && !other.common_initialized() && !other.save_dialog_initialized());
    rejects("save_dialog_not_initialized", [&] { other.update_save_dialog(); });
    check(other.initialize_common() == 0);
    rejects("invalid_save_dialog_setup", [&] { other.initialize_save_dialog(true); });
    check(other.initialize_save_data(0) == 0 && other.initialize_save_dialog(true) == 0);
    check(other.update_save_dialog() == 1 && session.update_save_dialog() == 1);
}
