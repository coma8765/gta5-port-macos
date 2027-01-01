#pragma once

#include "../anyps5/compute_calls.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>

namespace compute_calls {
inline Request read(std::ifstream& stream, std::streamoff size) {
    if (size <= 0 || size > Request::prefix + ps5::gpu::max_submission_bytes)
        throw std::runtime_error("invalid_compute_request_size");
    std::vector<uint8_t> bytes(size);
    if (!stream.read(reinterpret_cast<char*>(bytes.data()), size))
        throw std::runtime_error("short_compute_request");
    try {
        return Request::decode(bytes);
    } catch (const ps5::gpu::Error& e) {
        throw std::runtime_error(e.reason);
    }
}

inline void report(const std::string& file, const std::string& phase, const Site& site) {
    std::cout << "C\t" << file << '\t' << phase << '\t' << site.call.programCounter
              << '\t' << site.source << '\t' << site.call.userDataRegister << '\t'
              << site.call.linkRegister << '\t' << site.bytes << '\t' << site.digest << '\n';
}
}
