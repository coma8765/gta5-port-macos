// Preload the same shared input channel used by the macOS launcher.
#include "macos/guest_keyboard.hpp"
#include "macos/pad_channel.hpp"
#include "scoped_live.hpp"

#include <charconv>
#include <cstdio>
#include <unistd.h>

using namespace ps5::macos;

static bool prepare(int argc, char** argv, unsigned& poll, uint16_t& key) {
    if (argc < 6 || std::string_view(argv[5]) != "--execute-scoped") return false;
    ps5::runtime::live_profile::Checkpoints options;
    if (!options.parse(argc - 3, argv + 3) || !options.load || !options.pad_stdin) return false;

    const std::string_view direction(argv[1]), number(argv[2]);
    if (direction == "up") key = 0x7e;
    else if (direction == "down") key = 0x7d;
    else if (direction == "left") key = 0x7b;
    else if (direction == "right") key = 0x7c;
    else if (direction == "confirm" || direction == "cross") key = 0x31; // Space
    else if (direction == "neutral") key = 0;
    else return false;
    const auto end = number.data() + number.size();
    const auto result = std::from_chars(number.data(), end, poll);
    // Reserve reset, unpublished slot and release. Overflow drops queued edges.
    return result.ec == std::errc{} && result.ptr == end && poll && poll <= PadChannel::capacity - 3;
}

int main(int argc, char** argv) {
    unsigned poll{};
    uint16_t key{};
    if (!prepare(argc, argv, poll, key)) {
        std::fprintf(stderr, "usage: scoped_pad_tap up|down|left|right|confirm|cross|neutral POLL(1..%zu) PATH_TO_PS5_LIVE "
                     "IMAGE --execute-scoped --pad-stdin --checkpoint-load FILE [options]\n",
                     PadChannel::capacity - 3);
        return 2;
    }

    std::unique_ptr<FILE, decltype(&fclose)> file(std::tmpfile(), fclose);
    int fd = file ? fileno(file.get()) : -1;
    if (fd < 0 || ftruncate(fd, sizeof(PadChannel))) {
        std::perror("pad file");
        return 1;
    }
    auto channel = map_pad(fd, true);
    if (!channel) {
        std::fputs("cannot map pad channel\n", stderr);
        return 1;
    }
    for (unsigned i = 1; i < poll; ++i) channel->publish({}, false);
    GuestKeyboard keyboard;
    keyboard.observe([&](auto input, bool reset, bool motion) { channel->publish(input, reset, motion); });
    if (!key) {
        // Keep the same live source, poll schedule and release slot as a tap.
        channel->publish({}, false);
        channel->publish({}, false);
    } else if (!keyboard.key(key, true) || !keyboard.key(key, false)) return 1;

    // stdin may have been closed when tmpfile acquired its descriptor.
    int input = dup(fd);
    file.reset();
    if (input < 0 || dup2(input, STDIN_FILENO) < 0) {
        std::perror("pad stdin");
        return 1;
    }
    close(input);
    execv(argv[3], argv + 3);
    std::perror("execv");
    return 1;
}
