#pragma once
#include "services/guest_clock.hpp"
#include "services/semaphore_evidence.hpp"
#include "ps5/cpu.hpp"
#include "services/counter.hpp"
#include "services/fallback_rtc.hpp"
#include "services/scoped_posix.hpp"
#include "services/scoped_map.hpp"
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <map>
#include <optional>
#include <vector>

namespace ps5::services {
// ABI reference: AnyPS5 7251c7a8 core/libs/prx/libkernel/{Semaphore,
// System,Pthread,Time}, libSce{Rtc,SystemService,Random}/Export.cpp.
// Only guest handles and checked guest addresses survive across calls.
struct Batch1 {
    using Memory = cpu::GuestMemory;
    using Regs = cpu::Registers;
    using Id = std::string_view;
    using Clock = std::chrono::steady_clock;
    static constexpr uint32_t base = 0x80020000, missing = base+3, fault = base+14,
        invalid = base+22, expired = base+60, busy = base+16;
    // Exact libkernel export and SysV int(void) test in libKernel.cpp and
    // tests/TrinityTests.cpp at the following upstream revision.
    // https://github.com/wololo-wololo/Neonwake-ps5/commit/f22f62a7ae9753b4e5198f3964b9781ce63619f4
    // Physical model is independent of the title mode (tU5e3f9gSiU).
    // This profile emulates base PS5 hardware, as in agc.hpp and batch4.hpp.
    static constexpr Id pro_hardware_nid = "yu17wG8L5FI";
    static constexpr bool pro_hardware = false;
    static constexpr Id wait_sema_nid = "Zxa0VhQVTsk";
    static constexpr Id mtypeprotect_nid = "9bfdLIyuwCY";
    static uint32_t mtypeprotect(cpu::Engine& engine, ScopedMap& mappings, const ScopedDirect& direct,
                                 const Regs& r) {
        return mappings.mtypeprotect(engine, direct, r.rdi, r.rsi, uint32_t(r.rdx), uint32_t(r.rcx));
    }

