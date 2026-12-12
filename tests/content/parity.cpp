#include "ps5/content.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#endif

using namespace ps5::content;

void check(bool pass) {
    if (!pass) throw std::runtime_error("content_mismatch");
}

#ifdef __APPLE__
std::string sha256(const Bytes& bytes) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes.data(), CC_LONG(bytes.size()), digest);
    std::string hex;
    for (uint8_t b : digest) {
        hex += "0123456789abcdef"[b >> 4];
        hex += "0123456789abcdef"[b & 15];
    }
    return hex;
}
#endif

void walk(const Tree& tree, const Tree* reference, const std::string& parent,
          size_t& files, size_t& dirs) {
    auto list = tree.list(parent);
    if (reference) check(list.size() == reference->list(parent).size());
    for (auto& item : list) {
        auto path = parent.empty() ? item.name : parent + "/" + item.name;
        if (reference) {
            auto expected = reference->stat(path);
            check(expected && expected->directory == item.directory && expected->size == item.size);
        }
        if (item.directory) {
            ++dirs;
            walk(tree, reference, path, files, dirs);
        } else {
            ++files;
            if (!reference) continue;
            auto expected = reference->read(path, 0, item.size);
            auto actual = tree.read(path, 0, item.size);
            check(actual == expected);
#ifdef __APPLE__
            check(sha256(actual) == sha256(expected));
#endif
            for (size_t at = 0; at < item.size; at += 777) {
                auto part = tree.read(path, at, std::min<uint64_t>(777, item.size - at));
                check(std::equal(part.begin(), part.end(), expected.begin() + at));
            }
            check(tree.read(path, item.size, 0).empty());
            try {
                tree.read(path, item.size, 1);
                check(false);
            } catch (const std::runtime_error& e) {
                check(std::string_view(e.what()) == "file_range");
            }
        }
    }
}

int main(int argc, char** argv) {
    try {
        if (argc != 2 && argc != 3) return 2;
        auto tree = open_tree(argv[1]);
        auto app = describe(*tree);
        size_t files = 0, dirs = 0;
        if (argc == 3) {
            auto reference = open_tree(argv[2]);
            check(app == describe(*reference));
            check(!tree->stat("sce_sys/missing"));
            walk(*tree, reference.get(), "", files, dirs);
        } else {
#ifdef __APPLE__
            walk(*tree, nullptr, "", files, dirs);
            check(files == 26 && dirs == 6 && app.entry == "eboot.bin" &&
                  app.title == "ANIMAL WELL" && app.title_id == "PPSA22520" &&
                  app.version == "01.000.011");
            auto entry = tree->stat(app.entry);
            check(entry && entry->size == 36264122);
            auto bytes = tree->read(app.entry, 0, entry->size);
            check(sha256(bytes) == "f47f00463f9b3b3e5e0b5e8ccd0318fc944e2eb649009fa4530a351aa5beb0d4");
#else
            return 77;
#endif
        }
    } catch (const std::runtime_error& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
