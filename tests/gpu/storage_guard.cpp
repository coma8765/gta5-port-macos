#include "gpu/storage_guard.hpp"

#include <iostream>

using namespace ps5::gpu;

namespace {
std::vector<Word> fixture(bool unguarded_atomic, bool signed_compare, bool wrong_length) {
    // The guarded control and atomic-read variant were also validated with
    // spirv-val for Vulkan 1.1. IDs are fixed so the mutations stay readable.
    std::vector<Word> words{0x07230203, 0x00010300, 0, 27, 0};
    const auto emit = [&](Word op, std::initializer_list<Word> args) {
        words.push_back(Word(args.size() + 1) << 16 | op);
        words.insert(words.end(), args);
    };
    emit(17, {1});                      // Shader
    emit(14, {0, 1});                   // Logical GLSL450
    emit(15, {5, 1, 0x6e69616d, 0});   // GLCompute %1 "main"
    emit(16, {1, 17, 1, 1, 1});         // LocalSize
    emit(71, {2, 34, 0});               // DescriptorSet 0
    emit(71, {2, 33, 65});              // Binding 65
    emit(71, {3, 6, 4});                // ArrayStride 4
    emit(71, {4, 2});                   // Block
    emit(72, {4, 0, 35, 0});            // member 0 Offset 0
    emit(19, {5});                      // void
    emit(33, {6, 5});                   // function type
    emit(20, {7});                      // bool
    emit(21, {8, 32, 0});               // uint32
    emit(43, {8, 9, 0});
    emit(43, {8, 10, 1});
    emit(43, {8, 11, 2});
    emit(29, {3, 8});                   // uint[]
    emit(30, {4, 3});                   // one-member block
    emit(28, {12, 4, 11});              // array of two descriptors
    emit(32, {13, 12, 12});
    emit(32, {14, 12, 4});
    emit(32, {15, 12, 8});
    emit(59, {13, 2, 12});              // buffers
    emit(54, {5, 1, 0, 6});             // main
    emit(248, {16});                    // entry
    emit(65, {14, 17, 2, 10});           // descriptor element 1
    if (unguarded_atomic) {
        emit(65, {15, 24, 17, 9, 9});
        emit(227, {8, 25, 24, 10, 9});  // OpAtomicLoad before the check
    }
    if (wrong_length) emit(65, {14, 26, 2, 9});
    emit(68, {8, 18, wrong_length ? 26u : 17u, 0});
    emit(signed_compare ? 177 : 176, {7, 19, 9, 18});
    emit(247, {20, 0});                 // selection merge
    emit(250, {19, 21, 20});
    emit(248, {21});                    // true successor
    emit(65, {15, 22, 17, 9, 9});
    emit(61, {8, 23, 22});              // checked dword load
    emit(249, {20});
    emit(248, {20});
    emit(253, {});
    emit(56, {});
    return words;
}
}

int main() {
    const auto guards = [](bool atomic = false, bool signed_compare = false, bool wrong = false) {
        return guarded_storage_load_count(fixture(atomic, signed_compare, wrong), 0, 65, 1, 0);
    };
    if (guards() != 1 || guards(true) || guards(false, true) || guards(false, false, true)) {
        std::cerr << "unexpected acceptance by storage guard verifier\n";
        return 1;
    }
}
