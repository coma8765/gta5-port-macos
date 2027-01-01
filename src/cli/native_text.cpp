#include "provider_catalog.hpp"
#include "runtime/native_callbacks.hpp"
#include "runtime/native_seeds.hpp"
#include "services/integer_comparator.hpp"

#include <cerrno>
#include <fcntl.h>
#include <iostream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace {
// Private batch protocol: one byte of length followed by snapshot bytes,
// one unsigned key width (zero for unknown) back. Only the runtime proof
// sets the inspection limit. Never reopen an image after discovery.
int prove_comparators() {
    using ps5::services::IntegerComparator;
    std::array<uint8_t, UINT8_MAX> buffer;
    static_assert(IntegerComparator::max_bytes <= buffer.size());
    std::cin.tie(nullptr);
    for (int size; (size = std::cin.get()) != EOF;) {
        if (!size || !std::cin.read(reinterpret_cast<char*>(buffer.data()), size)) return 2;
        const auto length = std::min<size_t>(size, IntegerComparator::max_bytes);
        std::cout.put(static_cast<char>(IntegerComparator::unsigned_key(std::span(buffer).first(length))));
    }
    return std::cin.eof() && std::cout.flush() ? 0 : 2;
}

void write_new(const char* path, std::span<const uint8_t> bytes) {
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) throw std::runtime_error("output_create_failed");
    while (!bytes.empty()) {
        const auto n = write(fd, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        bytes = bytes.subspan(n);
    }
    if (close(fd) || !bytes.empty()) {
        unlink(path);
        throw std::runtime_error("output_write_failed");
    }
}

struct Outputs {
    std::vector<std::string> files;
    const char* directory{};
    ~Outputs() {
        for (const auto& path : files) unlink(path.c_str());
        if (directory) rmdir(directory);
    }

    void write(std::string path, std::span<const uint8_t> data) {
        write_new(path.c_str(), data);
        files.push_back(std::move(path));
    }
    void write(std::string path, const std::string& data) {
        write(std::move(path), {reinterpret_cast<const uint8_t*>(data.data()), data.size()});
    }
};

std::string callbacks_for(const ps5::loader::Mapping& image, const ps5::loader::NativeImports& imports) {
    std::ostringstream rows;
    for (const auto& [slot, kind] : ps5::runtime::callback_slots(image, imports))
        rows << slot << ' ' << kind << '\n';
    return rows.str();
}

void write_libraries(Outputs& out, const char* dir, const ps5::content::Tree& tree,
                     const ps5::runtime::NativeText& main) {
    if (mkdir(dir, 0700)) throw std::runtime_error("output_create_failed");
    out.directory = dir;
    std::ostringstream manifest;
    manifest << R"({"version":1,"libraries":[)";
    ps5::runtime::native_libraries(tree, main, ps5::runtime::live_profile::session_catalog,
                                  [&](size_t index, const auto& text, const auto& tables) {
        const auto& range = text.single_range();
        const auto prefix = std::string(dir) + "/" + std::to_string(index);
        out.write(prefix + ".image", range.bytes);
        out.write(prefix + ".callbacks", callbacks_for(text.image, text.image.native_imports));
        out.write(prefix + ".tables", tables);
        out.write(prefix + ".seeds", ps5::runtime::native_seeds(text));
        if (index > 1) manifest << ',';
        manifest << R"({"index":)" << index << R"(,"base":)" << range.base
                 << R"(,"entry":)" << text.entry << R"(,"sha256":")" << text.executable_sha256 << R"("})";
    });
    manifest << "]}\n";
    out.write(std::string(dir) + "/manifest.json", manifest.str());
}
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--prove-comparators") return prove_comparators();
    const char *callbacks = nullptr, *tables = nullptr, *seeds = nullptr, *libraries = nullptr;
    for (int i = 3; i < argc; i += 2) {
        if (i+1 >= argc) return 2;
        const std::string_view option(argv[i]);
        if (option == "--callbacks" && !callbacks) callbacks = argv[i+1];
        else if (option == "--tables" && !tables) tables = argv[i+1];
        else if (option == "--seeds" && !seeds) seeds = argv[i+1];
        else if (option == "--libraries" && !libraries) libraries = argv[i+1];
        else return 2;
    }
    if (argc < 3) {
        std::cerr << "usage: ps5_native_text SOURCE NEW_FILE [--callbacks PATH] [--tables PATH] [--seeds PATH] [--libraries NEW_DIR]\n";
        return 2;
    }
    try {
        std::optional<std::string_view> selected;
        if (const char* digest = std::getenv("PS5_SELECTED_EXECUTABLE_SHA256")) selected = digest;
        ps5::loader::NativeImports imports;
        ps5::content::Bytes snapshot;
        const auto tree = ps5::content::open_tree(argv[1]);
        const auto text = ps5::runtime::native_text(*tree, selected,
                                                    callbacks ? &imports : nullptr,
                                                    tables ? &snapshot : nullptr);
        const auto& range = text.single_range();
        Outputs out;
        out.write(argv[2], range.bytes);
        if (callbacks) out.write(callbacks, callbacks_for(text.image, imports));
        if (tables) out.write(tables, snapshot);
        if (seeds) out.write(seeds, ps5::runtime::native_seeds(text));
        if (libraries) write_libraries(out, libraries, *tree, text);
        out.files.clear();
        out.directory = nullptr;
        std::cout << range.base << ' ' << text.entry << '\n';
        return 0;
    } catch (const std::runtime_error& error) {
        std::cerr << "native_text: " << error.what() << '\n';
    } catch (const std::exception&) {
        std::cerr << "native_text: extraction_failed\n";
    }
    return 1;
}
