#include "services/sysmodule.hpp"

#include <array>

using namespace ps5;
using namespace ps5::services;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void check_binding() {
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = "g8cM39EUZ6o#I#J";
    b.type = 7;
    b.value = trap;
    b.required = {"libSceSysmodule.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(sysmodule_load_binding(b, trap), "rejected Sysmodule load");
    require(!sysmodule_load_binding(b, trap + 1), "wrong trap");
    b.deferred = true;
    require(!sysmodule_load_binding(b, trap), "deferred load");
    b.deferred = false;
    b.required.module = "libSceNgs2.prx";
    require(!sysmodule_load_binding(b, trap), "wrong module");
    b.required = b.selected->identity;
    b.selected->identity.version = "257/2";
    require(!sysmodule_load_binding(b, trap), "wrong provider version");
    b.selected->identity = b.required;
    b.required.kind = loader::SymbolKind::data;
    require(!sysmodule_load_binding(b, trap), "data binding");
    b.required = b.selected->identity;
    b.symbol.front() = b.required.identifier.front() = b.selected->identity.identifier.front() = 'X';
    require(!sysmodule_load_binding(b, trap), "wrong NID");
}

void reject_unknown(Sysmodule& modules) {
    const auto count = modules.ngs2_load_count();
    for (auto id : std::array<uint64_t, 6>{0, 1, 0x80000090, 0x1000b, 0x10000000bull, UINT64_MAX}) {
        try {
            modules.load(id);
        } catch (const std::runtime_error& error) {
            if (std::string_view(error.what()) != "unsupported_sysmodule_id") throw;
            require(modules.ngs2_load_count() == count, "rejected load changed state");
            continue;
        }
        throw std::runtime_error("accepted unsupported module ID");
    }
}
}

int main() {
    check_binding();
    Sysmodule session, other;
    require(!session.ngs2_loaded(), "unexpected preload");
    reject_unknown(session);
    require(session.load(11) == 0 && session.ngs2_loaded() && session.ngs2_load_count() == 1,
            "missing NGS2 registration");
    require(!other.ngs2_loaded(), "module leaked across sessions");
    reject_unknown(session);
    require(session.load(11) == 0 && session.ngs2_load_count() == 2, "repeated load");
    require(!session.save_dialog_loaded() && !session.load(160) && session.save_dialog_loaded() &&
            !other.save_dialog_loaded() && session.ngs2_load_count() == 2, "dialog module isolation");
    require(!session.uds_loaded() && !session.load(261) && session.uds_loaded() &&
            !other.uds_loaded() && session.ngs2_load_count() == 2, "UDS isolation");
    session = Sysmodule{};
    require(!session.uds_loaded(), "UDS retained after restart");
    require(!session.save_dialog_loaded(), "dialog retained after restart");
    require(!session.ngs2_loaded() && !session.ngs2_load_count(), "restart retained module");
}
