#include "live_reuse.hpp"
#include "runtime/additional_services.hpp"
#include <iostream>

using namespace ps5;
using namespace ps5::runtime;
using namespace ps5::runtime::live_profile;

namespace {
struct EmptyTree final : content::Tree {
    std::vector<content::Entry> list(std::string_view) const override { return {}; }
    std::optional<content::Entry> stat(std::string_view) const override { return {}; }
    content::Bytes read(std::string_view, uint64_t, size_t) const override {
        throw std::runtime_error("unexpected file access");
    }
};

void check(bool ok) {
    if (!ok) throw std::runtime_error("live reuse failed");
}
}

int main() try {
    const EmptyTree tree;
    LiveReuse providers(tree), other(tree);
    auto engine = cpu::unicorn();
    constexpr uint64_t dcb = 0x100000, p = 0x200000, page = 16384;
    engine->map(dcb, page, 6);
    engine->map(p, page, 6);
    engine->protect_data(p, page, 6);
    engine->write(dcb, std::bit_cast<std::array<uint8_t, 56>>(
        std::array<uint64_t, 7>{p, p + page, p, p + page}));
    auto entry = [](std::string_view nid) -> const services::ProgressionImport& {
        auto it = std::ranges::find(services::progression_imports, nid, &services::ProgressionImport::nid);
        check(it != services::progression_imports.end());
        return *it;
    };
    auto call = [&](std::string_view nid, const cpu::Registers& r) {
        const auto& offer = entry(nid);
        check(offer.group == services::ProviderGroup::reuse);
        return providers.call(offer, *engine, r, {dcb, dcb + page}, false);
    };
    check(call(instances_nid, {.rdi=dcb, .rsi=7}) == p);
    std::array<uint8_t, 8> bytes{};
    engine->read(p, bytes);
    check(std::bit_cast<uint64_t>(bytes) == 0x00000007c0002f00ULL);
    check(call(acb_flip_nid, {.rdi=dcb, .rsi=1}) == 0);
    engine->read(dcb + 16, bytes);
    check(std::bit_cast<uint64_t>(bytes) == p + 8);
    check(call(services::memmove_nid, {.rdi=p+4, .rsi=p, .rdx=8}) == p+4);
    engine->read(p+4, bytes);
    check(std::bit_cast<uint64_t>(bytes) == 0x00000007c0002f00ULL);
    check(call("JfEPXVxhFqA", {}) == 0);
    check(call("JfEPXVxhFqA", {}) == 0x8026000eu);
    check(other.call(entry("JfEPXVxhFqA"), *engine, {}, {}, false) == 0);
    check(call("656LMQSrg6U", {}) == 0x80a10004u);
    check(call("Ddwk4gLT5j0", {}) == 0);
    AdditionalServices shared;
    services::GameIntent intent;
    services::ExtraSave save;
    auto invoke = [&](std::string_view nid, const cpu::Registers& r) {
        return shared.call(entry(nid), *engine, 0, r, false, intent, save);
    };
    check(invoke("5TjaJwkLWxE", {.rdi=p, .rsi=p+4, .rdx=4}) == 0);
    check(invoke(services::driver_register_stream, {.rdi=1, .rsi=p}) == 0);
    check(invoke("FneFypEDRgY", {.rdi=dcb, .rsi=1}) == p+8);
    check(invoke(services::driver_unregister_stream, {.rdi=1}) == 0);
    check(invoke("FneFypEDRgY", {.rdi=dcb, .rsi=1}) == 0);
    check(invoke("jEIXUAr9XE8", {}) == 0x80553802u);
    check(invoke("gjRZNnw0JPE", {}) == 0x809f0001u);
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::cerr << e.what() << '\n';
    return 1;
}
