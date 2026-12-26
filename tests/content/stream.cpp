// Host-only benchmark. No argument generates a sparse split install.
// An optional split root is only opened for reads. No archive bytes are logged.
#include "ps5/content.hpp"

#include <array>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iostream>
#include <random>
#include <stdexcept>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace ps5::content;

namespace {
constexpr std::array archives{"levels_concat.rpf", "audio_concat.rpf"};
constexpr uint64_t boundary = 1ull << 32;
constexpr size_t workers = 4;
constexpr size_t requests = 512;
constexpr size_t block = 64 << 10;

struct Range {
    size_t file;
    uint64_t offset;
};
using Schedule = std::array<Range, requests>;

Schedule schedule(const fs::path& app) {
    Schedule plan;
    std::mt19937_64 random(20261226);
    std::array<uint64_t, archives.size()> sizes{};
    size_t i = 0;
    for (size_t file = 0; file < archives.size(); ++file) {
        auto size = fs::file_size(app/archives[file]);
        sizes[file] = size;
        if (size < boundary + 17 + block) throw std::runtime_error("archive too small");
        plan[i++] = {file, 0};
        plan[i++] = {file, boundary - 31};
        plan[i++] = {file, boundary + 17};
        plan[i++] = {file, size - block};
    }
    for (; i < plan.size(); ++i) {
        size_t file = random() % archives.size();
        plan[i] = {file, random() % (sizes[file] - block + 1)};
    }
    return plan;
}

using Files = std::array<std::ifstream, archives.size()>;

void measure(const char* pass, const Tree& tree, const Schedule& plan, Files& reference) {
    using Clock = std::chrono::steady_clock;
    std::vector<Bytes> results(plan.size());
    std::array<std::future<void>, workers> tasks;
    std::promise<void> start;
    auto ready = start.get_future().share();
    for (size_t w = 0; w < workers; ++w) {
        tasks[w] = std::async(std::launch::async, [&, w, ready] {
            ready.get();
            for (size_t i = w; i < plan.size(); i += workers) {
                auto [file, offset] = plan[i];
                results[i] = tree.read(archives[file], offset, block);
            }
        });
    }
    auto begin = Clock::now();
    start.set_value();
    for (auto& task : tasks) task.get();
    double seconds = std::chrono::duration<double>(Clock::now() - begin).count();

    // Keep independent host reads out of the measured interval and avoid
    // priming the first pass with reference data.
    Bytes expected(block);
    size_t high = 0;
    for (size_t i = 0; i < plan.size(); ++i) {
        auto [file, offset] = plan[i];
        high += offset >= boundary;
        reference[file].seekg(offset).read(reinterpret_cast<char*>(expected.data()), block);
        if (results[i] != expected)
            throw std::runtime_error("archive mismatch at request " + std::to_string(i));
    }
    std::cout << "pass=" << pass << " os_cache=uncontrolled workers=" << workers
              << " verified_reads=" << plan.size() << " reads_ge_4GiB=" << high
              << " bytes=" << plan.size() * block << " seconds=" << seconds
              << " MiB/s=" << plan.size() * block / 1048576.0 / seconds << '\n';
}

void run(const fs::path& root) {
    auto tree = open_tree(root);
    auto app = root/"app0";
    Files reference;
    for (size_t f = 0; f < archives.size(); ++f) {
        auto item = tree->stat(archives[f]);
        if (!item || item->directory || item->size != fs::file_size(app/archives[f]))
            throw std::runtime_error("archive metadata mismatch");
        reference[f].exceptions(std::ios::failbit | std::ios::badbit);
        reference[f].open(app/archives[f], std::ios::binary);
    }
    auto plan = schedule(app);
    measure("cold", *tree, plan, reference);
    measure("warm", *tree, plan, reference);
}

void generated() {
    auto pattern = (fs::temp_directory_path()/"stream-XXXXXX").string();
    if (!mkdtemp(pattern.data())) throw std::runtime_error("temporary directory failed");
    struct Temp {
        fs::path root;
        ~Temp() { std::error_code ec; fs::remove_all(root, ec); }
    } temp{pattern};
    auto app = temp.root/"app0";
    fs::create_directory(app);
    fs::create_directories(temp.root/"source/sce_module");
    std::ofstream(temp.root/"source/eboot.bin") << "test";
    std::array<std::ofstream, archives.size()> files;
    for (size_t f = 0; f < archives.size(); ++f) {
        files[f].exceptions(std::ios::failbit | std::ios::badbit);
        files[f].open(app/archives[f], std::ios::binary);
        files[f].seekp((3 + f) * boundary + 123).put('x').flush();
    }
    // Populate every sampled range so truncated offsets and swapped files
    // cannot silently pass by returning zero-filled holes.
    std::mt19937 random(42);
    Bytes data(block);
    for (auto [file, offset] : schedule(app)) {
        for (auto& byte : data) byte = static_cast<uint8_t>(random());
        files[file].seekp(offset).write(reinterpret_cast<const char*>(data.data()), block);
    }
    for (auto& file : files) file.close();
    run(temp.root);
}
}

int main(int argc, char** argv) try {
    if (argc == 1) generated();
    else if (argc == 2) run(argv[1]);
    else throw std::runtime_error("usage: archive_stream_bench [split-root]");
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
