#include "observed_batch.hpp"

#include <fstream>
#include <iostream>
#include <string_view>

using namespace ps5::gpu;

int main(int argc, char** argv) try {
    if (argc != 3 || std::string_view(argv[1]) != "--submission") {
        std::cerr << "expected --submission capture.ps5s > final.rgba\n";
        return 1;
    }
    std::ifstream file(argv[2], std::ios::binary);
    if (!file) throw Error{"submission_unavailable", 0};
    std::vector<uint8_t> bytes(max_submission_bytes + 1);
    file.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    if (file.bad() || !file.eof()) throw Error{"submission_read_failed_or_oversize", 0};
    bytes.resize(file.gcount());
    const ObservedBatch batch(decode_submission(bytes));
    BatchRenderer renderer;
    std::vector<uint8_t> rgba;
    if (int rc = batch.run(renderer, rgba)) return rc;
    std::cerr << "offscreen draws=" << batch.draw_count() << " images=" << batch.image_count()
              << " bytes=" << rgba.size() << " presented=false\n";
    std::cout.write(reinterpret_cast<const char*>(rgba.data()), rgba.size());
    return std::cout.flush() ? 0 : 1;
} catch (const Error& e) {
    std::cerr << e.reason << " at offset " << e.offset << '\n';
    return 1;
}
