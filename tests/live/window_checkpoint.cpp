#include "window_checkpoint.hpp"
#include <unistd.h>

using ps5::runtime::live_profile::WindowCheckpoint;
namespace fs = std::filesystem;

int main() {
    char name[] = "/tmp/window-pad-XXXXXX";
    if (!mkdtemp(name)) return 1;
    const fs::path dir(name);
    const auto path = dir / "original";
    {
        WindowCheckpoint first(path, nullptr);
        first.sample({123, 1, 2, 3, 4, 5, 6, 789});
        first.submit(1);
        first.sample({456}); // Poll before prior GPU completion.
        first.retire(1);
        first.submit(2);
        first.retire(2);
        first.submit(3);
        first.retire(3);
        first.sample({777});
        first.submit(4); // Never retired.
    }
    std::ofstream(path, std::ios::app) << "4 1 777";
    {
        WindowCheckpoint replay(dir / "copy", path.c_str());
        auto p = replay.sample({});
        if (p.buttons != 123 || p.left_x != 1 || p.left_y != 2 || p.right_x != 3 ||
            p.right_y != 4 || p.l2 != 5 || p.r2 != 6 || p.timestamp != 789) return 2;
        replay.submit(1);
        if (replay.sample({}).buttons != 456) return 3;
        replay.retire(1);
        replay.submit(2);
        replay.retire(2);
        replay.submit(3);
        replay.retire(3);
        if (replay.sample({42}).buttons != 42) return 4;
    }
    try {
        WindowCheckpoint mismatch(dir / "short", path.c_str());
        mismatch.submit(1);
        return 5;
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()) != "window_checkpoint_pad_mismatch") return 6;
    }
    std::ofstream(path) << "PS5PAD1\n1 4097\n";
    try {
        WindowCheckpoint bad(dir / "bad", path.c_str());
        return 7;
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()) != "invalid_window_checkpoint") return 8;
    }
    fs::remove_all(dir);
}
