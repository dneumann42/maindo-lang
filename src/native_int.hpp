#pragma once

#include "ast.hpp"
#include "compiler.hpp"

#include <functional>
#include <map>

namespace maindo
{
struct SourceText;
enum class IntegerOperator { Add, Subtract, Multiply, Remainder, FloorDivide, Count };
enum class IntegerBinding { Primitive, Generic };
std::optional<IntegerOperator> integer_operator(std::string_view name);
std::string_view integer_generic(IntegerOperator op);
std::string_view integer_primitive(IntegerOperator op);
bool exact_int(const std::shared_ptr<const Type> &type);

struct IntPlan
{
    using Names = std::vector<std::string_view>;
    // Resolution supplies a boxed entry for a same-module integer function.
    using Resolve = std::function<const llvm_ir::Function *(std::string_view, std::size_t)>;
    // Checks that a primitive or standard operator has its expected binding.
    using Available = std::function<bool(std::string_view, IntegerBinding)>;
    std::map<const Node *, const llvm_ir::Function *> calls;
    unsigned operators = 0;

    static std::optional<IntPlan> analyze(const Node &body, const Names &parameters,
                                          const Resolve &resolve, const Available &available);
    void emit(llvm_ir::Function &entry, const Node &body, const Names &parameters,
              const std::function<const llvm_ir::Function &(const llvm_ir::Function *)> &native,
              const SourceText *document = nullptr) const;
};
}
