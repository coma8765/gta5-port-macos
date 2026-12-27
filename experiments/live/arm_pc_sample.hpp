#pragma once
#ifdef PS5_ARM_PC_SAMPLE
#if !defined(__APPLE__) || !defined(__aarch64__)
#error "PS5_ARM_PC_SAMPLE requires Apple silicon"
#endif

#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <time.h>
#include <vector>

namespace ps5::runtime::live_profile {

// Unscored wall-time observations of this launch's owner only. The helper
// never touches the engine. Join before reading its buffer or releasing its port.
class ArmPcSample {
    using Clock = std::chrono::steady_clock;
    static constexpr char path[] = "arm-pc.tsv";
    static constexpr unsigned capacity = 262144;
    static constexpr uint64_t outside = UINT64_MAX;
    struct Sample { uint64_t ns, offset; };
    struct Active {
        uint64_t end{}, before{}, after{};
        bool running{};
    };
    unsigned seed{};
    std::vector<Active> activity;
    std::vector<uint64_t> owner_cpu;
    uint64_t prior_handoffs{};
    unsigned first{}, last{};
    uint64_t base{}, size{};
    char uuid[33]{};
    std::vector<uint64_t> boundaries;
    std::vector<Sample> samples;
    unsigned dropped{}, errors{};
    int fd{-1};
    mach_port_t owner{MACH_PORT_NULL};
    std::thread::id caller;
    std::atomic<bool> done{};
    std::thread helper;

    static unsigned number(std::string_view text) {
        unsigned n{};
        if (text.empty() || text.front() == '0') throw std::runtime_error("arm_pc_window");
        const auto end = text.data() + text.size();
        auto result = std::from_chars(text.data(), end, n);
        if (result.ec != std::errc{} || result.ptr != end) throw std::runtime_error("arm_pc_window");
        return n;
    }

    void image() {
        const auto* h = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(0));
        if (!h || h->magic != MH_MAGIC_64 || h->filetype != MH_EXECUTE)
            throw std::runtime_error("arm_pc_image");
        base = reinterpret_cast<uintptr_t>(h);
        auto* p = reinterpret_cast<const uint8_t*>(h + 1);
        size_t left = h->sizeofcmds;
        for (unsigned i = 0; i < h->ncmds; ++i) {
            if (left < sizeof(load_command)) throw std::runtime_error("arm_pc_image");
            const auto* cmd = reinterpret_cast<const load_command*>(p);
            if (cmd->cmdsize < sizeof(*cmd) || cmd->cmdsize > left || cmd->cmdsize % 8)
                throw std::runtime_error("arm_pc_image");
            if (cmd->cmd == LC_SEGMENT_64 && cmd->cmdsize >= sizeof(segment_command_64)) {
                auto& seg = *reinterpret_cast<const segment_command_64*>(p);
                if (std::strncmp(seg.segname, SEG_TEXT, sizeof(seg.segname)) == 0 &&
                    seg.vmaddr + _dyld_get_image_vmaddr_slide(0) == base && !seg.fileoff)
                    size = seg.vmsize;
            }
            if (cmd->cmd == LC_UUID && cmd->cmdsize == sizeof(uuid_command)) {
                auto& id = reinterpret_cast<const uuid_command*>(p)->uuid;
                for (unsigned j = 0; j < sizeof(id); ++j)
                    std::snprintf(uuid + 2*j, 3, "%02x", unsigned(id[j]));
            }
            p += cmd->cmdsize;
            left -= cmd->cmdsize;
        }
        if (!size || !uuid[0]) throw std::runtime_error("arm_pc_image");
    }