    static bool accepts(Id module, Id library, Id nid) noexcept {
        if (module == "libSceRandom.prx" && library == "libSceRandom") {
            constexpr Id ids[] = {
                "PI7jIZj4pcE", // sceRandomGetRandomNumber
            };
            return std::ranges::find(ids, nid) != std::end(ids);
        }
        if (module == "libSceRtc.prx" && library == "libSceRtc") {
            constexpr Id ids[] = {
                "bDEVVP4bTjQ", // sceRtcSetTime_t
                "BtqmpTRXHgk", // sceRtcGetTime_t
                "8lfvnRMqwEM", // sceRtcGetCurrentClock
                "zO9UL3qIINQ", // sceRtcGetCurrentNetworkTick
            };
            return std::ranges::find(ids, nid) != std::end(ids);
        }
        if (module == "libSceSystemService.prx" && library == "libSceSystemService") {
            constexpr Id ids[] = {
                "XbbJC3E+L5M", // sceSystemServicePowerTick
                "mPpPxv5CZt4", // sceSystemServiceGetHdrToneMapLuminance
                "8Lo6Zv94aho", // sceSystemServiceDisableNoticeScreenSkipFlagAutoSet
                "3RQ5aQfnstU", // sceSystemServiceGetNoticeScreenSkipFlag
                "Q3utJvma4Mo", // sceSystemServiceSetNoticeScreenSkipFlag
            };
            return std::ranges::find(ids, nid) != std::end(ids);
        }
        if (module == "libkernel.prx" && library == "libSceCoredump") {
            constexpr Id ids[] = {
                "32KQRUK13kI", // sceCoredumpWriteUserString
                "dei8oUx6DbU", // sceCoredumpDebugTextOut
                "DoKHmUw1yiQ", // sceCoredumpAttachUserMemoryFile
                "8zLSfEfW5AU", // sceCoredumpRegisterCoredumpHandler
                "Dbbkj6YHWdo", // sceCoredumpWriteUserData
                "Uxqkdta7wEg", // sceCoredumpSetUserDataType
            };
            return std::ranges::find(ids, nid) != std::end(ids);
        }
        if (module == "libkernel.prx" && library == "libScePosix") {
            constexpr Id ids[] = {
                "E6ao34wPw+U", // stat
            };
            return std::ranges::find(ids, nid) != std::end(ids);
        }
        if (module == "libkernel.prx" && library == "libkernel") {
            constexpr Id ids[] = {
                "-2IRUCO--PM", // sceKernelReadTsc
                "nKWi-N2HBV4", // sceKernelPwrite
                "iKJMWrAumPE", // getargc
                "FJmglmTMdr4", // getargv
                "1j3S3n-tTW4", // sceKernelGetTscFrequency
                pro_hardware_nid,
                "188x57JYp0g", // sceKernelCreateSema
                "12wOHk8ywb0", // sceKernelPollSema
                "Zxa0VhQVTsk", // sceKernelWaitSema
                "4czppHBiriw", // sceKernelSignalSema
                "R1Jvn8bSCW8", // sceKernelDeleteSema
                "x1X76arYMxU", // scePthreadAttrGet
                "Ru36fiTtJzA", // scePthreadAttrGetstackaddr
                "El+cQ20DynU", // scePthreadAttrSetguardsize
                "T72hz6ffq08", // scePthreadYield
                "W0Hpm2X0uPE", // scePthreadSetprio
                "1tKyG7RlMJo", // scePthreadGetprio
                "9lvj5DjHZiA", // sceKernelPollEventFlag
                mtypeprotect_nid, // sceKernelMtypeprotect
                "Ou3iL1abvng", // __stack_chk_fail
                "ejekcaNQNq0", // sceKernelGettimeofday
                "BmMjYxmew1w", // scePthreadCondTimedwait
                "C+Khtbbx2g8", // sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizesForEach
            };
            return std::ranges::find(ids, nid) != std::end(ids);
        }
        return false;
    }

    struct Semaphore { int32_t count, maximum; bool priority; };
    struct Wait {
        uint64_t fs, handle, timeout;
        int32_t need, priority;
        std::optional<Clock::time_point> until{};
        std::optional<uint32_t> status{};
    };
    std::map<uint64_t, Semaphore> semas;
    std::vector<Wait> waits;
    uint64_t next = 0x53454d4100000001ull;
    bool skip{}, manual{};
    uint64_t power_ticks{};
    std::array<uint64_t, 3> handler{};
    uint32_t data_type{};
    std::array<std::array<uint8_t, 256>, 16> strings{};
    std::vector<uint8_t> debug;
    Counter standalone;
    SemaphoreEvidence* evidence{};
    template<class A> void checkpoint(A& ar) {
        if (evidence && ar.loading()) *evidence = {};
        ar(semas, waits, next, skip, manual, power_ticks, handler, data_type, strings, debug, standalone);
        if (waits.size() > 65 || semas.size() > 4096 || debug.size() > 65536)
            throw std::runtime_error("invalid_kernel_batch_state");
        for (const auto& [id, sem] : semas)
            if (!id || id >= next || sem.maximum < 1 || sem.count < 0 || sem.count > sem.maximum)
                throw std::runtime_error("invalid_semaphore_checkpoint");
        for (const auto& w : waits)
            if (w.need <= 0 || (!w.status && !semas.contains(w.handle)))
                throw std::runtime_error("invalid_wait_checkpoint");
    }
    static bool store(Memory& m, uint64_t p, auto value) {
        return p && p <= UINT64_MAX - (sizeof(value)-1) &&
            m.write(p, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value)) == cpu::CopyResult::ok;
    }
    template<class T> static bool read(Memory& m, uint64_t p, T& v) {
        std::array<uint8_t,sizeof(T)> b;
        if (!p || p > UINT64_MAX - (sizeof(T)-1) || m.read(p,b) != cpu::CopyResult::ok) return false;
        v = std::bit_cast<T>(b);
        return true;
    }
    bool ready(uint64_t fs) const {
        const auto it = std::ranges::find(waits, fs, &Wait::fs);
        return it != waits.end() && it->status.has_value();
    }
    std::optional<Clock::time_point> deadline(uint64_t fs) const {
        const auto it = std::ranges::find(waits, fs, &Wait::fs);
        if (it == waits.end()) throw std::runtime_error("missing_semaphore_wait");
        return it->until;
    }
    // A parked call has no guest return value yet. Keep its queue position
    // and original deadline across retries, including checkpoint recovery.
    std::optional<uint32_t> try_semaphore(Id id, Memory& m, const Regs& r, int32_t priority) {
        if (evidence) return evidence->observe(*this, id, r, [&] { return apply_semaphore(id, m, r, priority); });
        return apply_semaphore(id, m, r, priority);
    }

