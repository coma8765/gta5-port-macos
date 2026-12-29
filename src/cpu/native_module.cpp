#include "native_module.hpp"
#include <CommonCrypto/CommonDigest.h>
#include <mach-o/dyld.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <bit>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string_view>

#if !defined(PS5_ARM_FIXED_PAGES) || !defined(PS5_ARM_SERVICE_RESUME)
#error "Warm modules require both fixed pages and checked service resume"
#endif

namespace ps5::cpu::arm_native::module {
namespace {
static_assert(std::endian::native == std::endian::little);
constexpr uint32_t features = 3; // checked service resume | fixed-page reads

struct Storage {
    std::vector<uint8_t> bytes;
    std::vector<Span> text, bridge_text;
    std::vector<Entry> code, bridges;
    std::vector<uint64_t> hints;
    Program program;
};

struct Reader {
    std::span<const uint8_t> bytes;

    template<class T>
    bool read(T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (bytes.size() < sizeof(T)) return false;
        std::memcpy(&value, bytes.data(), sizeof(T));
        bytes = bytes.subspan(sizeof(T));
        return true;
    }

    bool table(Image image, std::span<const Entry> bank, std::vector<Span>& spans, std::vector<Entry>& entries) {
        uint32_t ranges, count;
        if (!read(ranges) || !read(count) || count != bank.size() || ranges > count) return false;
        spans.reserve(ranges);
        entries.reserve(count);
        for (uint32_t i = 0; i < ranges; ++i) {
            uint32_t offset, size;
            if (!read(offset) || !read(size) || offset >= image.size ||
                !size || size > image.size - offset || size > bytes.size()) return false;
            spans.push_back({image.base + offset, bytes.first(size)});
            bytes = bytes.subspan(size);
        }
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t offset, ordinal;
            if (!read(offset) || !read(ordinal) || offset >= image.size || ordinal != i ||
                bank[i].pc != image.base + offset) return false;
            entries.push_back(bank[i]);
        }
        return true;
    }
};

bool relocate(Storage& module, const Binding& binding) {
    Reader payload{module.bytes};
    std::array<char, 8> magic{};
    ProgramDescriptor descriptor;
    uint32_t plan, hints;
    if (!payload.read(magic) || std::string_view(magic.data(), magic.size()) != "P5ARM001" ||
        !payload.read(descriptor) || std::memcmp(&descriptor, &binding.descriptor, sizeof(descriptor)) ||
        !payload.read(plan) || plan != features ||
        !payload.table(descriptor.image, binding.code, module.text, module.code) ||
        !payload.table(descriptor.image, binding.bridges, module.bridge_text, module.bridges) ||
        !payload.read(hints) || hints > 4096) return false;
    module.hints.resize(hints);
    for (auto& pc : module.hints)
        if (!payload.read(pc) || !pc || pc >= (1ULL << 47)) return false;
    module.program = {module.text, module.code, module.hints, module.bridge_text, module.bridges, descriptor};
    return payload.bytes.empty() && module.program.compatible();
}

const char* load(const Binding& binding, std::vector<uint8_t>& bytes) {
    char path[PATH_MAX];
    uint32_t length = sizeof(path);
    if (_NSGetExecutablePath(path, &length) || !binding.size || binding.size > (128u << 20)) return "path";
    auto file = std::filesystem::path(path).parent_path() / binding.name;
    bytes.resize(binding.size);
    const int fd = open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return "missing";
    struct stat st{};
    const bool valid = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == bytes.size();
    size_t cursor = 0;
    while (valid && cursor < bytes.size()) {
        const auto count = read(fd, bytes.data() + cursor, bytes.size() - cursor);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        cursor += count;
    }
    close(fd);
    if (cursor != bytes.size()) return "size";
    std::array<uint8_t, 32> digest{};
    CC_SHA256(bytes.data(), binding.size, digest.data());
    return digest == binding.digest ? nullptr : "digest";
}
}

Resolution resolve(FexMemory& memory, std::span<const Binding> catalog) {
    Resolution result;
    result.start = Clock::now();
    const Binding* match = nullptr;
    for (const auto& binding : catalog) {
        const auto& descriptor = binding.descriptor;
#if defined(__aarch64__) && defined(__ARM_NEON)
        constexpr uint64_t host = ProgramDescriptor::arm64 | ProgramDescriptor::neon;
#else
        constexpr uint64_t host = 0;
#endif
        if (descriptor.ownership != Ownership::owner || !descriptor.compatible(host)) {
            result.reason = "incompatible";
            continue;
        }
        const auto& image = descriptor.image;
        if (!memory.immutable(image.base, image.size)) continue;
        std::array<uint8_t, 32> digest{};
        CC_SHA256(memory.text(image.base), static_cast<CC_LONG>(image.size), digest.data());
        if (digest != image.sha256) continue;
        if (match) {
            result.reason = "ambiguous";
            match = nullptr;
            break;
        }
        match = &binding;
    }
    result.lookup = result.validation = result.relocation = Clock::now();
    if (!match) return result;
    auto storage = std::make_shared<Storage>();
    result.reason = load(*match, storage->bytes);
    result.validation = result.relocation = Clock::now();
    if (result.reason) return result;
    auto& program = storage->program;
    if (!relocate(*storage, *match)) result.reason = "metadata";
    else if (!program.matches(program.text, memory) || !program.matches(program.bridge_text, memory))
        result.reason = "text";
    else result.program = std::shared_ptr<const Program>(storage, &program);
    result.relocation = Clock::now();
    return result;
}

void Resolution::report(bool published) const {
    const auto elapsed = [](auto a, auto b) -> long long {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count();
    };
    std::fprintf(stderr, "ARM_MODULE result=%s reason=%s lookup_ns=%lld validation_ns=%lld "
                 "relocation_ns=%lld publication_ns=%lld fixed=1 services=1\n",
                 published ? "hit" : "miss", reason ? reason : (published ? "ok" : "index"),
                 elapsed(start, lookup), elapsed(lookup, validation), elapsed(validation, relocation),
                 elapsed(relocation, Clock::now()));
}
}
