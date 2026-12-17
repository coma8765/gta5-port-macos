#pragma once

namespace ps5::runtime {
struct SamplerHandoffChecks {
    const char* completion{"not_checked"};
    const char* key{"not_checked"};
    const char* frame{"not_checked"};
    const char* owner_relation{"not_checked"};
    const char* outer_update_link{"not_checked"};
};
}