    std::optional<uint32_t> apply_semaphore(Id id, Memory& m, const Regs& r, int32_t priority) {
        const auto handle = r.rdi;
        if (id == "188x57JYp0g") {
            const auto attr = uint32_t(r.rdx);
            const auto initial = int32_t(r.rcx), maximum = int32_t(r.r8);
            if (!handle || !r.rsi || (attr & ~0x103u) || (attr & 3) == 3 ||
                initial < 0 || maximum <= 0 || initial > maximum) return invalid;
            for (unsigned i = 0; ; ++i) {
                if (i == 4096) throw std::runtime_error("semaphore_name_limit");
                uint8_t c;
                if (r.rsi > UINT64_MAX-i || !read(m, r.rsi+i, c)) return fault;
                if (!c) break;
            }
            if (semas.size() >= 4096 || next == UINT64_MAX) return base+12;
            semas.emplace(next, Semaphore{initial, maximum, (attr & 3) == 2});
            if (!store(m, handle, next)) { semas.erase(next); return fault; }
            ++next;
            return 0;
        }
        const auto need = int32_t(r.rsi);
        const bool waiting = id == wait_sema_nid;
        if (waiting && !waits.empty()) {
            const auto it = std::ranges::find(waits, r.fs, &Wait::fs);
            if (it != waits.end()) {
                if (handle != it->handle || need != it->need || r.rdx != it->timeout)
                    throw std::runtime_error("changed_semaphore_wait");
                const auto now = GuestClock::steady_now();
                if (!it->status && (!it->until || now < *it->until)) return std::nullopt;
                const auto w = *it;
                waits.erase(it);
                const auto left = w.until && now < *w.until ?
                    uint32_t(std::chrono::duration_cast<std::chrono::microseconds>(*w.until-now).count()) : 0u;
                if (w.timeout && !store(m, w.timeout, left)) return fault;
                return w.status.value_or(expired);
            }
        }
        auto it = semas.find(handle);
        if (it == semas.end()) return missing;
        auto& sem = it->second;
        const bool deleting = id == "R1Jvn8bSCW8";
        if (!deleting && (need <= 0 || need > sem.maximum)) return invalid;
        if (deleting || id == "4czppHBiriw") {
            if (!deleting) {
                if (need > sem.maximum-sem.count) return invalid;
                sem.count += need;
            }
            if (!waits.empty()) {
                const auto now = GuestClock::steady_now();
                for (auto& w : waits) {
                    if (w.handle != handle || w.status) continue;
                    if (w.until && now >= *w.until) w.status = expired;
                    else if (deleting) w.status = base+13;
                    else if (w.need > sem.count) break;
                    else { sem.count -= w.need; w.status = 0; }
                }
            }
            if (deleting) semas.erase(it);
            return 0;
        }
        if (sem.count >= need) { sem.count -= need; return 0; }
        if (!waiting) return busy;
        Wait w{r.fs, handle, r.rdx, need, priority};
        if (r.rdx) {
            uint32_t us;
            if (!read(m, r.rdx, us)) return fault;
            if (!us) return expired;
            if (!store(m, r.rdx, us)) return fault;
            w.until = GuestClock::steady_now() + std::chrono::microseconds(us);
        }
        if (waits.size() >= 65) return base+12;
        const auto pos = sem.priority ? std::ranges::find_if(waits, [&](auto& other) {
            return other.handle == handle && other.priority > priority;
        }) : waits.end();
        waits.insert(pos, w);
        return std::nullopt;
    }

