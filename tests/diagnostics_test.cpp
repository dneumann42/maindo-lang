#include "diagnostics.hpp"
#include "evaluator.hpp"
#include "reader.hpp"

#include <doctest/doctest.h>

TEST_CASE("Source offsets are compact and independent of syntax identity")
{
    const auto source = Read("echo 0\n  echo (byte 256)");
    const auto &form = source.children[2];
    CHECK(form.offset == 9);
    CHECK(form.children[1].offset == 14);
    CHECK(form == Read("echo (byte 256)").children[1]);
    struct PreviousNodeLayout { Node::Type type; std::string lexeme; std::vector<Node> children; };
    CHECK(sizeof(Node) == sizeof(PreviousNodeLayout) + sizeof(source.annotation));
    CHECK_THROWS_WITH(Read(std::string(513, '(')), "1:513: syntax nesting limit exceeded");
}

TEST_CASE("Member and index chains respect the reader nesting limit")
{
    for (const std::string_view suffix : {".field", ".[0]"})
    {
        std::string source = "root";
        for (int i = 0; i < 32; ++i) source += suffix;
        CHECK_NOTHROW(Read(source));
        for (int i = 0; i < 512; ++i) source += suffix;
        CHECK_THROWS_WITH(Read(source), doctest::Contains("syntax nesting limit exceeded"));
    }
}

TEST_CASE("Caught errors retain their source windows and traces through rethrow and eval")
{
    const auto program = R"maindo(
fun blow-up {
    raise 42
}
original := try { (blow-up) } catch error { error }
assert (== original 42)
assert (== (error-details 42) nothing)
assert (== (try { raise original } catch again { error-details again }) (error-details original))
dynamic := try {
    eval (read "first := 0\n[].[(+ first 1)]")
} catch error {
    unless (is error Tuple) { fail "expected a pair" }
    assert (== error.[0] 'runtime-error)
    error-details error
}
list (error-details original) dynamic
)maindo";
    const auto result = maindo::eval(std::string_view(program));
    const auto *items = result.get_if<List>();
    REQUIRE(items);
    REQUIRE(items->items.size() == 2);
    const auto *original = items->items[0].get_if<String>();
    const auto *dynamic = items->items[1].get_if<String>();
    REQUIRE(original);
    REQUIRE(dynamic);
    CHECK(original->text.find("raise 42") != std::string::npos);
    CHECK(original->text.find("at blow-up (<input>:3:5)") != std::string::npos);
    CHECK(dynamic->text.find("<read>:2:1") != std::string::npos);
    CHECK(dynamic->text.find("[].[(+ first 1)]") != std::string::npos);
    CHECK(dynamic->text.find("Stack trace") != std::string::npos);
    CHECK(dynamic->text.find("blow-up") == std::string::npos);
}

TEST_CASE("Nested eval keeps the source of an earlier eval definition")
{
    const auto program = R"maindo(
try {
    eval "fun boom {\n    byte 256\n}\neval \"(boom)\""
} catch error {
    error-details error
}
)maindo";
    const auto result = maindo::eval(std::string_view(program));
    const auto *report = result.get_if<String>();
    REQUIRE(report);
    CHECK(report->text.find("<eval>:2:5") != std::string::npos);
    CHECK(report->text.find("2 |     byte 256") != std::string::npos);
    CHECK(report->text.find("at boom (<eval>:2:5)") != std::string::npos);
}

TEST_CASE("Compilation diagnostics include a source window and command expansion")
{
    const auto source = R"maindo(
command invalid { missing }
(invalid)
)maindo";
    try
    {
        maindo::compile_source(source, "macro.maindo");
        FAIL("expected a compilation diagnostic");
    }
    catch (const maindo::Diagnostic &error)
    {
        CHECK(std::string_view(error.what()) == "unknown name: missing");
        CHECK(error.details.find("macro.maindo:2:19") != std::string::npos);
        CHECK(error.details.find("expanding invalid (macro.maindo:3:1)") != std::string::npos);
    }
}
