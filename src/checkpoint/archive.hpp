#pragma once

#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <utility>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace ps5::checkpoint {
using Digest = std::array<uint8_t, 32>;
class Hash {
    CC_SHA256_CTX state;
public:
    Hash() { CC_SHA256_Init(&state); }
    void add(const void* p, size_t n) {
        auto data = static_cast<const uint8_t*>(p);
        while (n) {
            auto count = std::min<size_t>(n, 1u << 30);
            CC_SHA256_Update(&state, data, count);
            data += count;
            n -= count;
        }
    }
    template<class T> void scalar(T value) requires std::is_arithmetic_v<T> {
        add(&value, sizeof(value));
    }
    void string(std::string_view s) { scalar(s.size()); add(s.data(), s.size()); }
    Digest finish() {
        Digest d;
        CC_SHA256_Final(d.data(), &state);
        return d;
    }
};

// Visit data members individually. Padding, vtables and host pointers have no wire format.
struct Field { template<class T> operator T() const; };
template<class T, size_t... I>
consteval size_t fields(std::index_sequence<I...>) {
    if constexpr (requires { T{(void(I), Field{})...}; }) return sizeof...(I);
    else if constexpr (sizeof...(I)) return fields<T>(std::make_index_sequence<sizeof...(I)-1>{});
    else return 0;
}

