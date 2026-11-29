#pragma once

#include <functional>

struct Node;
namespace maindo
{
struct SourceText;
using ResolveTypeCall = std::function<const Node *(const Node &callee)>;
void check_types(const Node &program, const SourceText *source, ResolveTypeCall resolve);
}
