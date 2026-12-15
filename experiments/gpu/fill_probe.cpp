#include "fill_renderer.hpp"

#include <fstream>
#include <iostream>
#include <string_view>

using namespace ps5::gpu;

int main(int argc, char** argv) try {
    if (argc != 3 || std::string_view(argv[1]) != "--submission") {
        std::cerr << "expected --submission capture.ps5s\n";
        return 1;
    }
    std::ifstream file(argv[2], std::ios::binary);
    if (!file) throw Error{"submission_unavailable", 0};
    std::vector<uint8_t> bytes(max_submission_bytes + 1);
    file.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    if (file.bad() || !file.eof()) throw Error{"submission_read_failed_or_oversize", 0};
    bytes.resize(file.gcount());
    const FillBatch batch(decode_submission(bytes));
    FillRenderer renderer;
    if (int rc = renderer.run(batch)) return rc;
    const auto cold = renderer.completion_us();
    if (int rc = renderer.run(batch)) return rc;
    std::cout << "isolated_fill_probe dispatches=" << batch.dispatches()
              << " destinations=" << batch.destinations() << " verified_bytes=" << batch.bytes()
              << " pipelines=" << renderer.compilations() << " allocations=" << renderer.allocations()
              << " cold_completion_us=" << cold << " warm_completion_us=" << renderer.completion_us()
              << " guest_sync=false draws=false presented=false\n";
} catch (const Error& e) {
    std::cerr << e.reason << " at offset " << e.offset << '\n';
    return 1;
}
