#include "scoped_indexed_compiler.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace ps5::runtime::live_profile {
namespace {
namespace fs = std::filesystem;
constexpr int receipt_fd = 3;

struct CompilerProcess {
    int channel[2]{-1,-1};
    pid_t pid{-1};

    ~CompilerProcess() {
        for (int fd : channel) if (fd != -1) ::close(fd);
        if (pid > 0) {
            ::kill(-pid,SIGKILL);
            while (::waitpid(pid,nullptr,0) < 0 && errno == EINTR) {}
        }
    }

    void start(std::vector<std::string> arguments) {
        std::vector<char*> argv;
        for (auto& arg : arguments) argv.push_back(arg.data());
        argv.push_back(nullptr);
        posix_spawnattr_t attr;
        if (::pipe(channel) || ::fcntl(channel[0],F_SETFD,FD_CLOEXEC) ||
            ::fcntl(channel[1],F_SETFD,FD_CLOEXEC) || posix_spawnattr_init(&attr))
            throw std::runtime_error("indexed_compiler_pipe");
        posix_spawn_file_actions_t io;
        if (posix_spawn_file_actions_init(&io)) {
            posix_spawnattr_destroy(&attr);
            throw std::runtime_error("indexed_compiler_actions");
        }
        // Only the exporter gets fd 3. Diagnostics and nested tool output
        // are never interpreted as evidence, even on a successful exit.
        pid_t child{};
        const bool ok =
            !posix_spawnattr_setflags(&attr,POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_CLOEXEC_DEFAULT) &&
            !posix_spawnattr_setpgroup(&attr,0) &&
            !posix_spawn_file_actions_adddup2(&io,channel[1],receipt_fd) &&
            !posix_spawn_file_actions_addopen(&io,STDIN_FILENO,"/dev/null",O_RDONLY,0) &&
            !posix_spawn_file_actions_addopen(&io,STDOUT_FILENO,"/dev/null",O_WRONLY,0) &&
            !posix_spawn_file_actions_adddup2(&io,STDOUT_FILENO,STDERR_FILENO) &&
            !posix_spawn(&child,argv.front(),&io,&attr,argv.data(),environ);
        posix_spawn_file_actions_destroy(&io);
        posix_spawnattr_destroy(&attr);
        if (!ok) throw std::runtime_error("indexed_compiler_spawn");
        pid = child;
        ::close(channel[1]);
        channel[1] = -1;
    }

