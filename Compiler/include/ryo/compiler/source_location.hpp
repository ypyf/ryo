#pragma once

#include <cstddef>

namespace ryo::compiler {

struct SourceSpan {
    std::size_t file_index = 0;
    std::size_t begin_offset = 0;
    std::size_t end_offset = 0;
};

} // namespace ryo::compiler
