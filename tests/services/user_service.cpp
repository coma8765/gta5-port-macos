#include "services/user_service.hpp"

#include <algorithm>

using namespace ps5;
using namespace ps5::services;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void rejects(std::string_view reason, auto call) {
    try {
        call();
    } catch (const std::runtime_error& e) {
        if (e.what() == reason) return;
        throw;
    }
    throw std::runtime_error("unexpected user service success");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 32> bytes{};
    bool writable = true;

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address > bytes.size() || out.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + address, out.size(), out.data());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        if (!writable) return cpu::CopyResult::protected_access;
        if (address > bytes.size() || in.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), bytes.data() + address);
        return cpu::CopyResult::ok;
    }
};

void check_binding(std::string symbol, auto accept, auto other) {
    constexpr uint64_t trap = 0x1000;
    loader::Binding b{};
    b.symbol = symbol;
    b.type = 7;
    b.value = trap;
    b.decision = loader::BindingDecision::bound;
    b.required = {"libSceUserService.prx", 0x209, "257/1", loader::SymbolKind::function, symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    require(accept(b, trap) && !other(b, trap) && !user_service_binding(b, trap), "wrong query");
    require(!accept(b, trap + 1), "wrong trap");
    b.deferred = true;
    require(!accept(b, trap), "deferred query");
    b.deferred = false;
    b.selected->identity.version = "257/2";
    require(!accept(b, trap), "wrong provider version");
    b.selected->identity = b.required;
    b.required.module = "libScePad.prx";
    require(!accept(b, trap), "wrong module");
    b.required = b.selected->identity;
    b.required.kind = loader::SymbolKind::data;
    require(!accept(b, trap), "object binding");
}
}

int main() {
    check_binding("CdWp0oHWGr0#E#F", initial_user_binding, login_user_id_list_binding);
    check_binding("fPhymKNvK-A#E#F", login_user_id_list_binding, initial_user_binding);

    Memory memory;
    memory.bytes.fill(0xa5);
    UserService session, other;
    rejects("unsupported_user_service_priority", [&] { session.initialize(memory, 4); });
    require(!session.initial_user() && !session.priority(), "failed initialization created user");
    auto before = memory.bytes;
    rejects("user_service_not_initialized", [&] { session.get_initial_user(memory, 8); });
    rejects("user_service_not_initialized", [&] { session.get_login_user_id_list(memory, 8); });
    require(before == memory.bytes, "query wrote before initialization");

    memory.bytes[4] = 0xbc;
    memory.bytes[5] = 2;
    memory.bytes[6] = memory.bytes[7] = 0;
    require(!session.initialize(memory, 4) && session.priority() == 700 &&
            session.initial_user() == 1, "offline user");
    rejects("user_service_already_initialized", [&] { session.initialize(memory, 4); });
    rejects("user_service_not_initialized", [&] { other.get_initial_user(memory, 8); });
    require(!other.initial_user(), "shared user state");

    before = memory.bytes;
    for (uint64_t address : std::array<uint64_t, 3>{0, 29, UINT64_MAX}) {
        rejects("initial_user_write_denied", [&] { session.get_initial_user(memory, address); });
        rejects("login_user_id_list_write_denied", [&] { session.get_login_user_id_list(memory, address); });
    }
    rejects("login_user_id_list_write_denied", [&] { session.get_login_user_id_list(memory, 20); });
    memory.writable = false;
    rejects("initial_user_write_denied", [&] { session.get_initial_user(memory, 8); });
    rejects("login_user_id_list_write_denied", [&] { session.get_login_user_id_list(memory, 8); });
    require(before == memory.bytes, "partial or denied query wrote data");

    memory.writable = true;
    auto expected = before;
    expected[8] = 1;
    expected[9] = expected[10] = expected[11] = 0;
    require(!session.get_initial_user(memory, 8) && memory.bytes == expected, "initial user extent");
    std::fill_n(expected.begin() + 12, 12, 0xff);
    require(!session.get_login_user_id_list(memory, 8) && memory.bytes == expected, "login list extent");
    require(!session.get_initial_user(memory, 8) && memory.bytes == expected, "repeat lookup");
    session = UserService{};
    rejects("user_service_not_initialized", [&] { session.get_login_user_id_list(memory, 8); });
    require(!session.initial_user() && !session.priority(), "restart retained state");
}
