#include "checkpoint/archive.hpp"
#include "services/heap.hpp"
#include "services/random.hpp"
#include "services/guest_files.hpp"
#include "services/scoped_posix_io.hpp"

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("fallback files check at line " + std::to_string(line));
}

constexpr uint64_t length = (1ull << 32) + 17;
struct Tree final : content::Tree {
    mutable unsigned stats{};
    mutable std::stop_source cancel;
    uint64_t interrupt_at = UINT64_MAX;
    uint64_t fail_at = UINT64_MAX;
    bool fail{}, truncated{};
    std::vector<content::Entry> list(std::string_view path) const override {
        if (path.empty()) return {{"dir", 0, true}, {"huge", UINT64_MAX}};
        if (path == "dir") return {{"data", length}};
        throw std::logic_error("unexpected directory access");
    }
    std::optional<content::Entry> stat(std::string_view path) const override {
        ++stats;
        if (fail) throw std::runtime_error("stat");
        if (path.empty()) return content::Entry{"", 0, true};
        if (path == "dir") return content::Entry{"dir", 0, true};
        if (path == "dir/data") return content::Entry{"data", length};
        if (path == "huge") return content::Entry{"huge", UINT64_MAX};
        return std::nullopt;
    }
    content::Bytes read(std::string_view path, uint64_t offset, size_t n) const override {
        check(path == "dir/data" && offset < length && n <= length - offset);
        check(n > 0 && n <= (1u << 20));
        if (fail || offset >= fail_at) throw std::runtime_error("read");
        if (offset >= interrupt_at) cancel.request_stop();
        content::Bytes data(n - truncated);
        for (size_t i = 0; i < data.size(); ++i)
            data[i] = uint8_t((offset + i) ^ ((offset + i) >> 32));
        return data;
    }
};

