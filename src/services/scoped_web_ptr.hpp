#pragma once

#include "services/native_web.hpp"
#include <algorithm>

namespace ps5::services {
// ps5rs 6122a08e libSceNpCppWebApi.txt. Group specializations by their
// exact IntrusivePtr ABI in AnyPS5 7251c7a8 libSceNpCppWebApi/Export.cpp.
// Only direct object access and fresh construction belong here. Copy,
// release and assignment have different ownership requirements.
inline constexpr std::array<std::string_view, 51> web_ptr_a_nids{
    // operator->
    "u8fpXsjm+Rk", "k1gBazlQOKo", "2CWmJOoGoLA", "w3jAgmDwR2c", "ZUn0ZQBDyVQ",
    "Qltt2qSBU1I", "NG-lbm2BAKU", "ZYTehDq4VkA", "zOA2tHzOY8I", "0blWarRALu4",
    "vURZNQ8+cP0", "1JV7Mv590Cc", "yD3I2CRcKmw", "THP8MYBpfG4", "UHQxE3HhTXA",
    "mkWsKEh0h0o", "kw-FTaZzJoU", "5RSKjWE2avA", "pITl48PLFeg", "NnxzMmD8XJo",
    "0i331fsne3g", "2vz0NwZVQ2Q", "ntfVELXIYvE", "uJH0UZFEMRg", "+htBBgi85YA",
    "QzaDg6FyTQU", "2V-RL56o5cU", "pzhdkWrC-2c", "mZxR56GIXBk", "waM0cFaBPbA",
    "DsjBETa6xGg", "kI0wgtzMZC0", "P4sWQuI4WLQ", "Xzo2Nq9GflA", "PqRoVXyPIWA",
    "TgsJjQqp+2k", "pSpO3hPNv64", "io-+Ahbd3dA", "KJTzMXmYY+U", "LTXWL-kuxGM",
    "M-j+UAPQzEQ", "gijCqBFE3p0", "SdZ9dpNQ5lA", "xwy1I52dE8o", "FlagLhjAEmc",
    "6Itto9pqaus", "FBePYJidCUU",
    // operator bool
    "HyplwWzKSjo", "feck3i1FOo0", "c9Wbcte973w", "KWZ++3nSFGE",
};

inline constexpr std::array<std::string_view, 56> web_ptr_b_nids{
    // operator*
    "uwJp2vMxUIk", "ajRmfIsy4KI", "TVfeSMIkEqc", "mxFJwBFDCvg", "X2lVKLlddME",
    "wDK7QHoNjsY", "QvdMLAFijq8", "OK+Ggpve7B0", "kJRDf7LAnDo", "NTELx+nQzhw",
    "L3Nj0biFj4w", "iMgibUAAwdg", "1iq5Jtw4jVs",
    // get
    "wd3t5dSrf+Y",
    // default constructor
    "t0gtqDVSszU", "NeMAgSIPdzI", "rtjxnvq9Qwk", "zfvBGft4XrY", "+k2KKLVS+t8",
    "s8GYZ2aPoTU", "BLeUlxPwr5w", "3LFVKmoavF4", "203JffNGrbg", "vCFTfAoPeZo",
    "NvV--345al4", "8MtIPCdWOGI", "HfnTwwuLjAI", "L2P6Bg+kwG0", "pLgDetoUvdE",
    "8VWyc8ke-uw", "CMZjWpI9jMA", "V27QHoEy6MY", "f69FYKsbeMI", "oAuFlME7yNI",
    "N+uuxyqdvFo", "g1BAuEQJiRQ", "ZSi7Ar-PFnk", "0B44XhgWEI8", "7ubnYQ7QZ1E",
    "3L1hfNaKKJE", "V0mB3kD5rJ8", "-XNfwZTFkWw", "5Tgg-rL58Cs", "Z-IQIsCmGnQ",
    "DT39dZn0J+c",
    // LibContext constructor
    "6DYUrB0WWL4", "fkUKKs-QrJ8", "Dw+vAxY-WYE", "dqGIvYiZAso", "50oxAQ8IzrQ",
    "tFe8YsdlKyc", "iiqR-H-DYrM", "fwYdaeuRgrM", "HiyGzpGVU+8", "gPe3KXjSgig",
    "6K1g7+ztzAs",
};

// include/Api.hpp:24. Three guest words: object, deleter, library context.
// The object word is returned verbatim even by operator*. No target or
// callback is dereferenced. Constructors are void and retain incoming RAX.
inline uint64_t scoped_web_ptr(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    static_assert(std::endian::native == std::endian::little);
    const auto a = std::ranges::find(web_ptr_a_nids, nid);
    const auto b = std::ranges::find(web_ptr_b_nids, nid);
    if (a == web_ptr_a_nids.end() && b == web_ptr_b_nids.end())
        throw std::runtime_error("unsupported_web_ptr_call");

    if (b != web_ptr_b_nids.end() && b - web_ptr_b_nids.begin() >= 14) {
        const bool context = b - web_ptr_b_nids.begin() >= 45;
        const std::array<uint64_t, 3> handle{0, 0, context ? r.rsi : 0};
        web_detail::field(r.rdi, sizeof(handle) - 1);
        if (memory.write(r.rdi, std::bit_cast<std::array<uint8_t, 24>>(handle)) != cpu::CopyResult::ok)
            throw std::runtime_error("native_web_output_denied");
        return r.rax;
    }

    std::array<uint8_t, 8> bytes{};
    web_detail::field(r.rdi, bytes.size() - 1);
    if (memory.read(r.rdi, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("native_web_member_unreadable");
    const auto object = std::bit_cast<uint64_t>(bytes);
    const bool test = a != web_ptr_a_nids.end() && a - web_ptr_a_nids.begin() >= 47;
    return test ? uint64_t(object != 0) : object;
}
}
