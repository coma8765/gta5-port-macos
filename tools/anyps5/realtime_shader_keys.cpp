#include "realtime_shader_key.hpp"

#include <fstream>
#include <iostream>

int main() {
    using namespace ps5::gpu;
    std::string path;
    while (std::getline(std::cin, path)) {
        try {
            std::ifstream input(path, std::ios::binary | std::ios::ate);
            const auto end = input.tellg();
            if (!input || end <= 0 || end > 16 * 1024 * 1024)
                throw Error{"realtime_shader_source_file", 0};
            std::vector<uint8_t> bytes(static_cast<size_t>(end));
            input.seekg(0);
            if (!input.read(reinterpret_cast<char*>(bytes.data()), bytes.size()))
                throw Error{"realtime_shader_source_read", 0};
            const auto capture = decode_submission(bytes);
            if (capture.origin != Origin::live)
                throw Error{"realtime_shader_source_not_live", 0};
            std::vector<Snapshot> snapshots;
            snapshots.reserve(capture.resources.size());
            for (const auto& resource : capture.resources)
                snapshots.push_back({resource.address, resource.bytes});
            const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, snapshots},
                capture.commands.address, FramePolicy::generic);
            std::cout << "frame " << path << '\n';
            for (const auto& event : frame.events) {
                const auto* draw = std::get_if<CommandEvent>(&event);
                if (!draw || draw->kind != CommandKind::draw) continue;
                const auto key = realtime_shader_key(capture, *draw, snapshots);
                std::cout << draw->offset << ' ' << key << '\n';
            }
        } catch (const Error& error) {
            std::cerr << error.reason << " packet_word_offset=" << error.offset << '\n';
            return 1;
        }
    }
}
