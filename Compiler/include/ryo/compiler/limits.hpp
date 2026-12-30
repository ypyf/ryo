#pragma once

#include <cstddef>
#include <cstdint>

namespace ryo::compiler::limits {

inline constexpr std::size_t default_constant_evaluation_depth = 512;
inline constexpr std::size_t default_constant_evaluation_work = 1000000;
inline constexpr std::size_t default_constant_evaluation_instances = 4096;
inline constexpr std::size_t default_constant_evaluation_memory = 64 * 1024 * 1024;
inline constexpr std::size_t maximum_generic_instances = 4096;
inline constexpr std::uint64_t llvm_diagnostic_buffer_capacity = 4096;

} // namespace ryo::compiler::limits
