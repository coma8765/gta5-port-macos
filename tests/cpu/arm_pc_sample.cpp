// Exercise self-sampling in a signed, synthetic process with no guest input.
#include "arm_pc_sample.hpp"
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <exception>
#include <filesystem>
#include <fstream>
#include <mach-o/dyld.h>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <thread>

namespace {
namespace fs = std::filesystem;
using ps5::runtime::live_profile::ArmPcSample;
using Clock = std::chrono::steady_clock;
constexpr auto output = "arm-pc.tsv";
constexpr auto selector = "PS5_ARM_PC_SAMPLE";
constexpr auto native = "PS5_EXPERIMENT_ARM_NATIVE";

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
void rejected(auto action) {
    try { action(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error("invalid capture accepted");
}
uint64_t now() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(Clock::now().time_since_epoch()).count();
}
void private_file() {
    struct stat info{};
    require(!lstat(output,&info) && S_ISREG(info.st_mode) && (info.st_mode & 0777) == 0600,
            "expected a private regular capture");
}

// Keep the CPU busy at an independently identifiable host symbol. Avoid
// assuming a fixed instruction count, code layout or absolute load address.
[[gnu::noinline]] uint64_t busy(uint64_t x) {
    const auto end = Clock::now() + std::chrono::milliseconds(150);
    do {
        for (unsigned i = 0; i < 4096; ++i) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
        }
    } while (Clock::now() < end);
    return x;
}

void exercise() {
    require(!unsetenv(selector) && !setenv(native,"1",1), "test environment");
    {
        ArmPcSample off(5);
        for (unsigned i = 1; i <= 5; ++i) off.returned(i,now());
    }
    require(!fs::exists(output), "capture without opt-in");
    for (auto bad : {"1:2","3:2","02:3","2:6","2","2:3x","2:4294967296"}) {
        require(!setenv(selector,bad,1), "test selector");
        rejected([] { ArmPcSample sample(5); });
    }
    require(!setenv(selector,"2:602",1), "oversized window");
    rejected([] { ArmPcSample sample(602); });
    require(!setenv(selector,"3:4",1) && !unsetenv(native), "test selector");
    rejected([] { ArmPcSample sample(5); });
    require(!setenv(native,"0",1), "disabled native");
    rejected([] { ArmPcSample sample(5); });
    require(!setenv(native,"1",1), "native opt-in");
    {
        ArmPcSample incomplete(5);
        incomplete.returned(1,now());
        require(!fs::exists(output), "early output");
        incomplete.returned(2,now());
        private_file();
    }
    require(!fs::exists(output), "abandoned output");
    rejected([] {
        ArmPcSample skipped(5);
        skipped.returned(2,now());
        skipped.returned(4,now());
    });
    require(!fs::exists(output), "partial capture after missing boundary");
    rejected([] {
        ArmPcSample stalled(5);
        const auto time = now();
        stalled.returned(2,time);
        stalled.returned(3,time);
    });
    require(!fs::exists(output), "partial capture after repeated timestamp");
    rejected([] {
        ArmPcSample changed(5);
        changed.returned(2,now());
        std::exception_ptr failure;
        std::thread other([&] {
            try { changed.returned(3,now()); }
            catch (...) { failure = std::current_exception(); }
        });
        other.join();
        if (failure) std::rethrow_exception(failure);
    });
    require(!fs::exists(output), "partial capture after thread change");
    // Incomplete cleanup must leave a replacement at the same name alone.
    {
        ArmPcSample replaced(5);
        replaced.returned(2,now());
        fs::rename(output,"original");
        std::ofstream(output) << "keep\n";
    }
    require(fs::exists(output), "replacement deleted");
    rejected([] {
        ArmPcSample collision(5);
        collision.returned(2,now());
    });
    std::string original;
    require((std::ifstream(output) >> original) && original == "keep" && fs::file_size(output) == 5,
            "existing output modified");
    fs::remove(output);

    std::array<uint64_t,6> times{};
    {
        ArmPcSample sample(5);
        for (unsigned i = 1; i <= 5; ++i) {
            if (i == 3 || i == 4) require(busy(i) != 0, "busy loop");
            times[i] = now();
            sample.returned(i,times[i]);
        }
    }
    private_file();
    std::ifstream in(output);
    std::string tag, uuid;
    unsigned version, first, last, count, outside, dropped, errors;
    require((in >> tag >> version >> uuid >> first >> last) && tag == "ARM_PC_SAMPLE" &&
            version == 1 && first == 3 && last == 4 && uuid.size() == 32 &&
            uuid.find_first_not_of("0123456789abcdef") == std::string::npos, "bad header");
    require((in >> tag >> count >> outside >> dropped >> errors) && tag == "COUNTS" &&
            count && !dropped && !errors, "incomplete capture");
    for (unsigned i = 2; i <= 4; ++i) {
        unsigned frame;
        uint64_t time;
        require((in >> tag >> frame >> time) && tag == "B" && frame == i && time == times[i],
                "wrong frame marker");
    }
    const auto base = reinterpret_cast<uintptr_t>(_dyld_get_image_header(0));
    Dl_info fn{};
    const auto symbol = reinterpret_cast<const void*>(&busy);
    require(dladdr(symbol,&fn) && fn.dli_saddr == symbol &&
            reinterpret_cast<uintptr_t>(fn.dli_fbase) == base, "busy symbol unavailable");
    std::array<unsigned,6> hits{};
    unsigned other = 0;
    for (unsigned i = 0; i < count; ++i) {
        unsigned frame;
        uint64_t time;
        std::string field;
        require((in >> tag >> frame >> time >> field) && tag == "S" && (frame == 3 || frame == 4) &&
                times[frame-1] <= time && time < times[frame], "sample outside frame");
        if (field == "-") { ++other; continue; }
        uintptr_t offset;
        auto end = field.data() + field.size();
        auto parsed = std::from_chars(field.data(),end,offset);
        Dl_info found{};
        require(parsed.ec == std::errc{} && parsed.ptr == end && offset <= UINTPTR_MAX-base &&
                dladdr(reinterpret_cast<const void*>(base+offset),&found) &&
                found.dli_fbase == fn.dli_fbase, "invalid image-relative sample");
        if (found.dli_saddr == fn.dli_saddr) ++hits[frame];
    }
    require(!(in >> tag) && other == outside && hits[3] && hits[4], "missing busy-loop samples");
    std::printf("arm_pc_sample: %u samples, %u busy-loop hits across two frames\n",count,hits[3]+hits[4]);
}
}

int main() try {
    char dir[] = "pc-test-XXXXXX";
    require(mkdtemp(dir), "test directory");
    const auto parent = fs::current_path();
    fs::current_path(dir);
    try { exercise(); }
    catch (...) {
        fs::current_path(parent);
        fs::remove_all(dir);
        throw;
    }
    fs::current_path(parent);
    fs::remove_all(dir);
} catch (const std::exception& e) {
    std::fprintf(stderr,"arm_pc_sample: %s\n",e.what());
    return 1;
}
