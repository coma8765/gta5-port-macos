#include "checkpoint/archive.hpp"
#include "queue_completion.hpp"
#include "rolling_checkpoint.hpp"
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;
using namespace ps5::runtime::live_profile;
using ps5::checkpoint::Archive;

static void require(bool condition) {
    if (!condition) throw std::logic_error("rolling checkpoint regression");
}

int main() {
    auto tmp = (fs::temp_directory_path() / "rolling.XXXXXX").string();
    require(mkdtemp(tmp.data()));
    const auto dir = fs::path(tmp) / "states";
    RollingCheckpoint rotation(dir.c_str(), 10, 2, 9);
    QueueCompletion queue(1);
    auto ticket = queue.reserve();
    std::vector<uint64_t> attempts;
    auto run = [&](uint64_t calls) {
        rotation.boundary(calls, 150, [&](const char* path, struct stat& file) {
            attempts.push_back(calls);
            if (queue.busy()) throw std::runtime_error("checkpoint_queue_busy");
            bool interrupt = false;
            Archive archive(true, [&] {
                if (interrupt) throw std::runtime_error("cancelled");
            });
            archive.save(path, {}, [&](Archive& ar) {
                ar(calls);
                if (calls == 20) throw std::runtime_error("checkpoint_write");
                if (calls == 30) interrupt = true; // Final poll before publication.
                if (calls == 50) ar(calls, calls); // Evict by bytes even with only two files.
                if (calls == 80) for (int i = 0; i < 12; ++i) ar(calls);
            }, 150, &file);
        });
    };
    auto good = [&](uint64_t expected) {
        uint64_t restored{};
        Archive(true, [] {}).load((dir / (std::to_string(expected) + ".ps5state")).c_str(), {},
                                 [&](Archive& ar) { ar(restored); });
        require(restored == expected);
    };
    for (unsigned i = 9; i <= 14; ++i) { run(i); run(i); }
    queue.publish(ticket, [] {});
    for (unsigned i = 15; i <= 29; ++i) run(i);
    require(attempts == std::vector<uint64_t>{10, 15, 20});
    good(15);
    try {
        run(30);
        require(false);
    } catch (const std::runtime_error& e) {
        require(std::string_view(e.what()) == "cancelled");
    }
    good(15);
    require(std::distance(fs::directory_iterator(dir), {}) == 1);
    run(40);
    good(40);
    run(50);
    require(!fs::exists(dir / "40.ps5state") && !fs::exists(dir / "15.ps5state"));
    const auto unrelated = dir / "60.ps5state";
    std::ofstream(unrelated) << "untouched";
    run(60);
    require(fs::file_size(unrelated) == 9 && fs::file_size(dir / "50.ps5state") == 88);
    run(70);
    run(80);
    good(70);
    require(!fs::exists(dir / "80.ps5state") && fs::file_size(unrelated) == 9);
    run(90);
    require(attempts.back() == 80);

    // Replacing an old archive with a link must not authorize deleting it.
    const auto other = fs::path(tmp) / "other";
    RollingCheckpoint replaced(other.c_str(), 4, 1, 0);
    auto save = [&](const char* path, struct stat& file) {
        Archive(true).save(path, {}, [](Archive&) {}, 64, &file);
    };
    replaced.boundary(4, 64, save);
    fs::remove(other / "4.ps5state");
    fs::create_symlink(unrelated, other / "4.ps5state");
    replaced.boundary(8, 64, save);
    replaced.boundary(12, 64, save);
    require(fs::is_symlink(other / "4.ps5state") && fs::file_size(unrelated) == 9 &&
            fs::file_size(other / "8.ps5state") == 64 && !fs::exists(other / "12.ps5state"));

    RollingCheckpoint failing((fs::path(tmp) / "fail").c_str(), 4, 1, 0);
    unsigned failures = 0;
    for (unsigned i = 1; i <= 100; ++i) {
        failing.boundary(i, 64, [&](const char*, struct stat&) {
            ++failures;
            throw std::runtime_error("checkpoint_write");
        });
    }
    require(failures == 2);
    fs::remove_all(tmp);
}
