#include "services/scoped_web_ptr.hpp"

#include <cstring>
#include <set>

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("web_ptr_check_" + std::to_string(line));
}

constexpr uint64_t address = 0x100001000, object = 0x123456789abcdef0,
                   deleter = 0x200006000, context = 0x300002000, incoming = 0x456765438;
using Words = std::array<uint64_t, 5>;
constexpr Words initial{83, object, deleter, context, 89};
struct Memory final : cpu::GuestMemory {
    Words words = initial;
    size_t readable = 8, writable = 24;
    unsigned reads{}, writes{};
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> bytes) override {
        ++reads;
        if (a != address || bytes.size() > readable) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data(), words.data()+1, bytes.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> bytes) override {
        ++writes;
        if (a != address || bytes.size() > writable) return cpu::CopyResult::protected_access;
        std::memcpy(words.data()+1, bytes.data(), bytes.size());
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    static_assert(web_ptr_a_nids.size() == 51 && web_ptr_b_nids.size() == 56);
    std::set<std::string_view> ids(native_web_nids.begin(), native_web_nids.end());
    for (auto nid : web_ptr_a_nids) check(ids.insert(nid).second);
    for (auto nid : web_ptr_b_nids) check(ids.insert(nid).second);

    auto getter = [](std::string_view nid, bool boolean) {
        Memory m;
        const cpu::Registers regs{.rax=incoming, .rdi=address, .rsi=UINT64_MAX};
        check(scoped_web_ptr(nid, m, regs) == (boolean ? 1 : object));
        check(m.words == initial);
        m.words[1] = 0;
        check(scoped_web_ptr(nid, m, regs) == 0);
        check(m.reads == 2 && !m.writes);
    };
    // The four boolean overloads normalize nonzero guest pointers.
    for (auto nid : web_ptr_a_nids) {
        constexpr std::array<std::string_view, 4> boolean{"HyplwWzKSjo", "KWZ++3nSFGE", "c9Wbcte973w", "feck3i1FOo0"};
        getter(nid, std::ranges::find(boolean, nid) != boolean.end());
    }
    for (auto nid : web_ptr_b_nids) {
        constexpr std::array<std::string_view, 11> context_ctor{
            "50oxAQ8IzrQ", "6DYUrB0WWL4", "6K1g7+ztzAs", "Dw+vAxY-WYE", "HiyGzpGVU+8",
            "dqGIvYiZAso", "fkUKKs-QrJ8", "fwYdaeuRgrM", "gPe3KXjSgig", "iiqR-H-DYrM",
            "tFe8YsdlKyc"};
        constexpr std::array<std::string_view, 14> accessors{
            "1iq5Jtw4jVs", "L3Nj0biFj4w", "NTELx+nQzhw", "OK+Ggpve7B0", "QvdMLAFijq8",
            "TVfeSMIkEqc", "X2lVKLlddME", "ajRmfIsy4KI", "iMgibUAAwdg", "kJRDf7LAnDo",
            "mxFJwBFDCvg", "uwJp2vMxUIk", "wDK7QHoNjsY", "wd3t5dSrf+Y"};
        if (std::ranges::find(accessors, nid) != accessors.end()) {
            getter(nid, false);
            continue;
        }
        const bool with_context = std::ranges::find(context_ctor, nid) != context_ctor.end();
        for (auto input : {uint64_t{}, context + 8}) {
            Memory m;
            m.readable = 0;
            check(scoped_web_ptr(nid, m, {.rax=incoming, .rdi=address, .rsi=input}) == incoming);
            check(!m.reads && m.writes == 1);
            check(m.words == Words{83, 0, 0, with_context ? input : 0, 89});
        }
    }

    auto reject = [](std::string_view nid, uint64_t self, std::string_view why) {
        Memory m;
        m.readable = 7;
        m.writable = 23;
        bool rejected = false;
        try { (void)scoped_web_ptr(nid, m, {.rdi=self}); }
        catch (const std::runtime_error& e) { rejected = why == e.what(); }
        check(rejected && m.words == initial);
        if (why == "native_web_invalid_model") check(!m.reads && !m.writes);
    };
    reject("wd3t5dSrf+Y", address, "native_web_member_unreadable");
    reject("t0gtqDVSszU", address, "native_web_output_denied");
    reject("6DYUrB0WWL4", address, "native_web_output_denied");
    reject("HyplwWzKSjo", UINT64_MAX-6, "native_web_invalid_model");
    reject("6DYUrB0WWL4", UINT64_MAX-22, "native_web_invalid_model");
    reject("u8fpXsjm+Rk", 0, "native_web_invalid_model");
    reject("t0gtqDVSszU", 0, "native_web_invalid_model");
    reject(native_web_nids.front(), address, "unsupported_web_ptr_call");
    reject("u8fpXsjm+Rk#B#C", address, "unsupported_web_ptr_call");
}
