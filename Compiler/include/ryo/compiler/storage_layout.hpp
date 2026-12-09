#pragma once

#include <cstdint>
#include <optional>
#include <ryo/compiler/hir_types.hpp>

namespace ryo::compiler {

struct StorageLayout {
    std::uint64_t size = 0;
    std::uint64_t alignment = 1;
};

// All supported targets use the 64-bit data model. Aggregate layout follows
// the selected C-compatible natural alignment, including trailing padding and
// fixed-array element allocation strides. The concrete LLVM backend uses its
// target DataLayout for field addresses and ABI lowering; this helper supplies
// the same profile's compile-time sizeof/alignof facts.
std::optional<StorageLayout> storage_layout(const HIRTypeTable &types, TypeId type);

}
