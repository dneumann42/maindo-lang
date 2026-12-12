#include "eval_internal.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>
#include <cstdlib>
#include <fstream>

namespace
{
class LibraryFixture
{
public:
    LibraryFixture()
    {
        auto directory = (std::filesystem::temp_directory_path() / "owl-libraries-XXXXXX").string();
        if (!mkdtemp(directory.data())) throw std::runtime_error("cannot create test directory");
        root = std::move(directory);
    }

    ~LibraryFixture()
    {
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }

    void write(const std::filesystem::path &name, std::string_view text) const
    {
        auto path = root / name;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream output(path);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output << text;
        output.close();
    }

    std::filesystem::path path(const std::filesystem::path &name) const { return root / name; }

    owl::SourceLibrary load(std::string_view entry = "main") const
    {
        return owl::load_library(root / "app" / (std::string(entry) + ".owl"), root / "installed");
    }

private:
    std::filesystem::path root;
};
}

TEST_CASE("Quoted syntax keeps its filename when modules have identical source text")
{
    LibraryFixture fixture;
    fixture.write("app/main.owl", "use a\nuse b\nlist (a.quoted 0) (b.quoted 0)\n");
    const auto source = "export [quoted]\nfun quoted unused { 'example }\n";
    fixture.write("app/a.owl", source);
    fixture.write("app/b.owl", source);
    const auto result = owl::eval_library(fixture.load());
    const auto &items = owl::as<List>(result).items;
    REQUIRE(items.size() == 2);
    const auto first = items[0].syntax_source();
    const auto second = items[1].syntax_source();
    REQUIRE(first);
    REQUIRE(second);
    CHECK(first->name.ends_with("/a.owl"));
    CHECK(second->name.ends_with("/b.owl"));
}

TEST_CASE("Required library names cannot contain null bytes")
{
    LibraryFixture fixture;
    fixture.write("app/main.owl", "require \"tools\\0suffix\"\n");
    fixture.write("installed/tools/math.owl", "value := 42\n");
    CHECK_THROWS_WITH(fixture.load(), doctest::Contains("invalid library name"));
}

TEST_CASE("A project directory does not hide an installed library of the same name")
{
    LibraryFixture fixture;
    fixture.write("tools/main.owl", "require tools\nuse tools.Greet as g\ng.hello 6\n");
    fixture.write("installed/tools/greet.owl", "fun hello x { + x 1 }\n");
    const auto library = owl::load_library(fixture.path("tools/main.owl"), fixture.path("installed"));
    CHECK(owl::display(owl::eval_library(library)) == "7");
    fixture.write("tools/self.owl", "require \"@tools\"\n");
    CHECK_THROWS_WITH(owl::load_library(fixture.path("tools/self.owl"), fixture.path("installed")),
                      doctest::Contains("invalid library name"));
}

TEST_CASE("Modules resolve exports, self imports, and cyclic function calls")
{
    LibraryFixture fixture;
    fixture.write("app/main.owl", R"owl(
use a
import a
import a as b
use a import [twice]
fun double-private n { 0 }
seen := a
assert (== a.version "test")
assert (== (seen.factorial 5) 120)
assert (== (b.factorial 4) 24)
assert (== (factorial 3) 6)
assert (== (a.twice 9) 18)
assert (== (twice 10) 20)
assert (== (HelloWorld.even 4) true)
assert (== (Other.odd 3) true)
a.count
)owl");
    fixture.write("app/a.owl", R"owl(
use a
export [factorial, twice, double-private, version, count]
count := 0
count @= + count 1
version := "test"
fun factorial n {
    if (< n 2) { ^ 1 }
    * n (a.factorial (- n 1))
}
command twice form { `(A.double-private ~form) }
fun double-private n { + n n }
hidden := 0
)owl");
    fixture.write("app/helloWorld.owl", R"owl(
use Other
fun even n { if (== n 0) true else (Other.odd (- n 1)) }
)owl");
    fixture.write("app/other.owl", R"owl(
use HelloWorld
fun odd n { if (== n 0) false else (HelloWorld.even (- n 1)) }
)owl");

    CHECK(owl::eval_library(fixture.load()) == Object{Number{1}});
    fixture.write("app/private.owl", "use a\na.hidden\n");
    CHECK_THROWS_WITH(owl::compile_ir(fixture.load("private"), false, {}),
                      doctest::Contains("does not export hidden"));
}

TEST_CASE("Required libraries resolve transitive modules and share globals with eval")
{
    LibraryFixture fixture;
    fixture.write("app/main.owl", R"owl(
require tools as kit
use kit.Numbers import [times]
use kit.Numbers as n
assert (== (times 5) 10)
assert (== (eval '(n.increment 1)) 1)
assert (== n.count 1)
data := kit
numbers := data.Numbers
numbers.times 21
)owl");
    fixture.write("installed/tools/numbers.owl", R"owl(
require arithmetic
import arithmetic.Math
export [times increment count]
count := 0
fun times x { multiply x 2 }
fun increment step {
    count @= + count step
    count
}
)owl");
    fixture.write("installed/arithmetic/math.owl", R"owl(
fun multiply a b { * a b }
)owl");

    CHECK(owl::eval_library(fixture.load()) == Object{Number{42}});
}

TEST_CASE("Exported type declarations participate in checking and runtime dispatch")
{
    LibraryFixture fixture;
    fixture.write("app/kinds.owl", R"owl(
export [Caption Token]
class Caption (| String Char)
class Token Symbol
)owl");
    fixture.write("app/main.owl", R"owl(
use kinds import [Caption Token]
fun caption value Caption -> Text { value }
value Caption := "label"
token Symbol := Token
assert (== (caption value) value)
assert (is Token Symbol)
assert (is (shared 1) OwningReference)
assert (is (shared 1) Reference)
assert (is 42 Scalar)
assert (not (is [] Scalar))
token
)owl");
    CHECK(owl::eval_library(fixture.load()) == Object{Symbol{"Token"}});

    fixture.write("app/main.owl", "use kinds import [Caption]\nvalue Caption := 42\n");
    CHECK_THROWS_WITH(owl::eval_library(fixture.load()),
                      doctest::Contains("expected Caption, got Int"));
}

TEST_CASE("The REPL module browser describes public exports without initializing the module")
{
    LibraryFixture fixture;
    fixture.write("app/helpers.owl", R"owl(
export [double]
fun double x Int { * x 2 }
)owl");
    fixture.write("app/my tools.owl", R"owl(
include Helpers
export [answer double greeting greet expand lookup]
answer := 42
greeting := "hello"
hidden := false
fun greet name String -> String { name }
command expand form { form }
generic lookup String -> Int
fail "inspecting exports must not run this initializer"
)owl");
    const auto exports = owl::inspect_repl_module(fixture.path("app"), "My tools");
    const auto row = [](std::string name, std::string type) {
        return Object{List{{String{std::move(name)}, String{std::move(type)}}}};
    };
    CHECK(exports.items == std::vector<Object>{row("answer", "Int"), row("double", "(Int -> Int)"),
        row("expand", "Command"), row("greet", "(String -> String)"), row("greeting", "String"),
        row("lookup", "(String -> Int)")});
}
