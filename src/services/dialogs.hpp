#pragma once

#include "services/libc_binding.hpp"

#include <cstdint>
#include <stdexcept>

namespace ps5::services {
// DNNDHH/PS5-3.20_Libs@b2a77c09cd71c01f34c790cfbe98c751a13262ad
// libSceSaveData.c:751, libSceCommonDialog.c:139, libSceSaveDataDialog.c:86.
inline constexpr auto save_data_initialize_nid = "TywrFKCoLGY";
inline constexpr auto common_dialog_initialize_nid = "uoUpLGNkygk";
inline constexpr auto save_dialog_initialize_nid = "s9e3+YpRnzw";
// https://github.com/DNNDHH/PS5-3.20_Libs/blob/b2a77c09cd71c01f34c790cfbe98c751a13262ad/libSceSaveDataDialog.c#L92
inline constexpr auto save_dialog_update_nid = "KK3Bdg1RWK0";

// The loader already matched the native module and library tags. Match
// the exact dependency names here, including both .native suffixes.
inline bool save_data_initialize_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceSaveData.native.prx", save_data_initialize_nid);
}

inline bool common_dialog_initialize_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceCommonDialog.prx", common_dialog_initialize_nid);
}

inline bool save_dialog_initialize_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceSaveDataDialog.native.prx", save_dialog_initialize_nid);
}

inline bool save_dialog_update_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceSaveDataDialog.native.prx", save_dialog_update_nid);
}

// Empty, session-local save service with no recovery work, mounts, callbacks
// or visible dialogs. Only the first initialization of each service is modeled.
// Signatures and success transitions from boykopovar/AnyPS5 at
// 18251e626141b2f8d3b6e8459270738d8a61b1d1, core/libs/prx:
// libSceSaveData.native/Export.cpp:1650, libSceCommonDialog/Export.cpp:15,
// libSceSaveDataDialog.native/Export.cpp:38.
class Dialogs {
    bool save_data_{}, common_{}, save_dialog_{};

public:
    template<class A> void checkpoint(A& ar) { ar(save_data_, common_, save_dialog_); }

    bool save_data_initialized() const { return save_data_; }
    bool common_initialized() const { return common_; }
    bool save_dialog_initialized() const { return save_dialog_; }

    // AnyPS5 7251c7a8 libSceSaveDataDialog.native/Export.cpp:38-55,157-166.
    // Scoped callers check the module separately. No UI or mounted save.
    uint32_t scoped_save_dialog_initialize() {
        if (save_dialog_) return 0x80b80004;
        save_dialog_ = true;
        return 0;
    }

    uint32_t scoped_save_dialog_terminate() {
        if (!save_dialog_) return 0x80b80003;
        save_dialog_ = false;
        return 0;
    }

    uint32_t initialize_save_data(uint64_t init) {
        if (init) throw std::runtime_error("unsupported_save_data_parameters");
        if (save_data_) throw std::runtime_error("save_data_already_initialized");
        save_data_ = true;
        return 0;
    }

    uint32_t initialize_common() {
        if (common_) throw std::runtime_error("common_dialog_already_initialized");
        common_ = true;
        return 0;
    }

    uint32_t initialize_save_dialog(bool module_loaded) {
        // libSceSysmodule/ModuleTable.hpp:51,361 identifies public ID 160.
        // The bounded profile supports only the already prepared save and
        // dialog services. Missing prerequisites stop before state changes.
        if (!module_loaded || !save_data_ || !common_)
            throw std::runtime_error("invalid_save_dialog_setup");
        if (save_dialog_) throw std::runtime_error("save_dialog_already_initialized");
        save_dialog_ = true;
        return 0;
    }

    // int sceSaveDataDialogUpdateStatus(void). No dialog has been opened
    // in this profile, so polling preserves the INITIALIZED state.
    // https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceSaveDataDialog.native/Export.cpp#L38-L55
    // https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceSaveDataDialog.native/SaveDataDialog.hpp#L16-L19
    uint32_t update_save_dialog() const {
        if (!save_dialog_) throw std::runtime_error("save_dialog_not_initialized");
        return 1;
    }
};
}
