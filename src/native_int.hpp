#pragma once

#include "ast.hpp"
#include "compiler.hpp"

#include <functional>
#include <map>
#include <set>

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
    // Resolution supplies the site of a generic called with Int arguments.
    using ResolveGeneric = std::function<std::optional<unsigned>(std::string_view, std::size_t)>;
    // The global holding the native method a site's entry check selected.
    using SiteTarget = std::function<llvm_ir::Value(unsigned)>;
    std::map<const Node *, const llvm_ir::Function *> calls;
    std::map<const Node *, unsigned> generic_calls;
    unsigned operators = 0;
    // Every generic site the region can reach, including through its callees.
    std::set<unsigned> sites;

    static std::optional<IntPlan> analyze(const Node &body, const Names &parameters,
                                          const Resolve &resolve, const Available &available,
                                          const ResolveGeneric &resolve_generic);
    void emit(llvm_ir::Function &entry, const Node &body, const Names &parameters,
              const std::function<const llvm_ir::Function &(const llvm_ir::Function *)> &native,
              const SiteTarget &site_target, const SourceText *document = nullptr) const;
};
}
