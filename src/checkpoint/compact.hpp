#pragma once

#include "output.hpp"
#include <zlib.h>

#include <cstdio>
#include <vector>

namespace ps5::checkpoint {
namespace compact {
// Native archive byte order. Each record stores the payload length and
// its CRC32 seeded by the expected expanded length. The final uint64_t
// gives the complete expanded archive size,
// including the original digest. Only the last block can be short.
inline constexpr std::array<uint8_t,8> magic{'P','S','5','C','M','P',0,1};
inline constexpr size_t block = 64 * 1024;

inline void require(bool ok) {
    if (!ok) throw std::runtime_error("checkpoint_invalid");
}
}

class CompactOutput : public Output {
    const uint64_t limit;
    uint64_t expanded{}, stored{};
    size_t used{};
    std::array<uint8_t,compact::block> raw;
    std::vector<uint8_t> encoded;

    void emit(const void* data, size_t n) {
        compact::require(n <= limit - stored);
        Output::write(data,n);
        stored += n;
    }

    void flush_block() {
        if (!used) return;
        uLongf length = encoded.size();
        compact::require(compress2(encoded.data(),&length,raw.data(),used,1) == Z_OK);
        const uint8_t* payload = length < used ? encoded.data() : raw.data();
        const uint32_t size = uint32_t(std::min<size_t>(length,used));
        const uint32_t checksum = uint32_t(crc32(used,payload,size));
        emit(&size,sizeof(size));
        emit(&checksum,sizeof(checksum));
        emit(payload,size);
        used = 0;
    }

public:
    CompactOutput(const char* path, uint64_t limit)
        : Output(path,nullptr,limit), limit(limit), encoded(compressBound(compact::block)) {
        emit(compact::magic.data(),compact::magic.size());
    }

    void write(const void* data, size_t n) override {
        compact::require(n <= limit - expanded);
        expanded += n;
        auto p = static_cast<const uint8_t*>(data);
        while (n) {
            const auto count = std::min(raw.size()-used,n);
            std::memcpy(raw.data()+used,p,count);
            used += count;
            p += count;
            n -= count;
            if (used == raw.size()) flush_block();
        }
    }

    bool publish(const char* path) override {
        compact::require(expanded != 0);
        flush_block();
        emit(&expanded,sizeof(expanded));
        return Output::publish(path);
    }
};

inline void read_compact(FILE* file, uint64_t disk_size, uint64_t limit, std::vector<uint8_t>& dest) {
    using compact::require;
    uint64_t total{};
    require(file && disk_size <= limit && disk_size > compact::magic.size() + sizeof(total));
    require(!std::fseek(file,0,SEEK_END));
    const auto end = std::ftell(file);
    require(end >= 0 && uint64_t(end) == disk_size);
    require(!std::fseek(file,-long(sizeof(total)),SEEK_END) &&
            std::fread(&total,1,sizeof(total),file) == sizeof(total) &&
            total && total <= limit && total <= dest.max_size());
    require(!std::fseek(file,0,SEEK_SET));
    uint64_t remaining = disk_size - sizeof(total);
    auto read = [&](void* data, size_t n) {
        require(n <= remaining && std::fread(data,1,n,file) == n);
        remaining -= n;
    };
    std::array<uint8_t,compact::magic.size()> magic{};
    read(magic.data(),magic.size());
    require(magic == compact::magic);
    // A DEFLATE match emits at most 258 bytes for at least two bits.
    // Exclude all record headers before bounding the expansion ratio.
    const auto blocks = 1 + (total-1)/compact::block;
    const auto headers = blocks * 2 * sizeof(uint32_t);
    require(remaining >= headers && (total-1)/1032 < remaining-headers);
    dest.clear();
    dest.reserve(total);
    std::array<uint8_t,compact::block> payload, raw;
    while (dest.size() < total) {
        uint32_t size{}, checksum{};
        read(&size,sizeof(size));
        read(&checksum,sizeof(checksum));
        const auto expected = std::min<size_t>(compact::block,total-dest.size());
        require(size && size <= expected);
        read(payload.data(),size);
        require(crc32(expected,payload.data(),size) == checksum);
        if (size == expected) {
            dest.insert(dest.end(),payload.data(),payload.data()+size);
        } else {
            uLong consumed = size;
            uLongf produced = expected;
            require(uncompress2(raw.data(),&produced,payload.data(),&consumed) == Z_OK &&
                    consumed == size && produced == expected);
            dest.insert(dest.end(),raw.data(),raw.data()+expected);
        }
    }
    require(remaining == 0);
}
}
