#include "checkpoint/archive.hpp"
#include "scoped_service_fixture.hpp"
#include "services/scoped_dialogs.hpp"
#include <unistd.h>

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("scoped dialog check at line " + std::to_string(line));
}
}

int main() {
    constexpr uint32_t inactive = 0x80b80003, already = 0x80b80004, unfinished = 0x80b80005,
        state = 0x80b80006, not_running = 0x80b8000b, fault = 0x80b8000d, parameter = 0x80b80001;
    constexpr uint64_t end = 4096, param = end - 120, items = 64, names = 128, msg = 256,
        label = 384, output = 512, name = 600, context = 0xabcde123456789ull;
    test::ServiceFixture::Memory m;
    auto& bytes = m.pages[0];
    ScopedDialogs dialogs;
    auto save = [&](std::string_view nid, uint64_t a = 0, uint64_t b = 0) {
        return dialogs.save(nid, true, m, {.rdi = a, .rsi = b});
    };
    auto message = [&](std::string_view nid, uint64_t a = 0, uint64_t b = 0) {
        return dialogs.dispatch(nid, m, a, b);
    };
    auto get = [&](uint64_t at) {
        uint32_t x{};
        check(scoped_io::get(m, at, x));
        return x;
    };
    const auto& [status, ready, close_save, inc_save, set_save] = scoped_save_dialog_extra_nids;
    const auto& [init, poll, term, open, result] = scoped_msg_nids;
    const auto& [close_msg, inc_msg, set_msg, text] = scoped_msg_extra_nids;
    constexpr auto open_save = "4tPhsP6FpDI", result_save = "yEiJ-qqr6Cg", term_save = "YuH2FA7azqQ";
    check(!save(status) && save(ready) == 1 && save(open_save, param) == state);
    check(save(close_save) == not_running && save(result_save) == unfinished && save(term_save) == inactive);
    check(!save(save_dialog_initialize_nid) && save(save_dialog_initialize_nid) == already);
    check(save(open_save, param+1) == fault && save(status) == 1);
    check(scoped_io::put(m, param+52, 5u) && scoped_io::put(m, param+112, context));
    check(scoped_io::put(m, param+72, UINT64_MAX) && save(open_save, param) == fault);
    check(scoped_io::put(m, param+72, items) && scoped_io::put(m, items+16, names));
    check(scoped_io::put(m, items+24, 2u));
    std::fill_n(bytes.begin()+names+32, 32, 'X');
    check(save(open_save, param) == fault && save(status) == 1);
    check(scoped_io::put(m, names+32, std::array{'o','n','e','\0'}));
    check(!save(open_save, param) && save(open_save, param) == state);
    check(save(status) == 2 && save(save_dialog_update_nid) == 2 && save(ready) == 1);
    check(save(inc_save, 1, 35) == parameter && save(set_save, 0, 101) == parameter);
    check(!save(set_save, 0, 60) && save(result_save, output) == unfinished);
    bytes[names+32] = 'X'; // The guest can reuse its input immediately.

    check(!dialogs.load() && !dialogs.load() && !message(init) && message(init) == already);
    check(message(close_msg) == not_running && message(set_msg) == not_running);
    check(scoped_io::put(m, msg+56, 2u) && !message(open, msg) && message(open, msg) == state);
    check(message(poll) == 2 && !message(set_msg, 0, 25) && !message(inc_msg, 0, 10));
    check(message(text, 0, UINT64_MAX) == fault && !message(text, 0, label));
    check(message(result, output) == unfinished && !dialogs.unload() && message(poll) == 2);

    char path[] = "dialog-state-XXXXXX";
    const auto fd = mkstemp(path);
    check(fd >= 0 && !::close(fd) && !unlink(path));
    auto visit = [&](auto& ar) { ar(dialogs); };
    checkpoint::Archive{}.save(path, {}, visit);
    dialogs = {};
    checkpoint::Archive{}.load(path, {}, visit);
    check(!unlink(path));
    check(message(common_used_nid) == 1 && message(poll) == 2 && save(status) == 2);
    check(!message(close_msg) && message(close_msg) == not_running && message(poll) == 3);
    check(message(result, end-43) == fault && !message(result, output));
    check(get(output+4) == 1 && !get(output+8)); // Early close cancelled without a button.
    check(!message(open, msg) && !message(inc_msg, 0, UINT32_MAX) && message(poll) == 2);
    check(!message(close_msg) && !message(result, output) && !get(output+4) && get(output+8) == 1);
    check(!message(term) && !message(poll) && message(result, output) == inactive);
    check(!message(init) && !message(open, msg) && !dialogs.unload());
    check(!dialogs.load() && !message(poll) && !dialogs.unload());

    check(!save(inc_save, 0, 40) && save(save_dialog_update_nid) == 2 && save(result_save) == unfinished);
    check(!save(close_save) && !message(common_used_nid) && save(status) == 3 && save(close_save) == not_running);
    std::fill_n(bytes.begin()+output, 96, 0xaa);
    const auto before = bytes;
    check(save(result_save, output) == fault && bytes == before);
    check(scoped_io::put(m, output+16, name) && !save(result_save, output));
    check(get(output) == 5 && !get(output+4) && get(output+8) == 1 && get(output+12) == 0xaaaaaaaa);
    uint64_t user{};
    check(scoped_io::get(m, output+32, user) && user == context);
    check(get(output+24) == 0xaaaaaaaa && get(output+40) == 0xaaaaaaaa);
    check(bytes[name]=='o' && bytes[name+1]=='n' && bytes[name+2]=='e' && !bytes[name+3] && bytes[name+4]==0xaa);
    check(save(open_save, UINT64_MAX) == fault && !save(result_save, output) && get(output) == 5);
    check(!save(open_save, param) && !save(close_save) && !save(result_save, output));
    check(get(output+4) == 1 && !get(output+8) && !bytes[name]);
    check(scoped_io::put(m, param+52, 1u) && !save(open_save, param) && save(status) == 3);
    check(!save(result_save, output) && get(output) == 1 && get(output+4) == 1 && !get(output+8));
    check(!save(term_save) && !save(status) && !save(save_dialog_initialize_nid));
    dialogs.reset_save();
    check(!save(status) && save(result_save, output) == unfinished);
}