    std::optional<uint32_t> wait_sema(Memory& m, const Regs& r, const auto& kernel) {
        return try_semaphore(wait_sema_nid, m, r, kernel.threads.at(r.fs).priority);
    }

    // Standalone dispatchers use the existing checked-stop convention.
    uint32_t semaphore(Id id, Memory& m, const Regs& r, int32_t priority) {
        const auto result = try_semaphore(id, m, r, priority);
        if (!result) throw std::runtime_error("semaphore_wait");
        return *result;
    }

    struct Date { uint16_t y, m, d, hour, minute, second; uint32_t us; };
    static_assert(sizeof(Date) == 16);
    static uint32_t rtc(Id id, Memory& memory, const Regs& r) {
        using namespace std::chrono;
        constexpr uint32_t bad = 0x80b50002, range = 0x80b50003, year_error = 0x80b50008;
        if (id == "zO9UL3qIINQ") return fallback_rtc(fallback_rtc_nids[1], memory, r);
        if (id == "BtqmpTRXHgk") {
            Date d;
            if (!r.rsi || !read(memory,r.rdi,d)) return bad;
            if (!d.y || d.y > 9999) return year_error;
            if (!d.m || d.m > 12) return year_error+1;
            const year_month_day day{year{d.y}/d.m/d.d};
            if (!d.d || d.d > 31 || !day.ok()) return year_error+2;
            if (d.hour > 23) return year_error+3;
            if (d.minute > 59) return year_error+4;
            if (d.second > 59) return year_error+5;
            if (d.us >= 1000000) return year_error+6;
            const int64_t secs = int64_t(sys_days{day}.time_since_epoch().count())*86400 +
                                 d.hour*3600 + d.minute*60 + d.second;
            if (!store(memory,r.rsi,std::max<int64_t>(0,secs))) return bad;
            return secs < 0 ? year_error : 0;
        }
        sys_time<microseconds> t;
        if (id == "bDEVVP4bTjQ") {
            if (r.rsi >= 253402300800ull) return range;
            t = sys_seconds{seconds{int64_t(r.rsi)}};
        } else {
            if (!r.rdi) return bad;
            t = floor<microseconds>(GuestClock::realtime_now()) + minutes{int32_t(r.rsi)};
        }
        const auto date = floor<days>(t);
        if (date < sys_days{year{1}/1/1} || date >= sys_days{year{10000}/1/1}) return range;
        const year_month_day day{date};
        const hh_mm_ss clock{t-date};
        return store(memory, r.rdi, Date{uint16_t(int(day.year())), uint16_t(unsigned(day.month())),
            uint16_t(unsigned(day.day())), uint16_t(clock.hours().count()), uint16_t(clock.minutes().count()),
            uint16_t(clock.seconds().count()), uint32_t(clock.subseconds().count())}) ? 0 : bad;
    }
    uint64_t dispatch(Id id, Memory& m, Regs& r, int32_t priority = 700) {
        if (id == "-2IRUCO--PM") return standalone.read();
        if (id == "1j3S3n-tTW4") return Counter::frequency();
        if (id == pro_hardware_nid) return uint32_t(pro_hardware);
        if (id == "188x57JYp0g" || id == "12wOHk8ywb0" || id == wait_sema_nid ||
            id == "4czppHBiriw" || id == "R1Jvn8bSCW8") return semaphore(id,m,r,priority);
        if (id == "T72hz6ffq08") return r.rax; // service exits already rotate runnable threads
        if (id == "Ou3iL1abvng") throw std::runtime_error("guest_stack_check_failed");
        if (id == "ejekcaNQNq0") {
            timespec now{};
            if (!r.rdi) return fault;
            if (GuestClock::read(CLOCK_REALTIME, &now)) throw std::runtime_error("clock_unavailable");
            return store(m,r.rdi,std::array<int64_t,2>{now.tv_sec,now.tv_nsec/1000}) ? 0 : fault;
        }
        if (id == "bDEVVP4bTjQ" || id == "BtqmpTRXHgk" || id == "8lfvnRMqwEM" || id == "zO9UL3qIINQ")
            return rtc(id,m,r);
        if (id == "PI7jIZj4pcE") {
            constexpr uint32_t bad = 0x817c0016;
            if (!r.rdi || r.rsi > 64 || (r.rsi && r.rdi > UINT64_MAX-(r.rsi-1))) return bad;
            if (!r.rsi) return 0;
            std::array<uint8_t,64> bytes;
            arc4random_buf(bytes.data(), r.rsi);
            return m.write(r.rdi,{bytes.data(),size_t(r.rsi)}) == cpu::CopyResult::ok ? 0 : bad;
        }
        constexpr uint32_t parameter = 0x80a10003;
        if (id == "XbbJC3E+L5M") { ++power_ticks; return 0; }
        if (id == "8Lo6Zv94aho") { manual = true; return 0; }
        if (id == "Q3utJvma4Mo") { skip = true; return 0; }
        if (id == "3RQ5aQfnstU") return store(m,r.rdi,uint8_t(skip)) ? 0 : parameter;
        if (id == "mPpPxv5CZt4")
            return store(m,r.rdi,std::array<float,3>{100.f,100.f,0.f}) ? 0 : parameter;
        constexpr uint32_t argument = 0x81180000, outside = 0x81180003;
        if (id == "8zLSfEfW5AU") {
            if (handler[0]) return 0x81180002;
            if (!r.rdi || r.rsi < 0x4000 || r.rsi >= 0x20000000) return argument;
            handler = {r.rdi,r.rsi,r.rdx};
            return 0;
        }
        if (id == "Uxqkdta7wEg") { data_type = uint32_t(r.rdi); return 0; }
        if (id == "Dbbkj6YHWdo") return uint64_t(int64_t(int32_t(!r.rdi || r.rsi > INT32_MAX ? argument : outside)));
        if (id == "DoKHmUw1yiQ") return int32_t(r.rdx) < 0 ? 0 : outside;
        if (id == "32KQRUK13kI") {
            const auto n = uint32_t(r.rdx), index = uint32_t(r.rdi);
            if (!r.rsi || n > 256 || index > 15) return argument;
            std::array<uint8_t,256> copy{};
            if (n && (r.rsi > UINT64_MAX-(n-1) || m.read(r.rsi,{copy.data(),n}) != cpu::CopyResult::ok))
                return argument;
            strings[index] = copy;
            return 0;
        }
        if (id == "dei8oUx6DbU") {
            const auto n = uint32_t(r.rsi);
            if (!n) return r.rax;
            if (!r.rdi || n > 65536 || r.rdi > UINT64_MAX-(n-1))
                throw std::runtime_error("invalid_coredump_text");
            std::vector<uint8_t> copy(n);
            if (m.read(r.rdi,copy) != cpu::CopyResult::ok) throw std::runtime_error("unreadable_coredump_text");
            debug.swap(copy);
            return r.rax;
        }
        if (id == mtypeprotect_nid) {
            // The standalone dispatcher has no virtual mapping owner.
            if (auto error = ScopedMap::mtype_error(r.rsi, uint32_t(r.rdx), uint32_t(r.rcx))) return *error;
            throw std::runtime_error("unsupported_guest_memory_type_change");
        }
        // All scoped input descriptors are read-only. Never proxy positioned writes.
        if (id == "nKWi-N2HBV4") return uint64_t(int64_t(int32_t(base+9)));
        throw std::runtime_error("unsupported_kernel_batch_call");
    }

