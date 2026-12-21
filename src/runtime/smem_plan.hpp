#pragma once
#include "runtime/smem_contract.hpp"
#include <span>

namespace ps5::runtime::smem {
// Entry is a word index into the full registered allocation.
Plan plan_program(std::span<const gpu::Word> code, std::size_t entry,
                  std::span<const gpu::Word> users);
}
