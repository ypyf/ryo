#pragma once

#include <string>
#include <set>
#include <unordered_map>
#include <vector>

#include <ryo/compiler/ir.hpp>

namespace ryo::compiler {

struct BorrowDiagnostic {
    FunctionId function = 0;
    BlockId block = 0;
    SourceSpan span;
    std::string message;
};

struct BorrowCheckResult {
    std::vector<BorrowDiagnostic> diagnostics;
    [[nodiscard]] bool valid() const { return diagnostics.empty(); }
};

class BorrowChecker {
public:
    [[nodiscard]] BorrowCheckResult check(MirProgram &program, bool check_unsafe = false);
    [[nodiscard]] BorrowCheckResult materialize_cleanup(MirProgram &program);

private:
    const MirProgram *program_ = nullptr;
    bool check_unsafe_ = false;
    std::vector<BorrowDiagnostic> diagnostics_;
    std::unordered_map<FunctionId, std::vector<MirDependencySummaryEntry>> dependency_summaries_;
    bool final_pass_ = false;

    bool check_function(MirFunction &function);
    void materialize_cleanup_for_function(MirFunction &function);
    void report(FunctionId function, BlockId block, SourceSpan span, std::string message);
};

} // namespace ryo::compiler
