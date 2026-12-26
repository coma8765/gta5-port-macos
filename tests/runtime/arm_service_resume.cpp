#include "runtime/arm_service_resume.hpp"
#include <array>
#include <stdexcept>

using namespace ps5::runtime;

int main() {
    constexpr unsigned owner = 3;
    constexpr std::array sole{owner};
    constexpr std::array multi{owner, owner + 1};
    const auto require = [](bool accepted) {
        if (!accepted) throw std::runtime_error("unexpected ARM math resume admission");
    };
    DynamicImport call{nullptr, Service::sinf, 0, true, true, true};
    for (auto s : {Service::sinf, Service::cosf, Service::fmodf, Service::remainderf,
                   Service::powf, Service::ldexp, Service::scalar_math}) {
        call.service = s;
        require(resumable_math(call, false, owner, owner, sole));
        require(!resumable_math(call, true, owner, owner, sole));
        require(!resumable_math(call, false, owner + 1, owner, sole));
        require(!resumable_math(call, false, owner, owner + 1, sole));
        require(!resumable_math(call, false, owner, owner, {}));
        require(!resumable_math(call, false, owner, owner, multi));
        require(!resumable_math(call, false, owner, owner, std::array{owner + 1}));
        for (auto field : {&DynamicImport::scalar, &DynamicImport::matches, &DynamicImport::ordinary}) {
            call.*field = false;
            require(!resumable_math(call, false, owner, owner, sole));
            call.*field = true;
        }
    }
    for (auto s : {Service::float_math, Service::copy, Service::draw_auto}) {
        call.service = s;
        require(!resumable_math(call, false, owner, owner, sole));
    }
    call.service.reset();
    require(!resumable_math(call, false, owner, owner, sole));
}