class Archive {
    using Clock = std::chrono::steady_clock;
    Clock::time_point epoch = Clock::now();
    FILE* out{};
    Hash hash;
    std::vector<uint8_t> input;
    size_t cursor{};
    uint64_t written{}, save_limit = UINT64_MAX;
    // Host policy only. A file cannot opt itself into larger allocations.
    const bool extended{};
    std::function<void()> check;
    static constexpr size_t chunk = 1u << 20;
    uint64_t file_limit() const { return (extended ? 5ull : 3ull) << 30; }
    static void require(bool ok) {
        if (!ok) throw std::runtime_error("checkpoint_invalid");
    }
    template<class T> void aggregate(T& v) {
        constexpr auto member_count = fields<T>(std::make_index_sequence<16>{});
        // C++20 has no structured binding packs. Adding an aggregate
        // with more fields requires a named checkpoint method.
#define PS5_VISIT_MEMBERS(N, ...) if constexpr (member_count == N) { auto& [__VA_ARGS__] = v; (*this)(__VA_ARGS__); }
        PS5_VISIT_MEMBERS(1, a)
        else PS5_VISIT_MEMBERS(2, a, b)
        else PS5_VISIT_MEMBERS(3, a, b, c)
        else PS5_VISIT_MEMBERS(4, a, b, c, d)
        else PS5_VISIT_MEMBERS(5, a, b, c, d, e)
        else PS5_VISIT_MEMBERS(6, a, b, c, d, e, f)
        else PS5_VISIT_MEMBERS(7, a, b, c, d, e, f, g)
        else PS5_VISIT_MEMBERS(8, a, b, c, d, e, f, g, h)
        else PS5_VISIT_MEMBERS(9, a, b, c, d, e, f, g, h, i)
        else PS5_VISIT_MEMBERS(10, a, b, c, d, e, f, g, h, i, j)
        else PS5_VISIT_MEMBERS(11, a, b, c, d, e, f, g, h, i, j, k)
        else PS5_VISIT_MEMBERS(12, a, b, c, d, e, f, g, h, i, j, k, l)
        else PS5_VISIT_MEMBERS(13, a, b, c, d, e, f, g, h, i, j, k, l, m)
        else PS5_VISIT_MEMBERS(14, a, b, c, d, e, f, g, h, i, j, k, l, m, n)
        else PS5_VISIT_MEMBERS(15, a, b, c, d, e, f, g, h, i, j, k, l, m, n, o)
        else PS5_VISIT_MEMBERS(16, a, b, c, d, e, f, g, h, i, j, k, l, m, n, o, p)
#undef PS5_VISIT_MEMBERS
        else static_assert(member_count, "requires an explicit checkpoint method");
    }
    template<class T> void item(T& v) {
        if constexpr (requires { v.checkpoint(*this); }) v.checkpoint(*this);
        else if constexpr (std::is_same_v<T, bool>) {
            uint8_t b = loading() ? 0 : v;
            bytes(&b, 1);
            require(b <= 1);
            v = b;
        } else if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T>) bytes(&v, sizeof(v));
        else if constexpr (std::is_same_v<T, Clock::time_point>) {
            auto ticks = v == Clock::time_point{} ? INT64_MIN :
                v == Clock::time_point::max() ? INT64_MAX :
                static_cast<int64_t>(uint64_t(v.time_since_epoch().count()) - epoch.time_since_epoch().count());
            item(ticks);
            if (loading()) v = ticks == INT64_MIN ? Clock::time_point{} :
                ticks == INT64_MAX ? Clock::time_point::max() :
                Clock::time_point(Clock::duration(uint64_t(ticks) + epoch.time_since_epoch().count()));
        } else if constexpr (requires { v.has_value(); v.emplace(); }) {
            bool present = v.has_value();
            item(present);
            if (!present) v.reset();
            else {
                if (loading()) v.emplace();
                item(*v);
            }
        } else if constexpr (requires { std::tuple_size<T>::value; }) {
            if constexpr (requires { v.data(); }) {
                for (auto& e : v) item(e);
            } else std::apply([&](auto&... x) { (*this)(x...); }, v);
        } else if constexpr (requires { v.size(); v.clear(); }) {
            uint64_t count = v.size();
            item(count);
            using E = typename T::value_type;
            require(count <= (1ull << 30) / sizeof(E));
            if (loading()) require(count <= input.size() - cursor);
            if constexpr (requires { typename T::key_type; }) {
                if (loading()) {
                    v.clear();
                    for (uint64_t i = 0; i < count; ++i) {
                        typename T::key_type key{};
                        item(key);
                        if constexpr (requires { typename T::mapped_type; }) {
                            typename T::mapped_type value{};
                            item(value);
                            v.emplace(std::move(key), std::move(value));
                        } else v.emplace(std::move(key));
                    }
                    require(v.size() == count);
                } else for (auto& e : v) {
                    if constexpr (requires { typename T::mapped_type; }) {
                        auto key = e.first;
                        (*this)(key, e.second);
                    } else { auto key = e; item(key); }
                }
            } else {
                if (loading()) v.resize(count);
                if constexpr (sizeof(E) == 1 && std::is_integral_v<E> && requires { v.data(); })
                    bytes(v.data(), count);
                else for (auto& e : v) item(e);
            }
        } else if constexpr (std::is_empty_v<T>) return;
        else if constexpr (std::is_aggregate_v<T>) aggregate(v);
        else static_assert(std::is_empty_v<T>, "unsupported checkpoint field");
    }
