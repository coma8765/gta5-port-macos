#pragma once
#include "scoped_indexed_segments.hpp"
#include "gpu/submission.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <cstdlib>
#include <unistd.h>
#include <exception>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

namespace ps5::runtime::live_profile {

// Optional private diagnostic for a paused indexed job. The capture and
// command chain belong to the caller and outlive the journal. Only save
// failing jobs unless the operator explicitly requests successful ones.
struct ScopedImageTrace {
    std::string root;
    const gpu::SubmissionCapture& capture;
    const IndexedCommandChain* chain;
    size_t draws, dispatches;
    bool keep_all, rejected{}, failed{};
    size_t ordinal{};
    std::map<std::pair<uint64_t,size_t>,size_t> references;
    std::ostringstream records;

    ScopedImageTrace(const char* directory, const gpu::SubmissionCapture& submission,
                     const IndexedCommandChain* segments, size_t graphics, size_t compute, bool all)
        : root(directory), capture(submission), chain(segments), draws(graphics),
          dispatches(compute), keep_all(all) {}

    static std::string digest(const void* data, size_t size) {
        unsigned char bytes[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(data,static_cast<CC_LONG>(size),bytes);
        constexpr char hex[] = "0123456789abcdef";
        std::string result;
        for (auto byte : bytes) {
            result += hex[byte >> 4];
            result += hex[byte & 15];
        }
        return result;
    }

    ~ScopedImageTrace() noexcept {
        if (!rejected && !keep_all) return;
        try {
            auto folder = root + "/submission-XXXXXX";
            if (!mkdtemp(folder.data())) return; // private directory, even with a permissive umask
            std::ofstream log(folder + "/ownership.log");
            log.exceptions(std::ios::badbit | std::ios::failbit);
            const auto bytes = gpu::encode_submission(capture);
            std::span<const uint32_t> link;
            if (chain) {
                try { link = chain->independent_link(); }
                catch (...) { records << "IMAGE_UNKNOWN site=unsupported_link ordinal=0\n"; }
            }
            log << "INDEXED_JOB draws=" << draws << " dispatches=" << dispatches
                << " linked=" << !link.empty() << " queue=" << capture.queue_id
                << " sequence=" << capture.sequence << " sha256=" << digest(bytes.data(),bytes.size());
            if (!link.empty()) log << " link_sha256=" << digest(link.data(),link.size_bytes());
            log << '\n' << records.str();
            if (failed || !records || (std::uncaught_exceptions() && !rejected))
                log << "IMAGE_UNKNOWN site=interrupted ordinal=" << ordinal << '\n';
            log << "IMAGE_SCAN_END\n";
            log.close();
            auto save = [&](const char* name, const void* data, size_t size) {
                std::ofstream file(folder + name,std::ios::binary);
                file.exceptions(std::ios::badbit | std::ios::failbit);
                file.write(static_cast<const char*>(data),size);
                file.close();
            };
            if (!link.empty()) save("/link.bin",link.data(),link.size_bytes());
            save("/job.ps5s",bytes.data(),bytes.size());
        } catch (...) {
            // Never replace a guest failure with a diagnostic I/O exception.
        }
    }
};
}