    // A runnable thread can still be descheduled. Save the CPU readings
    // around the PC as well so offline analysis can reject gaps and stalls.
    bool read_cpu(uint64_t& ns, bool& running) const {
        thread_basic_info_data_t info{};
        mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
        if (thread_info(owner, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info),
                        &count) != KERN_SUCCESS || count != THREAD_BASIC_INFO_COUNT) return false;
        auto nanos = [](time_value_t t) {
            return uint64_t(t.seconds) * 1000000000 + uint64_t(t.microseconds) * 1000;
        };
        ns = nanos(info.user_time) + nanos(info.system_time);
        running &= info.run_state == TH_STATE_RUNNING;
        return true;
    }

    void sample() {
        using namespace std::chrono;
        const auto cutoff = Clock::now() + seconds(45);
        uint32_t jitter = seed ? seed : 0x34a6f72b;
        while (!done.load(std::memory_order_relaxed)) {
            const auto now = Clock::now();
            if (now >= cutoff || samples.size() == capacity) {
                ++dropped; // Window truncated at a hard limit.
                break;
            }
            arm_thread_state64_t state{};
            mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
            Active cpu{0, 0, 0, true};
            if ((!seed || read_cpu(cpu.before, cpu.running)) &&
                thread_get_state(owner, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&state),
                                 &count) == KERN_SUCCESS && count == ARM_THREAD_STATE64_COUNT &&
                (!seed || read_cpu(cpu.after, cpu.running))) {
                if (seed) {
                    cpu.end = duration_cast<nanoseconds>(Clock::now().time_since_epoch()).count();
                    activity.push_back(cpu);
                }
                const uint64_t delta = arm_thread_state64_get_pc(state) - base;
                const auto ns = duration_cast<nanoseconds>(now.time_since_epoch()).count();
                samples.push_back({uint64_t(ns), delta < size ? delta : outside});
            } else ++errors;
            jitter = jitter * 1664525u + 1013904223u;
            std::this_thread::sleep_for(microseconds(100 + jitter % 61));
        }
    }

    void stop() {
        done.store(true, std::memory_order_relaxed);
        if (helper.joinable()) helper.join();
        if (owner != MACH_PORT_NULL) {
            mach_port_deallocate(mach_task_self(), owner);
            owner = MACH_PORT_NULL;
        }
    }

    bool own_file() const {
        struct stat mine{}, named{};
        return !fstat(fd, &mine) && !lstat(path, &named) &&
               mine.st_dev == named.st_dev && mine.st_ino == named.st_ino;
    }

    void finish() {
        stop();
        // The owner can reach the last boundary before the helper sees done.
        while (!samples.empty() && samples.back().ns >= boundaries.back()) samples.pop_back();
        unsigned other = 0;
        for (auto s : samples) other += s.offset == outside;
        if (!own_file()) throw std::runtime_error("arm_pc_file");
        const int copy = dup(fd);
        if (copy < 0) throw std::runtime_error("arm_pc_file");
        auto* out = fdopen(copy, "w");
        if (!out) {
            close(copy);
            throw std::runtime_error("arm_pc_file");
        }
        std::fprintf(out, "ARM_PC_SAMPLE\t%u\t%s\t%u\t%u", seed ? 2u : 1u, uuid, first, last);
        if (seed) std::fprintf(out, "\t%u", seed);
        std::fprintf(out, "\nCOUNTS\t%zu\t%u\t%u\t%u\n", samples.size(), other, dropped, errors);
        for (unsigned i = 0; i < boundaries.size(); ++i) {
            std::fprintf(out, "B\t%u\t%llu", first - 1 + i, boundaries[i]);
            if (seed) std::fprintf(out, "\t%llu", owner_cpu[i]);
            std::fputc('\n', out);
        }
        size_t k = 1;
        for (size_t i = 0; i < samples.size(); ++i) {
            const auto s = samples[i];
            while (s.ns >= boundaries[k]) ++k;
            std::fprintf(out, "S\t%zu\t%llu\t", first - 1 + k, s.ns);
            if (s.offset == outside) std::fputc('-', out);
            else std::fprintf(out, "%llu", s.offset);
            if (seed) {
                const auto& a = activity[i];
                std::fprintf(out, "\t%llu\t%llu\t%llu\t%u", a.end, a.before, a.after, unsigned(a.running));
            }
            std::fputc('\n', out);
        }
        const bool failed = std::ferror(out);
        if (std::fclose(out) || failed || !own_file()) throw std::runtime_error("arm_pc_write");
        close(fd);
        fd = -1;
        first = 0;
    }

public:
    explicit ArmPcSample(unsigned limit) {
        const auto* value = std::getenv("PS5_ARM_PC_SAMPLE");
        if (const auto* requested = std::getenv("PS5_ARM_PC_ACTIVE_SEED")) {
            seed = number(requested);
            if (!value) throw std::runtime_error("arm_pc_window");
        }
        if (!value) return;
        const auto* native = std::getenv("PS5_EXPERIMENT_ARM_NATIVE");
        if (!native || std::string_view(native) != "1") throw std::runtime_error("arm_pc_requires_native");
        const std::string_view window(value);
        const auto colon = window.find(':');
        if (colon == window.npos) throw std::runtime_error("arm_pc_window");
        first = number(window.substr(0, colon));
        last = number(window.substr(colon + 1));
        if (first < 2 || last < first || last > limit || last - first >= 600)
            throw std::runtime_error("arm_pc_window");
        std::fprintf(stderr, "ARM_PC_SAMPLE unscored first=%u last=%u\n", first, last);
        image();
        samples.reserve(capacity);
        boundaries.reserve(last - first + 2);
        if (seed) {
            activity.reserve(capacity);
            owner_cpu.reserve(last - first + 2);
        }
    }

    ~ArmPcSample() {
        stop();
        if (fd >= 0) {
            if (own_file()) unlink(path);
            close(fd);
        }
    }

    bool active(unsigned sequence) const {
        return seed && first && sequence >= first - 1 && sequence <= last;
    }

    void returned(unsigned sequence, uint64_t ns, uint64_t cpu = 0, uint64_t handoffs = 0) {
        if (!first || (boundaries.empty() && sequence < first - 1)) return;
        if (sequence != first - 1 + boundaries.size() || !ns ||
            (!boundaries.empty() && (ns <= boundaries.back() || caller != std::this_thread::get_id())))
            throw std::runtime_error("arm_pc_sequence");
        if (seed) {
            if (!cpu || (!owner_cpu.empty() && (cpu < owner_cpu.back() || handoffs != prior_handoffs)))
                throw std::runtime_error("arm_pc_owner_cpu");
            owner_cpu.push_back(cpu);
            prior_handoffs = handoffs;
        }
        boundaries.push_back(ns);
        if (sequence == first - 1) {
            fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd < 0) throw std::runtime_error("arm_pc_file");
            caller = std::this_thread::get_id();
            owner = mach_thread_self();
            if (!MACH_PORT_VALID(owner)) throw std::runtime_error("arm_pc_owner");
            helper = std::thread([this] { sample(); });
        } else if (sequence == last) finish();
    }
};
}
#endif