public:
    Archive() = default;
    explicit Archive(bool extended, std::function<void()> poll = {})
        : extended(extended), check(std::move(poll)) {}
    void poll() const { if (check) check(); }
    // The automatic owner can additionally cover the 8 GiB direct pool.
    // Keep the old total-byte ceiling for chunks actually stored in the file.
    struct MappingBudget {
        uint64_t coverage, payload;
        void map(uint64_t bytes) {
            if (bytes > coverage) throw std::runtime_error("checkpoint_mapping_range");
            coverage -= bytes;
        }
        void store(uint64_t bytes) {
            if (bytes > payload) throw std::runtime_error("checkpoint_mapping_payload");
            payload -= bytes;
        }
    };
    MappingBudget mapping_budget(bool native_owner) const {
        const auto bytes = (extended ? 4ull : 2ull) << 30;
        return {extended && native_owner ? 12ull << 30 : bytes, bytes};
    }
    uint64_t mapping_count_limit() const { return extended ? 262144ull : 131072ull; }
    Archive(const Archive&) = delete;
    Archive& operator=(const Archive&) = delete;
    bool loading() const { return !out; }
    uint64_t bytes_written() const { return written; }
    void resume_clock() { if (loading()) epoch = Clock::now(); }
    template<class... T> void operator()(T&... values) { (item(values), ...); }
    // Borrow from the already verified private image until the visitor returns.
    const uint8_t* take(size_t n) {
        poll();
        require(loading() && n <= input.size() - cursor);
        cursor += n;
        return input.data() + cursor - n;
    }
    void bytes(void* data, size_t n) {
        if (!n) return;
        if (check) {
            while (n > chunk) {
                bytes(data, chunk);
                data = static_cast<uint8_t*>(data) + chunk;
                n -= chunk;
            }
            poll();
        }
        if (loading()) {
            std::memcpy(data, take(n), n);
        } else {
            require(n <= file_limit() - 32 - written);
            if (written + n + 32 > save_limit) throw std::runtime_error("checkpoint_byte_limit");
            written += n;
            hash.add(data, n);
            if (fwrite(data, 1, n, out) != n) throw std::runtime_error("checkpoint_write");
        }
    }
    // Verify a private, immutable copy before decoding even the first length.
    template<class Visit> void load(const char* path, Digest identity, Visit visit) {
        poll();
        std::unique_ptr<FILE, decltype(&fclose)> file(nullptr, fclose);
        if (check) {
            // A FIFO must not block a cancelled native launch in fopen.
            const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            require(fd >= 0);
            file.reset(fdopen(fd, "rb"));
            if (!file) close(fd);
        } else file.reset(fopen(path, "rb"));
        struct stat st{};
        require(file && !fstat(fileno(file.get()), &st) && S_ISREG(st.st_mode) &&
                st.st_size >= 64 && uint64_t(st.st_size) <= file_limit());
        if (check) require(st.st_uid == getuid() && !(st.st_mode & 0077));
        poll();
        input.reserve(st.st_size - 32);
        Digest expected, actual;
        while (input.size() < size_t(st.st_size - 32)) {
            poll();
            const size_t offset = input.size();
            const size_t n = std::min(chunk, size_t(st.st_size - 32) - offset);
            input.resize(offset + n);
            require(fread(input.data() + offset, 1, n, file.get()) == n);
            hash.add(input.data() + offset, n);
        }
        require(fread(expected.data(), 1, 32, file.get()) == 32);
        require(hash.finish() == expected);
        item(actual);
        if (identity != actual) throw std::runtime_error("checkpoint_incompatible");
        epoch = Clock::now();
        poll();
        visit(*this);
        poll();
        require(cursor == input.size());
    }
    template<class Visit> void save(const char* path, Digest identity, Visit visit,
                                    uint64_t limit = UINT64_MAX, struct stat* published = nullptr) {
        save_limit = limit;
        poll();
        std::string temp = std::string(path) + ".XXXXXX";
        int fd = mkstemp(temp.data());
        if (fd < 0) throw std::runtime_error("checkpoint_create");
        try {
            std::unique_ptr<FILE, decltype(&fclose)> file(fdopen(fd, "wb"), fclose);
            if (!file) { close(fd); throw std::runtime_error("checkpoint_create"); }
            out = file.get();
            item(identity);
            visit(*this);
            auto digest = hash.finish();
            if (fwrite(digest.data(), 1, 32, out) != 32 || fflush(out) || fsync(fd))
                throw std::runtime_error("checkpoint_publish");
            poll();
            if (published && fstat(fd, published)) throw std::runtime_error("checkpoint_publish");
            if (link(temp.c_str(), path)) throw std::runtime_error("checkpoint_publish");
        } catch (...) { unlink(temp.c_str()); throw; }
        unlink(temp.c_str());
    }
};
}
