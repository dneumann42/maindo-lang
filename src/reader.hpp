#pragma once

#include "ast.hpp"
#include <memory>
#include <optional>

struct Reader
{
    std::string_view source;
    int index{0};

    bool atEof() noexcept;
    void next(int count = 1) noexcept;
    char chr() noexcept;
    void skipWhitespace() noexcept;
};

constexpr std::string_view SpecialChars{"()[]{}'<>,.@#;"};

bool IsWhitespace(char chr) noexcept;

Node ReadList(Reader &reader);
Node ReadNumber(Reader &reader);

std::optional<Node> ReadExpr(Reader &reader);
Node Read(std::string_view source);
