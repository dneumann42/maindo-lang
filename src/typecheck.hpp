#pragma once

#include <functional>

struct Node;
struct Type;
namespace maindo
{
struct SourceText;
using ResolveTypeCall = std::function<const Node *(const Node &callee)>;
using RecordExpressionType = std::function<void(const Node &, const Type &)>;
void check_types(const Node &program, const SourceText *source, ResolveTypeCall resolve,
                 RecordExpressionType record = {});
}
