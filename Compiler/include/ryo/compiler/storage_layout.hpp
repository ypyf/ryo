#pragma once

#include <cstdint>
#include <optional>
#include <ryo/compiler/hir.hpp>
#include <vector>

namespace ryo::compiler {

struct StorageLayout {
    std::uint64_t size = 0;
    std::uint64_t alignment = 1;
    std::uint64_t array_stride = 0;
    std::vector<std::uint64_t> field_offsets;
    std::vector<std::uint64_t> field_alignments;
    std::optional<std::uint64_t> enum_tag_offset;
    std::optional<std::uint64_t> enum_payload_offset;

    StorageLayout() = default;
    StorageLayout(std::uint64_t size, std::uint64_t alignment)
        : size(size)
        , alignment(alignment)
    {
    }
};

// All supported targets use the 64-bit data model. Aggregate layout follows
// the selected natural alignment unless a field declaration supplies an
// explicit field boundary. Type-level alignment contributes to the type
// alignment, while object alignment is carried by MIR slots and declarations.
// The concrete LLVM backend consumes these offsets for field addresses and ABI
// lowering.
std::optional<StorageLayout> storage_layout(const HIRTypeTable &types, TypeId type);

}
