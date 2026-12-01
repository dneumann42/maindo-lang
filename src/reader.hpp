#pragma once

#include "ast.hpp"
#include <optional>
#include <span>
#include <string_view>

std::span<const std::string_view> BuiltinPostfixCommands();
void CollectPostfixCommands(const Node &program, std::vector<std::string_view> &commands);

// Optional lossless structure for source tooling. Offsets refer to the input.
struct SourcePart
{
    std::string_view kind;
    std::size_t begin;
    std::size_t end;
    std::vector<SourcePart> children;
};

struct Reader
{
    std::string_view source;
    std::size_t index{0};
    std::span<const std::string_view> postfixCommands = BuiltinPostfixCommands();

    std::string_view filename = "<input>";
    unsigned nesting = 0;
    std::vector<SourcePart> *parts = nullptr;
    bool allowBlockTypes = true;
    unsigned templates = 0;
    // Whether the last term read was a path such as m.name or xs.[0].
    bool readPath = false;

    bool atEof() noexcept;
    void next(std::size_t count = 1) noexcept;
    char chr() noexcept;
    void skipWhitespace() noexcept;
};

constexpr std::string_view SpecialChars{"()[]{}',.;\"^\\`~"};

bool IsWhitespace(char chr) noexcept;

Node ReadList(Reader &reader);
Node ReadNumber(Reader &reader);

std::optional<Node> ReadExpr(Reader &reader);
Node Read(std::string_view source, std::string_view filename = "<input>");
Node Read(Reader &reader);
