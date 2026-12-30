#include "scoped_validation_class.hpp"

using namespace ps5::runtime::live_profile;

static_assert(validation_category("unsupported_scoped_service") == "unsupported_service");
static_assert(validation_category("unresolved_call") == "unresolved_import");
static_assert(validation_category("unsupported_scoped_submission") == "unsupported_gpu");
static_assert(validation_category("unsupported_scoped_compute_kernel") == "unsupported_gpu");
static_assert(validation_category("unsupported_scoped_image") == "unsupported");
static_assert(validation_category("invalid_scoped_packet") == "gpu");
static_assert(validation_category("unsupported_scoped_mutex_type") == "unsupported");
static_assert(validation_category("invalid_scoped_mutex") == "synchronization");
static_assert(validation_category("scoped_workers_blocked") == "synchronization");
static_assert(validation_category("write_protected") == "memory_access");
static_assert(validation_category("execute_unmapped") == "memory_access");
static_assert(validation_category("memcpy_read_denied") == "memory_access");
static_assert(validation_category("invalid_scoped_memory_range") == "invalid_guest_argument");
static_assert(validation_category("changed_scoped_return") == "guest_control_flow");
static_assert(validation_category("invalid_instruction") == "cpu_instruction");
static_assert(validation_category("guest_assert_failed") == "guest_termination");
static_assert(validation_category("guest_throw_cpp_error") == "guest_termination");
static_assert(validation_category("guest_libc_abort") == "guest_termination");
static_assert(validation_category("guest_libc_exit") == "guest_exit");
static_assert(validation_category("checkpoint_worker_limit") == "checkpoint");
static_assert(validation_category("deadline") == "execution_control");
static_assert(validation_category("direct_mapping_limit") == "runtime_limit");
static_assert(validation_category("invalid_scoped_provider") == "inconclusive");
static_assert(validation_category("") == "inconclusive");
static_assert(validation_service("6UgtwV+0zb4") == "scePthreadCreate");
static_assert(validation_service("L1SBTkC+Cvw") == "abort");
static_assert(validation_service("Q3VBxCXhUHs") == "memcpy");
static_assert(validation_service("UglJIZjGssM") == "sceAgcDriverSubmitDcb");
static_assert(validation_service("6UgtwV+0zb4#C#D").empty());
static_assert(validation_service("").empty());

int main() {}
