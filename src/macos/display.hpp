#pragma once
#include "macos/presenter.hpp"
#include "services/display.hpp"

namespace ps5::macos {
// Drain one queued buffer. Present returns zero only after drawable confirmation.
// Without a viewport this completes the flip headlessly, without display credit.
int present_next(services::Display& display, const Present& present);
}
