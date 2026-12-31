#include "services/scoped_kernel_core.hpp"
#include "services/scoped_query.hpp"
#include "checkpoint/archive.hpp"

#include <cstring>

using namespace ps5;
using namespace ps5::services;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("kernel core check at line " + std::to_string(line));
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 512> bytes{};
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> out) override {
        if (p > bytes.size() || out.size() > bytes.size() - p) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), bytes.data() + p, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> data) override {
        if (p > bytes.size() || data.size() > bytes.size() - p) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data() + p, data.data(), data.size());
        return cpu::CopyResult::ok;
    }
    uint64_t word(uint64_t at) {
        uint64_t value{};
        check(scoped_io::get(*this, at, value));
        return value;
    }
};

struct Schedule {
    uint64_t bottom = 1000, top = 2000;
    const Schedule* live_stack(uint64_t at) const { return at >= bottom && at < top ? this : nullptr; }
};
Counter::Time now{};
}

int main() {
    constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, denied = 0x8002000d,
                       missing = 0x80020002, gone = 0x80020003;
    Memory m;
    ScopedEventFlag flags;
    ScopedEqueue queues;
    ScopedDirect direct;
    ScopedVm vm;
    FallbackKernel kernel([] { return now; }, 1);
    const auto call = [&](std::string_view nid, cpu::Registers r = {}) {
        return scoped_kernel_core(nid, m, r, kernel, flags, queues, direct, vm, Schedule{});
    };

    check(!call(scoped_clock_nid));
    now += std::chrono::seconds(5000) + std::chrono::nanoseconds(1025);
    check(call(scoped_clock_nid) == 5000000001ull);
    check(!call(scoped_clock_gettime_nid, {.rdi=15, .rsi=8}) && m.word(8) == 5000 && m.word(16) == 1025);
    check(call(scoped_clock_gettime_nid, {.rdi=3, .rsi=8}) == invalid && m.word(8) == 5000);
    check(call(scoped_clock_gettime_nid, {.rdi=4, .rsi=497}) == fault && !m.word(497));
    check(call(scoped_clock_gettime_nid, {.rdi=4, .rsi=UINT64_MAX}) == fault);
    check(!call(scoped_clock_gettime_nid, {.rdi=4, .rsi=8}) && m.word(16) < 1000000000);
    check(!call(scoped_clock_gettime_nid, {.rdi=13, .rsi=8}) && !m.word(16));

    std::memcpy(m.bytes.data() + 160, "worker", 7);
    kernel.register_thread(2);
    check(!call(scoped_rename_nid, {.rdi=2, .rsi=160}) && kernel.metadata.names.at(2)[0] == 'w');
    check(call(scoped_rename_nid, {.rdi=2, .rsi=513}) == fault && kernel.metadata.names.at(2)[0] == 'w');
    std::memset(m.bytes.data() + 192, 'X', 32);
    check(call(scoped_rename_nid, {.rdi=2, .rsi=192}) == 0x8002003f);
    check(scoped_io::put(m, 32, uint32_t{750}));
    check(!call(scoped_set_sched_nid, {.rdi=2, .rsi=3, .rdx=32}));
    check(call(scoped_set_sched_nid, {.rdi=2, .rsi=2, .rdx=32}) == invalid);
    check(call(scoped_get_sched_nid, {.rdi=2, .rsi=510, .rdx=40}) == fault && m.word(40) == 750);
    check(!kernel.posix_sched(scoped_posix_sched_nids[1], m, {.rdi=2, .rsi=48, .rdx=56}));
    check(m.word(48) == 3 && m.word(56) == 750);
    kernel.retire_thread(2);
    check(kernel.metadata.names.empty() && call(scoped_rename_nid, {.rdi=2, .rsi=160}) == gone);
    check(call(scoped_get_sched_nid, {.rdi=2, .rsi=48, .rdx=56}) == gone);
    check(!call(scoped_is_stack_nid, {.rdi=1999, .rsi=48, .rdx=56}) && m.word(48)==1000 && m.word(56)==2000);
    check(call(scoped_is_stack_nid, {.rdi=2000}) == denied);
    check(!call(scoped_is_stack_nid, {.rdi=160, .rsi=48, .rdx=56}) && !m.word(48) && !m.word(56));

    const auto& [create, destroy, set, wait] = scoped_event_flag_nids;
    check(!flags.dispatch(create, m, {.rdi=64, .rsi=160, .rdx=0x20, .rcx=3}, 1));
    const auto handle = m.word(64);
    check(!call(scoped_clear_event_flag_nid, {.rdi=handle, .rsi=1}));
    const cpu::Registers req{.rdi=handle, .rsi=2, .rdx=1, .rcx=72};
    for (int thread : {3,4}) check(!flags.try_dispatch(wait, m, req, thread));
    check(call(scoped_cancel_event_flag_nid, {.rdi=handle, .rsi=4, .rdx=510}) == fault && !flags.ready(3));
    check(!call(scoped_cancel_event_flag_nid, {.rdi=handle, .rsi=4, .rdx=80}) && m.word(80)==2);
    for (int thread : {3,4}) {
        check(flags.ready(thread) && flags.dispatch(wait, m, req, thread)==0x80020055 && !m.word(72));
        check(!flags.ready(thread));
    }
    check(!flags.poll(m, {.rdi=handle, .rsi=4, .rdx=1, .rcx=72}) && m.word(72)==4);
    check(!flags.dispatch(destroy, m, {.rdi=handle}, 1) &&
          call(scoped_clear_event_flag_nid, {.rdi=handle}) == gone);

    const auto& eq = scoped_equeue_nids;
    check(!queues.dispatch(eq[0], m, {.rdi=88, .rsi=160}));
    const auto q = m.word(88);
    const cpu::Registers user{.rdi=q, .rsi=9, .rdx=15};
    check(!queues.dispatch(eq[3], m, user) && !queues.dispatch(eq[4], m, user));
    check(!queues.dispatch(eq[7], m, {.rdi=q, .rsi=96, .rdx=1, .rcx=128}));
    check(call(scoped_event_filter_nid, {.rdi=96}) == uint32_t(-11));
    check(!queues.dispatch(eq[4], m, user) && !call(scoped_delete_user_event_nid, user));
    check(call(scoped_delete_user_event_nid, user) == missing && !queues.can_resume(q));
    check(queues.dispatch(eq[4], m, user) == missing);

    constexpr auto page = ScopedDirect::page;
    check(!direct.allocate_range(m, {.rdi=page, .rsi=page*4, .rdx=page*2, .r8=3, .r9=224}));
    check(m.word(224)==page && call(scoped_direct_query_nid, {.rdx=232, .rcx=24})==denied);
    check(!call(scoped_direct_query_nid, {.rsi=1, .rdx=232, .rcx=24}));
    check(m.word(232)==page && m.word(240)==page*3 && m.word(248)==3);
    check(!call(scoped_direct_query_nid, {.rdi=page+2, .rdx=504, .rcx=8}) && m.word(504)==page);
    check(call(scoped_direct_query_nid, {.rdi=page, .rdx=504, .rcx=9})==fault);
    unsigned releases{};
    auto release = [&] {
        ++releases;
        return direct.dispatch(scoped_direct_nids[2], m, {.rdi=page, .rsi=page*2});
    };
    check(direct.checked_release(1, page, release)==invalid);
    check(direct.checked_release(0, page*2, release)==missing);
    check(!direct.checked_release(0, 0, release) && !releases);
    check(!direct.checked_release(page, page*2, release) && releases==1);
    check(direct.checked_release(page, page*2, release)==missing && releases==1);

    check(!vm.reserve(m, 256, page, 0, 0));
    const auto base = m.word(256);
    check(!call(scoped_range_name_nid, {.rdi=base, .rsi=page, .rdx=160}));
    check(!call(scoped_range_name_nid, {.rdi=base+8, .rsi=8, .rdx=161}));
    check(call(scoped_range_name_nid, {.rdi=base+page, .rsi=8, .rdx=161}) == denied);
    check(!call(scoped_uuid_nid, {.rdi=272}) && !call(scoped_uuid_nid, {.rdi=288}));
    check((m.word(272)>>60)==1 && m.word(288)>m.word(272) && m.word(280)==m.word(296));
    check((m.bytes[280] & 0xc0)==0x80 && (m.bytes[282] & 1));
    check(call(scoped_uuid_nid, {.rdi=497})==fault && call(scoped_uuid_nid)==invalid);
    check(call(scoped_gpo_nid, {.rax=12, .rdi=0x100000002ull})==12);
    check(call(scoped_gpi_nid)==2 && !call(scoped_is_trinity_nid));
    {
        constexpr std::string_view operation_mode = "NH6xARDOVv8";
        std::memset(m.bytes.data()+320, 0xff, 16);
        check(call(operation_mode, {.rax=71, .rdi=328, .rsi=320}) == 71);
        check(m.word(328) == 0xffffffff00000002ull && m.word(320) == 0xffffffff00000000ull);
        // Both destinations must be writable before publishing the pair.
        auto invalid_output = [&](uint64_t mode, uint64_t submode) {
            std::memset(m.bytes.data()+320, 0xff, 16);
            const auto before = m.bytes;
            try { call(operation_mode, {.rdi=mode, .rsi=submode}); }
            catch (const std::runtime_error& e) {
                check(std::string_view(e.what()) == "operation_mode_output_denied" && m.bytes == before);
                return;
            }
            check(false);
        };
        invalid_output(0, 320);
        invalid_output(328, 0);
        invalid_output(510, 320);
        invalid_output(328, UINT64_MAX);
        check(call(operation_mode, {.rax=5, .rdi=320, .rsi=320}) == 5);
        check(m.word(320) == 0xffffffff00000000ull); // submode is written last
    }
    {
        char path[] = "scoped-kernel-core-XXXXXX";
        const int fd = mkstemp(path);
        check(fd >= 0 && !close(fd) && !unlink(path));
        struct Cleanup { const char* path; ~Cleanup() { std::remove(path); } } cleanup{path};
        auto visit = [&](auto& ar) { ar(vm, kernel); };
        checkpoint::Archive{}.save(path, {}, visit);
        call(scoped_gpo_nid, {});
        vm = {};
        checkpoint::Archive{}.load(path, {}, visit);
    }
    check(call(scoped_gpi_nid)==2);
    auto query = [&](uint64_t offset) {
        check(!scoped_virtual_query(m, {.rdi=base+offset, .rdx=312, .rcx=72}, vm, ScopedMap{}, direct));
        return m.bytes[312+33];
    };
    check(query(4)=='w' && m.word(320)==base+8);
    check(query(8)=='o' && m.word(312)==base+8 && m.word(320)==base+16);
    check(query(17)=='w' && m.word(312)==base+16);
    check(!vm.munmap(base, page) && !vm.reserve(m, 256, page, 0, 0) && !query(4));
}
