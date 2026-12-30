#pragma once

#include <string_view>

namespace ps5::runtime::live_profile {
// Classify the check that stopped dispatch. A fault or rejected argument
// alone cannot establish whether the game or a previous provider caused it.
// In particular, many invalid_* reasons describe internal binding checks.
constexpr std::string_view validation_category(std::string_view reason) {
    if (reason == "unresolved_call") return "unresolved_import";
    if (reason == "unsupported_scoped_service" || reason == "unsupported_virtual_call")
        return "unsupported_service";
    if (reason.starts_with("unsupported_")) {
        if (reason.starts_with("unsupported_agc_") || reason.starts_with("unsupported_dcb_") ||
            reason.starts_with("unsupported_shader_") || reason.starts_with("unsupported_scoped_graphics_") ||
            reason.starts_with("unsupported_scoped_compute_") || reason.starts_with("unsupported_scoped_indexed_") ||
            reason.starts_with("unsupported_scoped_copy") || reason.starts_with("unsupported_indexed_") ||
            reason == "unsupported_scoped_submission" || reason == "unsupported_scoped_child_draw" ||
            reason == "unsupported_scoped_dense_image" || reason == "unsupported_scoped_texel" ||
            reason == "unsupported_scoped_volume" || reason == "unsupported_scoped_agc_atomic")
            return "unsupported_gpu";
        return "unsupported";
    }
    if (reason == "invalid_instruction") return "cpu_instruction";
    if (reason == "read_unmapped" || reason == "write_unmapped" || reason == "execute_unmapped" ||
        reason == "read_protected" || reason == "write_protected" || reason == "execute_protected" ||
        reason.ends_with("_read_denied") || reason.ends_with("_write_denied") ||
        reason.ends_with("_unreadable") || reason.ends_with("_unwritable") ||
        reason.starts_with("unreadable_") || reason.starts_with("unwritable_")) return "memory_access";
    if (reason == "invalid_tls_index" || reason == "invalid_scoped_memory_range" || reason == "invalid_scoped_exit_callback" ||
        reason == "invalid_aligned_delete" ||
        reason == "invalid_scan_width" || reason == "invalid_direct_allocation")
        return "invalid_guest_argument";
    if (reason == "invalid_scoped_stack" || reason == "invalid_scoped_return" ||
        reason == "changed_scoped_return" || reason == "invalid_worker_return") return "guest_control_flow";
    if (reason == "scoped_workers_blocked" || reason == "scoped_posix_mutex_would_block" ||
        reason == "invalid_scoped_syslock_unlock" ||
        reason == "invalid_scoped_guard_owner" || reason == "invalid_scoped_mutex" ||
        reason == "invalid_scoped_condition") return "synchronization";
    if (reason.starts_with("invalid_agc_") || reason.starts_with("invalid_dcb_") ||
        reason == "invalid_acb_queue" || reason == "invalid_scoped_packet" ||
        reason == "invalid_scoped_graphics_stream" || reason == "invalid_scoped_surface_flip" ||
        reason == "gpu_retirement_failed" || reason == "scoped_submission_pending_execution") return "gpu";
    if (reason == "guest_libc_abort" || reason == "guest_libc_terminate" || reason == "guest_throw_c_error" ||
        reason == "guest_assert_failed" || reason == "guest_throw_cpp_error")
        return "guest_termination";
    if (reason == "guest_libc_exit" || reason == "guest_libc_immediate_exit" ||
        reason == "guest_libc_quick_exit" || reason == "guest_libc_return_from_main" ||
        reason == "scoped_exit" || reason == "scoped_main_exit") return "guest_exit";
    if (reason.starts_with("checkpoint_") || reason.ends_with("_checkpoint")) return "checkpoint";
    if (reason == "deadline" || reason == "cancelled") return "execution_control";
    if (reason.ends_with("_limit")) return "runtime_limit";
    return "inconclusive";
}

// Diagnostic labels only. Keep the original NID authoritative and never use
// this table to select a provider. Consulted only while writing a report.
constexpr std::string_view validation_service(std::string_view nid) {
    // services/{threads,scoped_posix,scoped_thread_attrs}.hpp and scoped_providers.hpp
    if (nid == "6UgtwV+0zb4") return "scePthreadCreate";
    if (nid == "onNY9Byn-W8") return "scePthreadJoin";
    if (nid == "3kg7rT0NQIs") return "scePthreadExit";
    if (nid == "vNe1w4diLCs") return "__tls_get_addr";
    if (nid == "3qxgM4ezETA") return "scePthreadAttrSetaffinity";
    if (nid == "m5-2bsNfv7s") return "scePthreadCondattrInit";
    if (nid == "WKAXJ4XBPQ4") return "scePthreadCondWait";
    if (nid == "9UK1vLZQft4") return "scePthreadMutexLock";
    if (nid == "tn3VlD0hG60") return "scePthreadMutexUnlock";
    if (nid == "OxhIB8LB-PQ") return "pthread_create";
    if (nid == "h9CcP3J0oVM") return "pthread_join";
    if (nid == "7H0iTOciTLo") return "pthread_mutex_lock";
    if (nid == "2Z+PpY6CaJg") return "pthread_mutex_unlock";
    if (nid == "Op8TBGY5KHg") return "pthread_cond_wait";
    // services/{memory,scoped_libc_extra,scoped_resolver}.hpp
    if (nid == "Q3VBxCXhUHs") return "memcpy";
    if (nid == "+P6FRGH4LfA") return "memmove";
    if (nid == "8zTFvBIAIN8") return "memset";
    if (nid == "8G2LB+A3rzg") return "atexit";
    if (nid == "L1SBTkC+Cvw") return "abort";
    if (nid == "L7f7zYwBvZA") return "_Thrd_detach";
    if (nid == "-QgqOT5u2Vk") return "_Assert";
    if (nid == "W0j6vCxh9Pc") return "_ZSt16_Throw_Cpp_errori";
    if (nid == "C4UgDHHPvdw") return "sceNetResolverCreate";
    if (nid == "kJlYH5uMAWI") return "sceNetResolverDestroy";
    // runtime/agc_submit.hpp and scoped_submit.hpp
    if (nid == "UglJIZjGssM") return "sceAgcDriverSubmitDcb";
    if (nid == "gSRnr79F8tQ") return "sceAgcDriverSubmitAcb";
    return {};
}
}
