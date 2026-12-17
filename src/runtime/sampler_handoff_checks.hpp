#pragma once

namespace ps5::runtime {
struct SamplerHandoffFields {
    const char* owner_identity{"not_checked"};
    const char* target_identity{"not_checked"};
    const char* source_copies{"not_checked"};
    const char* legacy_source_identity{"not_checked"};
    const char* owner_source_relation{"not_checked"};
    const char* dcb_copy{"not_checked"};
    const char* legacy_selector{"not_checked"};
    const char* packed_dcb_selector{"not_checked"};
    const char* selector_zero_candidate{"not_checked"};
    const char* bind_frame_link{"not_checked"};
    const char* bind_return{"not_checked"};
    const char* sampler_frame_link{"not_checked"};
    const char* sampler_return{"not_checked"};
    const char* update_frame_link{"not_checked"};
    const char* update_return{"not_checked"};
    const char* enclosing_frame_link{"not_checked"};
    const char* enclosing_return{"not_checked"};
    const char* sampler_helper_candidate{"not_checked"};
    const char* indexed_edge{"not_checked"};
    const char* indexed_selector{"not_checked"};
    const char* indexed_source{"not_checked"};
};

struct SamplerHandoffChecks {
    const char* completion{"not_checked"};
    const char* key{"not_checked"};
    const char* frame{"not_checked"};
    const char* owner_relation{"not_checked"};
    const char* outer_update_link{"not_checked"};
    SamplerHandoffFields fields{};
};

struct PostSamplerCopyChecks {
    const char* completion{"not_checked"};
    const char* binding{"not_checked"};
    const char* helper{"not_checked"};
    const char* caller_depth{"not_checked"};
    const char* size{"not_checked"};
    const char* list_state{"not_checked"};
    const char* list{"not_checked"};
    const char* destination{"not_checked"};
    const char* source_frame{"not_checked"};
    const char* source{"not_checked"};
    const char* dcb_template{"not_checked"};
    const char* producer_frame{"not_checked"};
    const char* producer_slot{"not_checked"};
    const char* update_link{"not_checked"};
    const char* outer_edge{"not_checked"};
    const char* caller_object{"not_checked"};
    const char* member_target{"not_checked"};
    const char* intermediate_call{"not_checked"};
};
}