struct Memory final : cpu::GuestMemory {
    static constexpr uint64_t base = 1ull << 33;
    content::Bytes data = content::Bytes((1u << 20) + 4096);
    bool writable{true};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        const auto at = address - base;
        if (at > data.size() || out.size() > data.size() - at) return cpu::CopyResult::unmapped;
        std::copy_n(data.begin() + at, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override {
        if (!writable) return cpu::CopyResult::protected_access;
        const auto at = address - base;
        if (at > data.size() || bytes.size() > data.size() - at) return cpu::CopyResult::unmapped;
        std::copy(bytes.begin(), bytes.end(), data.begin() + at);
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    Tree tree;
    Memory memory;
    services::GuestFiles files(tree), other(tree);
    const auto& [op, rd, pr, sk, cl, dents, entries] = services::fallback_file_nids;
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0) {
        return files.dispatch(nid, memory, {.rdi = a, .rsi = b, .rdx = c, .rcx = d});
    };
    constexpr auto base = Memory::base, out = base + 4096;
    constexpr uint64_t err = 0x80020000u, io = 0xffffffff80020000ull;
    auto open_path = [&](std::string_view path, unsigned flags = 0) {
        std::copy(path.begin(), path.end(), memory.data.begin());
        memory.data[path.size()] = 0;
        return call(op, base, flags);
    };
    {
        const auto& ids = services::posix_io_nids;
        auto io = [&](std::string_view id, uint64_t a, uint64_t b = 0, uint64_t c = 0) {
            return services::scoped_posix_io(id, other, memory, {.rdi=a, .rsi=b, .rdx=c}, base+128);
        };
        auto error = [&] {
            uint32_t result;
            std::memcpy(&result, memory.data.data()+128, 4);
            return result;
        };
        constexpr std::string_view path = "/app0/dir/data";
        std::copy(path.begin(), path.end(), memory.data.begin());
        check(io(ids[0], base, 1) == UINT32_MAX && error() == 30);
        const auto file = io(ids[0], base);
        check(file == 3 && error() == 30);
        check(io(ids[1], file, UINT64_MAX, 3) == UINT64_MAX && error() == 14);
        check(io(ids[1], file, out, 3) == 3 && memory.data[4098] == 2);
        check(io(ids[2], file, 0x8002000e) == 0x8002000e && io(ids[2], file, -1, 2) == length - 1);
        check(!io(ids[3], file, out) && io(ids[3], file, 0) == UINT32_MAX && error() == 14);
        check(io(ids[4], file, 0) == UINT32_MAX && error() == 22);
        check(io(ids[5], file) == UINT32_MAX && error() == 30);
        check(io(services::kernel_fchmod_nid, 127) == err + 9 && error() == 30);
        check(io(services::kernel_fchmod_nid, file) == err + 30);
        check(io(ids[6], file) == UINT32_MAX && error() == 30);
        check(io(ids[7], file, out, 1) == UINT64_MAX && error() == 9);
        check(io(ids[7], 1, out, 16) == 16 && io(ids[7], 2, 0, 1) == UINT64_MAX && error() == 14);
        for (auto id : {ids[8], ids[9]}) {
            check(io(id, file) == UINT64_MAX && error() == 38);
            check(io(id, 123) == UINT64_MAX && error() == 9);
        }
        for (size_t i=10; i<ids.size(); ++i) check(io(ids[i], base, base) == UINT32_MAX && error() == 30);
        check(io(ids[12], base, UINT64_MAX) == UINT32_MAX && error() == 14);
        check(!other.dispatch(cl, memory, {.rdi=file}));
        check(io(ids[1], file, out, 1) == UINT64_MAX && error() == 9);
        tree.stats = 0;
    }
    check(call(op, 0) == err + 14);
    check(call(op, base - 1) == err + 14);
    std::fill_n(memory.data.begin(), 4096, 'x');
    check(call(op, base) == err + 63);
    for (auto path : {"dir/data", "/app01/data", "/other/file"})
        check(open_path(path) == err + 13);
    for (auto path : {"/app0/../a", "/app0/./a", "/app0//a", "/app0/a\\b"})
        check(open_path(path) == err + 22);
    for (auto flags : {1, 2, 8, 0x200, 0x400})
        check(open_path("/app0/dir/data", flags) == err + 30);
    check(open_path("/app0/dir/data", 0x10000) == err + 22);
    for (auto nid : services::readonly_mutation_nids)
        check(call(nid, base, base) == err + 30);
    check(tree.stats == 0);
    check(open_path("/app0/a/") == err + 2);
    check(open_path("/app0/dir/data/") == err + 20);
    check(!call(cl, open_path("/app0/dir/")));
    check(open_path("/app0/missing") == err + 2);
    const auto root = open_path("/app0");
    check(open_path("/app0/dir/data", 0x20000) == err + 20);
    check(open_path("/app0/missing", 0x20000) == err + 2);
    check(open_path("/app0/..", 0x20000) == err + 22);
    const auto dir = open_path("/app0/dir", 0x20000);
    check(root >= 3 && root <= INT32_MAX && dir >= 3 && dir <= INT32_MAX && root != dir);
    memory.data[128] = 'r';
    memory.data[129] = 0;
    check(!call(services::fallback_stdio_nids[0], base, base + 128));
    check(call(rd, dir, out, 1) == io + 21);
    check(call(pr, dir, out, 1, 0) == io + 21);

    constexpr auto cookie = base + 256;
    auto field = [&](uint64_t address, size_t bytes) {
        uint64_t value = 0;
        for (size_t i = 0; i < bytes; ++i)
            value |= uint64_t(memory.data[address - base + i]) << (8 * i);
        return value;
    };
    auto record = [&](size_t offset, std::string_view name, unsigned type, size_t size) {
        const auto at = out + offset;
        check(field(at, 4) != 0 && field(at + 4, 2) == size);
        check(field(at + 6, 1) == type && field(at + 7, 1) == name.size());
        check(std::equal(name.begin(), name.end(), memory.data.begin() + (at - base + 8)));
        for (size_t i = 8 + name.size(); i < size; ++i) check(field(at + i, 1) == 0);
    };
    for (auto handle : {root, dir}) {
        check(call(services::scoped_fd_meta_nids[0], handle, out) == 0);
        check(field(out + 8, 2) == 0040555 && field(out + 10, 2) == 2);
        check(field(out + 88, 4) == 65536);
    }
    check(call(dents, root, 0, 12) == err + 14);
    check(call(dents, root, out, 0) == err + 22);
    check(call(entries, root, out, UINT32_MAX, cookie) == err + 22);
    check(call(entries, root, out, 11, cookie) == err + 22);
    memory.writable = false;
    check(call(dents, root, out, 12) == err + 14);
    memory.writable = true;
    // getdents ignores RCX. A failed getdirentries cookie copy must permit retry.
    check(call(dents, root, out, 23, base - 1) == 12);
    record(0, ".", 4, 12);
    check(call(entries, root, out, 12, base - 1) == err + 14);
    check(call(entries, root, out, 24, cookie) == 24 && field(cookie, 8) == 1);
    record(0, "..", 4, 12);
    record(12, "dir", 4, 12);
    check(call(entries, root, out, 15, cookie) == err + 22);
    check(call(entries, root, out, 16, cookie) == 16 && field(cookie, 8) == 3);
    record(0, "huge", 8, 16);
    check(call(entries, root, out, 64, cookie) == 0 && field(cookie, 8) == 4);
    check(call(entries, dir, out, 64, cookie) == 40 && field(cookie, 8) == 0);
    record(0, ".", 4, 12);
    record(12, "..", 4, 12);
    record(24, "data", 8, 16);
    check(call(dents, dir, out, 64) == 0);
    check(call(cl, root) == 0 && call(cl, dir) == 0);
    check(call(dents, root, out, 64) == err + 9);
    check(open_path("/app0/huge") == err + 84);
    tree.fail = true;
    check(open_path("/app0/dir/data") == err + 5);
    tree.fail = false;
    const auto fd = open_path("/app0/dir/data");
    check(fd >= 3 && fd <= INT32_MAX);
    check(call(entries, fd, out, 64, cookie) == err + 22);
    check(other.dispatch(cl, memory, {.rdi = fd}) == err + 9);
    check(call(rd, fd, 0, 0) == 0);
    check(call(rd, fd, out, 3) == 3 && memory.data[4098] == 2);
    {
        char path[] = "providers-XXXXXX";
        int tmp = mkstemp(path);
        check(tmp >= 0 && close(tmp) == 0 && unlink(path) == 0);
        services::GuestFiles resumed(tree);
        services::Heap heap, restored;
        services::Random random, next;
        heap.enable_secondary_arena();
        auto ptr = heap.malloc(73);
        const auto aligned = heap.candidate(55, 256);
        heap.publish(aligned, 55, 256);
        random.seed(456);
        random.next();
        checkpoint::Archive{}.save(path, {}, [&](auto& ar) { ar(files, heap, random); });
        checkpoint::Archive{}.load(path, {}, [&](auto& ar) { ar(resumed, restored, next); });
        check(unlink(path) == 0);
        check(resumed.dispatch(rd, memory, {.rdi = fd, .rsi = out, .rdx = 1}) == 1 &&
              memory.data[4096] == 3);
        check(restored.owns(ptr, 73) && restored.malloc(123) == heap.malloc(123));
        check(restored.owns(aligned, 55) && restored.releasable(aligned, 256) &&
              !restored.releasable(aligned) && !restored.releasable(aligned, 128));
        restored.free(aligned, 256);
        check(!restored.owns(aligned) && heap.owns(aligned));
        check(next.next() == random.next());
    }
    check(call(pr, fd, out, 5, length - 2) == 2 && memory.data[4096] == (15 ^ 1));
    check(call(pr, fd, out, 1, UINT64_MAX) == io + 22);
    check(call(rd, fd, out, UINT64_MAX) == io + 22);
    check(call(rd, fd, UINT64_MAX, 2) == io + 14);
    check(call(rd, fd, 0, 1) == io + 14);
    check(call(rd, fd, base + memory.data.size() - 1, 2) == io + 14);
    memory.writable = false;
    check(call(rd, fd, out, 1) == io + 14);
    memory.writable = true;
    tree.fail = true;
    check(call(rd, fd, out, 1) == io + 5);
    tree.fail = false;
    tree.truncated = true;
    check(call(rd, fd, out, 2) == io + 5);
    tree.truncated = false;
    check(memory.data[4096] == (15 ^ 1) && call(sk, fd, 0, 1) == 3);
    check(call(sk, fd, UINT64_MAX, 1) == 2);
    check(call(sk, fd, UINT64_MAX, 2) == length - 1);
    check(call(rd, fd, out, 4) == 1 && memory.data[4096] == (16 ^ 1));
    check(call(rd, fd, out, 4) == 0);
    check(call(sk, fd, INT64_MAX) == INT64_MAX);
    check(call(sk, fd, 1, 1) == io + 84);
    check(call(sk, fd, 1ull << 63, 1) == io + 22);
    check(call(sk, fd, 0, 3) == io + 22);
    check(call(sk, fd, 0, 1) == INT64_MAX);
    // A full regular-file request can span several bounded source reads.
    constexpr uint64_t chunk = 1u << 20, request = 2*chunk + 17;
    memory.data.resize(4096 + request, 0x55);
    check(call(sk, fd, 5) == 5);
    check(call(rd, fd, out, request) == request);
    check(call(sk, fd, 0, 1) == 5 + request);
    for (auto at : {chunk-1, chunk, 2*chunk, request-1})
        check(memory.data[4096 + at] == uint8_t(5 + at));
    check(call(pr, fd, out, request, length - chunk - 7) == chunk + 7);
    check(memory.data[4096 + chunk + 6] == (16 ^ 1) && call(sk, fd, 0, 1) == 5 + request);

    // Only the committed prefix advances the position on a later error.
    tree.fail_at = chunk;
    check(call(sk, fd) == 0 && call(rd, fd, out, request) == chunk);
    check(call(sk, fd, 0, 1) == chunk && call(rd, fd, out, 1) == io + 5);
    tree.fail_at = UINT64_MAX;
    constexpr uint64_t limit = 64*chunk;
    memory.data.resize(4096 + limit + 1);
    check(call(sk, fd) == 0 && call(rd, fd, out, limit + 1) == limit);
    check(call(sk, fd, 0, 1) == limit && call(rd, fd, out, 1) == 1);
    memory.data.resize(4096 + chunk);
    check(call(sk, fd) == 0 && call(rd, fd, out, length) == (1u << 20));
    check(call(sk, fd, 0, 1) == chunk);
    check(call(cl, fd) == 0 && call(cl, fd) == err + 9);
    const auto& [fo, fc, fr, line, get, fs, fs2, ft, ft2, eof, failed] = services::fallback_stdio_nids;
    memory.data[128] = 'w';
    memory.data[129] = 0;
    check(!call(fo, base, base + 128));
    memory.data[128] = 'r';
    const auto token = call(fo, base, base + 128);
    check(token > UINT32_MAX && !call(ft, token));
    check(call(line, out, 32, token) == out && call(ft2, token) == 11 && memory.data[4107] == 0);
    check(call(get, token) == 11 && call(fr, out, 2, 4, token) == 4 && call(ft, token) == 20);
    check(call(fs, token, -3, 2) == 0 && call(fr, out, 2, 2, token) == 1 && call(eof, token));
    check(!call(fs2, token) && !call(eof, token));
    check(!call(fr, out, UINT64_MAX, 2, token) && call(failed, token) && !call(ft, token));
    check(!call(fc, token));
    bool stale = false;
    try { call(ft, token); } catch (const std::runtime_error&) { stale = true; }
    check(stale);
    for (unsigned i = 0; i < 64; ++i) check(call(op, base) <= INT32_MAX);
    check(call(op, base) == err + 24);
    check(call(rd, fd, out, 1) == io + 9);
    // Cancellation in a later chunk cannot publish that chunk.
    Tree delayed;
    delayed.interrupt_at = chunk;
    services::GuestFiles partial(delayed, delayed.cancel.get_token());
    const auto input = partial.dispatch(op, memory, {.rdi = base});
    memory.data.resize(4096 + chunk + 1, 42);
    memory.data[4096] = 42;
    try {
        partial.dispatch(rd, memory, {.rdi = input, .rsi = out, .rdx = chunk + 1});
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "cancelled");
    }
    check(!memory.data[4096] && memory.data[4096 + chunk] == 42);
    // A stop during the source read must win before guest copy-out.
    services::GuestFiles interrupted(tree, tree.cancel.get_token());
    const auto handle = interrupted.dispatch(op, memory, {.rdi = base});
    check(handle == 3);
    tree.interrupt_at = 0;
    memory.data[4096] = 42;
    try {
        interrupted.dispatch(rd, memory, {.rdi = handle, .rsi = out, .rdx = 1});
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "cancelled");
    }
    check(memory.data[4096] == 42);
    try { call("unsupported", fd); }
    catch (const std::runtime_error&) { return 0; }
    return 1;
}