    uint64_t session(Id id, Memory& m, Regs& r, uint64_t arguments, Counter& counter,
                     auto& flags, auto& attrs, auto& kernel, auto& schedule, auto& posix,
                     auto& stat, Id temporary, auto& apr, uint64_t error_slot) {
        if (id == "-2IRUCO--PM") return counter.read();
        if (id == "iKJMWrAumPE") return 1; // prepare_scoped_entry creates one guest argument
        if (id == "FJmglmTMdr4") {
            uint64_t argv0;
            if (!arguments || arguments > UINT64_MAX-23 || !read(m,arguments+8,argv0) || !argv0)
                throw std::runtime_error("invalid_guest_argv");
            return arguments+8;
        }
        if (id == "9lvj5DjHZiA") return flags.poll(m,r);
        if (id == "BmMjYxmew1w") return posix.dispatch_kernel(id,m,r,r.fs);
        auto set_error = [&](uint32_t error) {
            if (!store(m,error_slot,error)) throw std::runtime_error("invalid_scoped_errno");
        };
        if (id == "E6ao34wPw+U") {
            const auto error = stat.stat(m,r.rdi,r.rsi,temporary);
            if (!error) return 0;
            set_error(error & 0xffff);
            return UINT32_MAX;
        }
        if (id == "C+Khtbbx2g8") {
            const auto result = apr.dispatch(id,m,r);
            if (result == UINT32_MAX) set_error(apr.last_error());
            return result;
        }
        if (id == "W0Hpm2X0uPE" || id == "1tKyG7RlMJo") {
            const bool set = id == "W0Hpm2X0uPE";
            if (!(set ? r.rdi : r.rsi)) return invalid;
            auto it = kernel.threads.find(r.rdi);
            if (it == kernel.threads.end()) return missing;
            if (!set) return store(m,r.rsi,it->second.priority) ? 0 : fault;
            const auto level = uint16_t(r.rsi);
            if (!((level >= 256 && level <= 767) || (level >= 896 && level <= 959))) {
                set_error(22);
                return invalid;
            }
            it->second.priority = int32_t(r.rsi);
            return 0;
        }
        if (id == "x1X76arYMxU" || id == "Ru36fiTtJzA" || id == "El+cQ20DynU") {
            const auto slot = id == "x1X76arYMxU" ? r.rsi : r.rdi;
            if (!slot) return invalid;
            uint64_t token;
            if (!read(m,slot,token)) return fault;
            auto it = attrs.entries.find(slot);
            if (it == attrs.entries.end() || it->second.token != token) return invalid;
            auto& a = it->second.value;
            if (id == "El+cQ20DynU") { a.guard_size = r.rsi; return 0; }
            if (id == "Ru36fiTtJzA") return !r.rsi ? invalid : store(m,r.rsi,a.stack_address) ? 0 : fault;
            if (!r.rdi) return invalid;
            const auto* w = schedule.live_worker(r.rdi);
            if (!w || !kernel.threads.contains(r.rdi)) return missing;
            const auto& t = kernel.threads.at(r.rdi);
            a.stack_address = w->bottom;
            a.stack_size = w->top-w->bottom;
            a.priority = t.priority;
            a.policy = t.policy;
            a.inherit = w->policy ? 0 : 4;
            a.detach = w->detached;
            a.affinity = t.affinity;
            a.affinity_explicit = true;
            a.guard_size = 16384;
            return 0;
        }
        return dispatch(id,m,r,id == wait_sema_nid ? kernel.threads.at(r.fs).priority : 700);
    }
};
}
