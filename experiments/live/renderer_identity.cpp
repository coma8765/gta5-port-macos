#include "renderer_build.hpp"
#include "checkpoint/archive.hpp"
#include <Security/Security.h>
#include <crt_externs.h>
#include <filesystem>

#include <sys/mman.h>

namespace ps5::runtime::live_profile {
namespace {
void require(bool ok) {
    if (!ok) throw std::runtime_error("checkpoint_renderer_proof");
}

std::string hex(checkpoint::Hash hash) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    for (auto b : hash.finish()) {
        result += digits[b >> 4];
        result += digits[b & 15];
    }
    return result;
}

size_t private_size(const std::filesystem::path& path, bool directory = false) {
    struct stat info{};
    require(!lstat(path.c_str(), &info) && info.st_uid == getuid() && !(info.st_mode & 077) &&
            (directory ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode) && info.st_nlink == 1));
    return info.st_size;
}
}

// Keep path-only worker launches subject to the same private manifest and
// signature checks as a warm launcher hit. Never accept an environment digest.
void renderer_identity(checkpoint::Hash& hash, const uint8_t* uuid) {
    const auto* build = renderer_build();
    require(build);
    checkpoint::Hash key;
    key.add(build, offsetof(RendererBuild, program));
    char name[PATH_MAX];
    uint32_t length = sizeof(name);
    require(!_NSGetExecutablePath(name, &length));
    const std::filesystem::path worker(name);
    const auto slot = worker.parent_path(), manifest = slot / "manifest.json";
    require(worker.filename() == "ps5_live" && slot.filename() == hex(key));
    private_size(slot, true);
    require(private_size(manifest) <= 512);
    const size_t size = private_size(worker);
    SecCodeRef self{};
    require(SecCodeCopySelf(kSecCSDefaultFlags, &self) == errSecSuccess);
    SecStaticCodeRef code{};
    auto status = SecCodeCopyStaticCode(self, kSecCSDefaultFlags, &code);
    CFRelease(self);
    require(status == errSecSuccess);
    status = SecStaticCodeCheckValidity(code, kSecCSStrictValidate, nullptr);
    CFDictionaryRef signing{};
    if (status == errSecSuccess)
        status = SecCodeCopySigningInformation(code, kSecCSSigningInformation, &signing);
    CFRelease(code);
    require(status == errSecSuccess);
    auto flags = static_cast<CFNumberRef>(CFDictionaryGetValue(signing, kSecCodeInfoFlags));
    auto entitlements = static_cast<CFDictionaryRef>(CFDictionaryGetValue(signing, kSecCodeInfoEntitlementsDict));
    int value{};
    const bool expected = flags && CFNumberGetValue(flags, kCFNumberIntType, &value) &&
        value == (kSecCodeSignatureAdhoc | kSecCodeSignatureRuntime) &&
        entitlements && CFDictionaryGetCount(entitlements) == 1 &&
        CFDictionaryGetValue(entitlements, CFSTR("com.apple.security.cs.allow-jit")) == kCFBooleanTrue;
    CFRelease(signing);
    require(expected);

    const int fd = open(name, O_RDONLY | O_NOFOLLOW);
    require(fd >= 0);
    auto* data = static_cast<uint8_t*>(mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0));
    close(fd);
    require(data != MAP_FAILED);
    const auto unmap = [size](uint8_t* p) { munmap(p, size); };
    std::unique_ptr<uint8_t, decltype(unmap)> mapping(data, unmap);
    checkpoint::Hash exact;
    exact.add(data, size);
    const int input = open(manifest.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    require(input >= 0);
    char record[513];
    const auto count = read(input, record, sizeof(record));
    close(input);
    require(count > 0 && std::string_view(record, count) == "{\"key\": \"" + hex(key) + "\", \"sha256\": \"" + hex(exact) + "\"}");

    // Use the loaded image's offsets. Bind every linked byte up to the
    // verified trailing signature except the UUID and the seven label bytes.
    const auto* header = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(0));
    const auto section = uintptr_t(build) - uintptr_t(header); // __TEXT starts at file offset zero
    const auto* cmd = reinterpret_cast<const load_command*>(header + 1);
    size_t end = 0;
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        if (cmd->cmd == LC_CODE_SIGNATURE) {
            const auto* signature = reinterpret_cast<const linkedit_data_command*>(cmd);
            require(!end && size_t(signature->dataoff) + signature->datasize == size);
            end = signature->dataoff;
        }
        cmd = reinterpret_cast<const load_command*>(reinterpret_cast<const char*>(cmd) + cmd->cmdsize);
    }
    const auto offset = uintptr_t(uuid) - uintptr_t(header);
    require(offset + 16 <= section && section <= end && sizeof(*build) <= end - section &&
            !memcmp(data + offset, uuid, 16) && !memcmp(data + section, build, sizeof(*build)));
    const size_t label = section + offsetof(RendererBuild, display);
    hash.string("renderer-compatible-v1");
    hash.scalar(end);
    hash.scalar(offset);
    hash.scalar(label);
    hash.add(data, offset);
    hash.add(data + offset + 16, label - offset - 16);
    hash.add(data + label + sizeof(build->display), end - label - sizeof(build->display));

    std::vector<std::string_view> settings;
    for (auto** p = *_NSGetEnviron(); *p; ++p) {
        std::string_view setting(*p);
        if (setting.starts_with("PS5_")) settings.push_back(setting);
    }
    std::sort(settings.begin(), settings.end());
    hash.scalar(settings.size());
    for (auto setting : settings) hash.string(setting);
}
}
