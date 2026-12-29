#include "cpu/cold_cache.hpp"
#include <CommonCrypto/CommonDigest.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>

using namespace ps5::cpu;
using namespace ps5::cpu::cold::cache;
namespace fs = std::filesystem;

namespace {
#define check(ok) do { if (!(ok)) throw std::runtime_error(#ok); } while (false)
struct Root {
    fs::path path;
    Root() {
        auto temp = (fs::temp_directory_path() / "ps5-recipes-XXXXXX").string();
        check(mkdtemp(temp.data()));
        path = temp;
        setenv("PS5_ARM_CACHE_ROOT", path.c_str(), 1);
    }
    ~Root() { fs::remove_all(path); }
};

// Exercise owner admission without allocating a full-size RX mapping.
constexpr bool admits(uint64_t base, uint64_t size) {
    return arm_native::owner_descriptor(1, 1, base, size, {}).compatible(3);
}
constexpr uint64_t end = 1ULL << 47, cap = 256ULL << 20;
static_assert(admits(1, 64ULL << 20) && admits(1, (64ULL << 20) + 1));
static_assert(admits(1, 144ULL << 20) && admits(end - cap, cap));
static_assert(!admits(1, cap + 1) && !admits(end - cap + 1, cap));
static_assert(!admits(UINT64_MAX, 2) && !admits(1, UINT64_MAX));
static_assert(!admits(0, 1) && !admits(1, 0));

using Image = std::array<uint8_t, 4096>;
Key identity(std::span<const uint8_t> image) {
    std::array<uint8_t, 32> digest{};
    CC_SHA256(image.data(), image.size(), digest.data());
    return {arm_native::owner_descriptor(1, 1, 0x200000, image.size(), digest)};
}

void test() {
    Root root;
    Image rx{0xff,0xc8,0x75,0xfc}; // DEC EAX, JNZ -4
    auto key = identity(rx);
    const Recipe batch[]{{0,4}};
    unsetenv("PS5_EXPERIMENT_ARM_COLD");
    unsetenv("PS5_ARM_COLD_CASE");
    check(store(key, rx, batch).status == Status::disabled && fs::is_empty(root.path));
    setenv("PS5_EXPERIMENT_ARM_COLD", "1", 1);
    check(load(key, rx).status == Status::missing && fs::is_empty(root.path));
    auto initial = store(key, rx, batch);
    check(initial.status == Status::stored && initial.writes == 1 && !initial.reads);
    setenv("PS5_ARM_COLD_CASE", "cold", 1);
    auto probe = load(key, rx);
    check(probe.status == Status::disabled && !probe.reads && !probe.lease);
    check(store(key, rx, batch).status == Status::disabled);
    setenv("PS5_ARM_COLD_CASE", "warm", 1);
    auto dir = root.path / "arm-recipes-v1";
    auto file = fs::directory_iterator(dir)->path();
    auto warm = load(key, rx);
    check(warm.status == Status::hit && warm.reads == 1 && !warm.writes && warm.lease &&
          warm.lease->recipes.front().offset == 0 &&
          warm.lease->recipes.front().size == 4 && warm.records == 1 && warm.bytes == fs::file_size(file));
    warm.report();
    check(store(key, rx, batch).status == Status::busy);
    warm.lease.reset();
    rx.back() ^= 1;
    check(load(key, rx).status == Status::image);
    auto changed = identity(rx);
    check(load(changed, rx).status == Status::missing);
    check(store(changed, rx, batch).status == Status::stored);
    rx.back() ^= 1;
    check(load(key, rx).status == Status::hit);
    auto stale = key;
    ++stale.descriptor.abi;
    check(load(stale, rx).status == Status::incompatible);
    stale = key;
    ++stale.revision;
    check(load(stale, rx).status == Status::incompatible);
    stale = key;
    stale.host ^= 1;
    check(load(stale, rx).status == Status::incompatible);
    stale = key;
    stale.options = 1;
    check(load(stale, rx).status == Status::missing);
    stale = key;
    stale.descriptor.image.base += 4096;
    check(load(stale, rx).status == Status::missing);
    const Recipe invalid[]{{4095,2}}, duplicate[]{{0,4},{0,4}};
    check(store(key, rx, invalid).status == Status::invalid);
    check(store(key, rx, duplicate).status == Status::invalid);
    check(store(key, rx, {}).status == Status::invalid);
    std::ofstream(dir / ".pending") << "incomplete";
    check(load(key, rx).status == Status::hit);
    check(store(key, rx, batch).status == Status::stored && !fs::exists(dir / ".pending"));
    {
        std::fstream stream(file, std::ios::binary | std::ios::in | std::ios::out);
        stream.seekp(144);
        stream.put(7);
    }
    auto damaged = load(key, rx);
    check(damaged.status == Status::corrupt && damaged.reads == 1 && !damaged.lease);
    {
        // Even a matching integrity tag must never permit an invalid
        // dependency or make an offset an approved PC.
        std::fstream stream(file, std::ios::binary | std::ios::in | std::ios::out);
        unsigned char record[44], checksum[32];
        stream.seekg(144);
        stream.read(reinterpret_cast<char*>(record), sizeof(record));
        record[3] = 0xff;
        CC_SHA256(record, sizeof(record), checksum);
        stream.seekp(112);
        stream.write(reinterpret_cast<char*>(checksum), sizeof(checksum));
        stream.write(reinterpret_cast<char*>(record), sizeof(record));
    }
    check(load(key, rx).status == Status::invalid);
    fs::resize_file(file, 1);
    check(load(key, rx).status == Status::corrupt);
    check(store(key, rx, batch).status == Status::stored);

    // A peer holding a lease blocks overwrite. After release, concurrent
    // publications can lose a nonblocking race but cannot tear the file.
    warm = load(key, rx);
    auto peer = fork();
    check(peer >= 0);
    if (peer == 0) _exit(store(key, rx, batch).status == Status::busy ? 0 : 1);
    int status{};
    check(waitpid(peer, &status, 0) == peer && status == 0);
    warm.lease.reset();
    peer = fork();
    check(peer >= 0);
    auto concurrent = store(key, rx, batch);
    const bool ok = concurrent.status == Status::stored || concurrent.status == Status::busy;
    if (peer == 0) _exit(ok ? 0 : 1);
    check(ok && waitpid(peer, &status, 0) == peer && status == 0);
    warm = load(key, rx);
    check(warm.status == Status::hit);
    // Keep every slot pinned. Neither an update nor eviction may silently
    // drop the checked-out entry. Release one other entry and retry.
    std::vector<std::shared_ptr<const Lease>> leases;
    rx.back() ^= 1;
    leases.push_back(load(changed, rx).lease);
    rx.back() ^= 1;
    for (size_t i = 1; i < max_entries-1; ++i) {
        auto candidate = key;
        candidate.options = i;
        check(store(candidate, rx, batch).status == Status::stored);
        leases.push_back(load(candidate, rx).lease);
    }
    check(std::ranges::all_of(leases, [](const auto& lease) { return bool(lease); }));
    stale = key;
    stale.options = max_entries;
    check(store(stale, rx, batch).status == Status::busy);
    leases.front().reset();
    auto put = store(stale, rx, batch);
    check(put.status == Status::stored && put.evicted == 1);
    check(load(key, rx).status == Status::hit && load(stale, rx).status == Status::hit);
    rx.back() ^= 1;
    check(load(changed, rx).status == Status::missing);
    check(std::distance(fs::directory_iterator(dir), {}) == max_entries);
    rx.back() ^= 1;
    fs::rename(dir, root.path / "held");
    fs::create_directory_symlink(root.path / "held", dir);
    check(load(key, rx).status == Status::io);
    check(store(key, rx, batch).status == Status::io);
}

void benchmark(size_t length, uint32_t count) {
    Root root;
    std::vector<uint8_t> image(length);
    std::vector<Recipe> recipes;
    for (uint32_t i = 0; i < count; ++i) {
        constexpr uint8_t loop[]{0x83,0xc0,1,0x83,0xe9,1,0x75,0xf8};
        std::copy_n(loop, sizeof(loop), image.data() + i*16);
        recipes.push_back({i*16, sizeof(loop)});
    }
    auto key = identity(image);
    auto put = store(key, image, recipes);
    check(put.status == Status::stored);
    std::array<uint64_t, 31> hits{}, misses{};
    for (size_t i = 0; i < hits.size(); ++i) {
        for (auto mode : {i%2, 1-i%2}) {
            key.options = mode;
            auto outcome = load(key, image);
            check(outcome.status == (mode ? Status::missing : Status::hit));
            (mode ? misses : hits)[i] = outcome.elapsed_ns;
        }
    }
    std::ranges::sort(hits);
    std::ranges::sort(misses);
    std::printf("image_bytes=%zu recipes=%u disk_bytes=%u store_ns=%llu hit_median_ns=%llu "
                "hit_p95_ns=%llu miss_median_ns=%llu miss_p95_ns=%llu\n",
                length, count, put.bytes, put.elapsed_ns, hits[15], hits[29], misses[15], misses[29]);
}
}

int main(int argc, char** argv) {
    test();
    if (argc == 2 && std::string_view(argv[1]) == "--benchmark") {
        benchmark(4096, 1);
        benchmark(2560*1024, 128);
    }
}
