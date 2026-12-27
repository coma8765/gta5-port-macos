#include "provider_catalog.hpp"
#include <cstring>

using namespace ps5;
using namespace ps5::runtime::live_profile;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("batch18 line " + std::to_string(line));
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t,4096> data{};
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> bytes) override {
        if (!p || p > data.size() || bytes.size() > data.size()-p) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data(), data.data()+p, bytes.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> bytes) override {
        if (!p || p > data.size() || bytes.size() > data.size()-p) return cpu::CopyResult::unmapped;
        std::memcpy(data.data()+p, bytes.data(), bytes.size());
        return cpu::CopyResult::ok;
    }
    uint64_t word(size_t p) const {
        uint64_t value;
        std::memcpy(&value,data.data()+p,sizeof(value));
        return value;
    }
};
void catalog() {
    using namespace loader;
    const auto options = provider_catalog(session_providers(nullptr));
    std::set<uint64_t> seen;
    auto verify = [&](std::string_view module, std::string_view library, uint16_t version,
                      std::initializer_list<std::string_view> nids) {
        const auto it = std::ranges::find_if(options.native_dependencies,[&](const auto& d) {
            return d.dependency==module && d.library==library;
        });
        check(it!=options.native_dependencies.end() && it->abi==0x209 &&
              it->module_bits==version && it->library_bits==1 && it->startup==NativeStartup::stateless);
        for (auto nid : nids) {
            check(std::ranges::count(it->exports,nid,&NativeExport::nid)==1);
            const auto& e=*std::ranges::find(it->exports,nid,&NativeExport::nid);
            check(e.kind==SymbolKind::function && e.address && seen.insert(e.address).second);
        }
    };
    verify("libSceSaveData.native.prx", "libSceSaveData_native", 257, {
        "dyIhnXq-0SM", "85zul--eGXs", "TywrFKCoLGY", "yKDy8S5yLA0",
    });
    verify("libSceSaveDataDialog.native.prx", "libSceSaveDataDialog.native", 257, {
        "KK3Bdg1RWK0", "s9e3+YpRnzw", "YuH2FA7azqQ", "4tPhsP6FpDI",
    });
    verify("libSceShare.prx", "libSceShare", 257, {
        "YBiIdcDPrxs", "5wjxESwX68I", "nBDD66kiFW8", "0IL1keINExQ",
    });
    verify("libSceSsl.prx", "libSceSsl", 513, {
        "hdpVEUDFW3s", "0K1yQ6Lv-Yc",
    });
    verify("libSceSysmodule.prx", "libSceSysmodule", 257, {
        "fMP5NHUOaMk", "g8cM39EUZ6o", "eR2bZFAAU0Q",
    });
    verify("libSceSystemService.prx", "libSceSystemService", 257, {
        "Vo5V8KAwCmk", "rPo6tV8D9bM", "656LMQSrg6U", "fZo48un7LK4", "1n37q1Bvc5Y",
    });
    verify("libSceUserService.prx", "libSceUserService", 257, {
        "CdWp0oHWGr0", "-sD02mFDBh4", "j3YMu1MVNNo", "fPhymKNvK-A", "1xxcMiGu2fo",
        "yH17Q6NWtVg",
    });
    verify("libSceVideoOut.prx", "libSceVideoOut", 257, {
        "Up36PTk687E", "utPrVdxio-8", "uquVH4-Du78", "PjS5uASwcV8", "rKBUtgRrtbk",
        "SbU3dwp80lQ", "N5KDtkIjjJ4",
    });
    verify("libSceWebBrowserDialog.prx", "libSceWebBrowserDialog", 257, {
        "h1dR-t5ISgg", "vCaW0fgVQmc", "PSK+Eik919Q", "jqb7HntFQFc", "ocHtyBwHfys",
        "FraP7debcdg",
    });
    check(seen.size()==41);
}

struct EmptyTree final : content::Tree {
    std::optional<content::Entry> stat(std::string_view) const override { return {}; }
    std::vector<content::Entry> list(std::string_view) const override { throw std::logic_error("unexpected list"); }
    content::Bytes read(std::string_view,uint64_t,size_t) const override { throw std::logic_error("unexpected read"); }
};

void modules() {
    using namespace services;
    EmptyTree tree;
    ScopedPlayGo playgo(tree);
    ScopedAppContent app;
    ScopedDialogs dialogs;
    ScopedOffline offline;
    constexpr uint32_t absent=0x805a1001;
    auto cycle=[&](auto& service,auto load) {
        check(!service.load_count() && service.unload()==absent);
        check(!load() && !load() && service.load_count()==2);
        check(!service.unload() && service.load_count()==1);
        check(!service.unload() && !service.load_count() && service.unload()==absent);
    };
    cycle(app,[&]{return app.load(app.module_id);});
    cycle(playgo,[&]{return playgo.load(playgo.module_id);});
    cycle(dialogs,[&]{return dialogs.load();});
    check(!offline.share_loaded() && offline.unload_share()==absent);
    check(!offline.load_share() && !offline.load_share() && !offline.unload_share() && offline.share_loaded());
    for (auto id : scoped_share_nids) check(!offline.share(id));
    check(!offline.unload_share() && !offline.share_loaded());
    try { offline.share(scoped_share_nids.front()); check(false); }
    catch (const std::runtime_error& e) { check(std::string_view(e.what())=="share_not_loaded"); }
}

void saves() {
    using namespace services;
    Memory m;
    check(scoped_system_param(m,1,UINT64_MAX)==0x80a10003);
    ScopedMedia media;
    ScopedOffline offline;
    ScopedWeb web;
    auto search=[&] {
        return media.dispatch(media_save_nids[0],m,{.rdi=64,.rsi=256},false,false,offline.extra_save.is_initialized(),&web);
    };
    check(search()==0x809f0001);
    check(!offline.save("TywrFKCoLGY") && !offline.save("TywrFKCoLGY"));
    m.data[256]=m.data[272]=m.data[276]=7;
    check(!search() && !m.word(256) && m.data[272]==7 && !m.data[276]);
    check(!offline.save("yKDy8S5yLA0") && !search());
    check(!offline.save("yKDy8S5yLA0") && search()==0x809f0001);
    ScopedModules modules;
    ScopedDialogs dialogs;
    auto save=[&](auto id) {return dialogs.save(id,modules.loaded(dialogs.save_module_id));};
    check(!modules.load(dialogs.save_module_id));
    check(!save(save_dialog_update_nid) && !save(save_dialog_initialize_nid));
    check(save(save_dialog_update_nid)==1 && save(save_dialog_initialize_nid)==0x80b80004);
    auto open=[&](uint64_t at) {
        return offline.extra_save.call(extra_dialog_nids.front(),m,{.rdi=at},false,dialogs.save_initialized());
    };
    check(open(4095)==0x80b8000d && open(64)==0x80b80006);
    check(!save("YuH2FA7azqQ") && !save(save_dialog_update_nid));
    check(save("YuH2FA7azqQ")==0x80b80003);
}
}
int main() {
    catalog();
    modules();
    saves();
    return 0;
}