    std::vector<uint8_t> receive(size_t expected, std::stop_token stop) {
        using namespace std::chrono_literals;
        const auto deadline = std::chrono::steady_clock::now() + 9min;
        std::vector<uint8_t> bytes(expected+1);
        size_t used = 0;
        pollfd io{channel[0],POLLIN,0};
        for (;;) {
            if (stop.stop_requested()) throw std::runtime_error("cancelled");
            if (std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("indexed_compiler_timeout");
            // Read to EOF, including a possible trailing byte, before
            // accepting success. The exporter may close its pipe early.
            if (io.fd >= 0) {
                const int ready = ::poll(&io,1,20);
                if (!ready || (ready < 0 && errno == EINTR)) continue;
                if (ready < 0) throw std::runtime_error("indexed_compiler_poll");
                const auto n = ::read(io.fd,bytes.data()+used,bytes.size()-used);
                if (n < 0 && errno == EINTR) continue;
                if (n < 0) throw std::runtime_error("indexed_compiler_read");
                used += n;
                if (used > expected) throw std::runtime_error("invalid_indexed_receipt");
                if (n) continue;
                io.fd = -1;
            }
            int status{};
            const auto child = ::waitpid(pid,&status,WNOHANG);
            if (child < 0 && errno == EINTR) continue;
            if (!child) {
                ::poll(nullptr,0,10);
                continue;
            }
            pid = -1;
            if (child < 0 || !WIFEXITED(status) || WEXITSTATUS(status))
                throw std::runtime_error("indexed_compiler_failed");
            if (used != expected) throw std::runtime_error("invalid_indexed_receipt");
            bytes.resize(used);
            return bytes;
        }
    }
};

std::string hex(const gpu::IndexedManifestHash& hash) {
    constexpr char digits[] = "0123456789abcdef";
    std::string text;
    for (auto byte : hash) {
        text += digits[byte >> 4];
        text += digits[byte & 15];
    }
    return text;
}
}

IndexedCompilerJob::IndexedCompilerJob()
    : directory((fs::temp_directory_path() / "indexed-compiler-XXXXXX").string()) {
    if (!::mkdtemp(directory.data())) throw std::runtime_error("indexed_compiler_workspace");
}

IndexedCompilerJob::~IndexedCompilerJob() {
    std::error_code ignored;
    fs::remove_all(directory,ignored);
}

IndexedCompilerJob::IndexedCompilerJob(const IndexedCompilerTools& tools,
        const gpu::SubmissionCapture& capture, std::span<const size_t> draws, std::stop_token stop)
    : IndexedCompilerJob() {
    if (stop.stop_requested()) throw std::runtime_error("cancelled");
    for (const auto* path : {&tools.python,&tools.indexed_pack,&tools.first_draw,
                             &tools.spirv_val,&tools.translate_stage})
        if (!path->is_absolute()) throw std::runtime_error("invalid_indexed_compiler_path");
    if (capture.origin != gpu::Origin::live || capture.queue_id != 1 ||
        draws.empty() || draws.size() > gpu::max_submission_resources)
        throw std::runtime_error("invalid_indexed_compiler_request");
    const auto& words = capture.commands.words;
    for (size_t i = 0; i < draws.size(); ++i) {
        const auto at = draws[i];
        if (at >= words.size() || (i && at <= draws[i-1]) ||
            (words[at] != 0xc0033500 && words[at] != 0xc0042700))
            throw std::runtime_error("invalid_indexed_compiler_draw");
    }
    const auto bytes = gpu::encode_submission(capture);
    gpu::IndexedManifestHash hash;
    CC_SHA256(bytes.data(),static_cast<CC_LONG>(bytes.size()),hash.data());
    const auto frame = fs::path(directory) / "frame.ps5s";
    std::ofstream out(frame,std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
    out.close();
    if (!out) throw std::runtime_error("indexed_compiler_snapshot");

    CompilerProcess process;
    process.start({tools.python,"-E","-s","-B",tools.indexed_pack,frame,root(),"--sha256",hex(hash),
                   "--first-draw",tools.first_draw,"--spirv-val",tools.spirv_val,
                   "--translate-stage",tools.translate_stage,"--receipt-fd",std::to_string(receipt_fd)});
    // IPN1: capture SHA-256 and draw count, then one (ordinal, packet
    // offset, manifest SHA-256) per planned draw. All integers are LE u32.
    constexpr size_t header = 40, record = 40;
    const auto reply = process.receive(header + record*draws.size(),stop);
    auto word = [&](size_t at) {
        uint32_t value = 0;
        for (unsigned i = 0; i < 4; ++i) value |= uint32_t(reply[at+i]) << (8*i);
        return value;
    };
    if (!fs::is_directory(fs::symlink_status(root())))
        throw std::runtime_error("indexed_compiler_missing_pack");
    if (std::memcmp(reply.data(),"IPN1",4) || !std::equal(hash.begin(),hash.end(),reply.begin()+4) ||
        word(36) != draws.size())
        throw std::runtime_error("indexed_compiler_capture_mismatch");
    manifests.resize(draws.size());
    for (size_t i = 0; i < draws.size(); ++i) {
        const auto at = header + record*i;
        if (word(at) != i || word(at+4) != draws[i])
            throw std::runtime_error("indexed_compiler_draw_mismatch");
        std::copy_n(reply.begin()+at+8,manifests[i].size(),manifests[i].begin());
    }
}
}

namespace ps5::gpu {
IndexedPair import_indexed_window(const SubmissionCapture&, const IndexedPairRequest&,
                                  const std::filesystem::path&, const IndexedManifestHash&);
}

namespace ps5::runtime::live_profile {
gpu::IndexedPair IndexedCompilerJob::compile_window(const IndexedCompilerTools& tools,
        const gpu::SubmissionCapture& capture, const gpu::IndexedPairRequest& request,
        std::span<const uint8_t> context, std::stop_token stop) {
    if (stop.stop_requested()) throw std::runtime_error("cancelled");
    for (const auto* path : {&tools.python,&tools.indexed_pack,&tools.first_draw,
                             &tools.spirv_val,&tools.translate_stage})
        if (!path->is_absolute()) throw std::runtime_error("invalid_indexed_compiler_path");
    if (capture.origin!=gpu::Origin::live || capture.queue_id!=1 || request.ordinal>=4096 ||
        request.offset>=capture.commands.words.size() || context.size()<56 || context.size()>56+4096*24)
        throw std::runtime_error("invalid_indexed_window");
    IndexedCompilerJob job;
    auto save = [&](const fs::path& path, std::span<const uint8_t> data) {
        std::ofstream out(path,std::ios::binary);
        out.write(reinterpret_cast<const char*>(data.data()),data.size());
        out.close();
        if (!out) throw std::runtime_error("indexed_compiler_snapshot");
        gpu::IndexedManifestHash hash;
        CC_SHA256(data.data(),static_cast<CC_LONG>(data.size()),hash.data());
        return hash;
    };
    const auto frame=fs::path(job.directory)/"frame.ps5s", wire=fs::path(job.directory)/"context";
    const auto hash=save(frame,gpu::encode_submission(capture)), state=save(wire,context);
    CompilerProcess process;
    process.start({tools.python,"-E","-s","-B",tools.indexed_pack,frame,job.root(),"--sha256",hex(hash),
                   "--first-draw",tools.first_draw,"--spirv-val",tools.spirv_val,
                   "--translate-stage",tools.translate_stage,"--receipt-fd",std::to_string(receipt_fd),
                   "--window",wire,"--window-sha256",hex(state)});
    std::vector<uint8_t> expected{'I','P','W','1'};
    expected.insert(expected.end(),hash.begin(),hash.end());
    expected.insert(expected.end(),state.begin(),state.end());
    for (auto v : {request.ordinal,request.offset})
        for (int i=0;i<4;++i) expected.push_back(uint8_t(v>>(8*i)));
    gpu::IndexedManifestHash pin;
    const auto reply=process.receive(expected.size()+pin.size(),stop);
    if (!std::equal(expected.begin(),expected.end(),reply.begin()) ||
        !fs::is_directory(fs::symlink_status(job.root())))
        throw std::runtime_error("indexed_window_receipt_mismatch");
    std::copy_n(reply.begin()+expected.size(),pin.size(),pin.begin());
    if (stop.stop_requested()) throw std::runtime_error("cancelled");
    return gpu::import_indexed_window(capture,request,job.root(),pin);
}
}
