#include "eval_internal.hpp"
#include "runtime/persist.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>
#include <atomic>
#include <filesystem>
#include <fstream>

namespace
{
// Each script case runs through maindo.Pickle itself, so a case covers the
// primitives, the library wrapper, and the reconstruct-via-eval path. The
// program compiles as a real project entry module, and asserts its own
// round trip; any failed assertion throws.
void pickle(std::string_view program)
{
    static std::atomic<int> counter{0};
    const auto root = std::filesystem::temp_directory_path() /
        ("maindo-pickle-" + std::to_string(static_cast<long long>(counter++)));
    std::filesystem::remove_all(root);
    struct Clean final
    {
        std::filesystem::path at;
        ~Clean() { std::error_code ignored; std::filesystem::remove_all(at, ignored); }
    } cleaner{root};
    std::filesystem::create_directories(root / "app");
    {
        std::ofstream entry{root / "app" / "main.maindo"};
        entry << "use maindo.Pickle as pickle\n" << program << "\nnothing\n";
    }
    try
    {
        maindo::eval_library(maindo::load_library(root / "app" / "main.maindo", root / "installed"));
    }
    catch (const maindo::Raised &error)
    {
        std::ostringstream out;
        maindo::print_error(out, error);
        FAIL("raised: " << out.str());
    }
    catch (const std::exception &error)
    {
        std::ostringstream out;
        maindo::print_error(out, error);
        FAIL(out.str());
    }
}
}

TEST_CASE("Pickle round-trips scalar and collection values")
{
    pickle(R"maindo(
        values := [42, -7, 3.5, "text", (symbol "sym"), (char "e"), true]
        copy := check-type (pickle.from-bytes (pickle.to-bytes values)) List
        assert (== copy values)
        nested := record [a = [1 2 [3 {4 = "five"}]], b = (record [c = 0.5])]
        assert (== (pickle.from-bytes (pickle.to-bytes nested)) nested)
    )maindo");
}

TEST_CASE("Pickle restores closures and the functions a record holds")
{
    pickle(R"maindo(
        adder := (lambda n Number (lambda x { + x n }))
        state := record [scale = adder, shout = (lambda text String { concat-text [text "!"] })]
        copy := check-type (pickle.from-bytes (pickle.to-bytes state)) Record
        scale := check-type copy.scale (Number -> Object)
        five := check-type (scale 5) (Number -> Object)
        assert (== (five 10) 15.0)
        shout := check-type copy.shout (String -> Object)
        assert (== (shout "hi") "hi!")
    )maindo");
}

TEST_CASE("Pickle closures keep behavior when captures are collections")
{
    pickle(R"maindo(
        build := (lambda table Record { lambda key Symbol { check-type table.(key) Number } })
        lookup := build (record [a = 1, b = 2])
        copy := pickle.from-bytes (pickle.to-bytes lookup)
        fn := check-type copy (Symbol -> Number)
        assert (== (fn (symbol "b")) 2)
    )maindo");
}

TEST_CASE("Pickle preserves shared references and their aliasing")
{
    pickle(R"maindo(
        cell := &+ [1 2]
        pair := [cell cell]
        copy := check-type (pickle.from-bytes (pickle.to-bytes pair)) List
        left := check-type copy.0 SharedRef
        right := check-type copy.1 SharedRef
        assert (== left right)
        assert (== (read-ref left) [1 2])
        assert (== (read-ref right) [1 2])
    )maindo");
}

TEST_CASE("Pickle preserves cyclic structures through a reference")
{
    pickle(R"maindo(
        cell := &+ []
        inner := record [self = cell, number = 7]
        $append-list-ref cell inner
        copy := check-type (pickle.from-bytes (pickle.to-bytes cell)) SharedRef
        back := check-type (read-ref copy) List
        cycled := check-type (check-type back.0 Record).self SharedRef
        assert (== cycled copy)
        entry := check-type back.0 Record
        assert (== entry.number 7)
    )maindo");
}

TEST_CASE("Pickle stores named functions as the program's live values")
{
    pickle(R"maindo(
        state := record [probe = maindo.Os.path-exists]
        copy := check-type (pickle.from-bytes (pickle.to-bytes state)) Record
        live := check-type copy.probe (String -> Boolean)
        assert (live "/etc/hostname")
        assert (== (to-source live) (to-source maindo.Os.path-exists))
    )maindo");
}

TEST_CASE("Pickle saves module namespaces by name")
{
    pickle(R"maindo(
        copy := pickle.to-bytes maindo.Binary (record [(symbol "maindo.Binary") = maindo.Binary])
        saved := pickle.from-bytes copy
        probe := check-type (check-type saved Record).evaluate-binary-expression Callable
        assert (== (to-source probe) (to-source maindo.Binary.evaluate-binary-expression))
    )maindo");
}

TEST_CASE("Pickle keeps keys, tuples, types, and syntax intact")
{
    pickle(R"maindo(
        values := [7.0 0 (char "z") (record [1 = "int key", "str" = 2])
                   (pair 1 2) (make-type "List" [Int]) '(a b (c 1))]
        copy := check-type (pickle.from-bytes (pickle.to-bytes values)) List
        assert (== (length copy) (length values))
        assert (== copy values)
    )maindo");
}

TEST_CASE("Pickle stores large buffers as blobs and queries runs lazily")
{
    const std::filesystem::path file = std::filesystem::temp_directory_path() / "maindo-pickle-runs.mdo";
    std::filesystem::remove(file);
    const auto path_text = file.string();
    pickle("big := []\n"
           "index := 0\n"
           "while (< index 400) { big @= append (move big) index\n index += 1 }\n"
           "blob := \"seed\"\n"
           "fill := 0\n"
           "while (< fill 7) { blob @= concat-text [blob blob]\n fill += 1 }\n"
           "data := record [numbers = big, text = blob]\n"
           "assert (pickle.save data \"" + path_text + "\")\n");
    pickle("handle := pickle.open \"" + path_text + "\"\n"
           "report := pickle.describe handle\n"
           "sections := check-type report.sections List\n"
           "run-id := -1\n"
           "index := 0\n"
           "while (< index (length sections)) {\n"
           "    section := check-type sections.(index) Record\n"
           "    when (== section.dtype (symbol \"int\")) { run-id @= check-type section.id Int }\n"
           "    index += 1\n"
           "}\n"
           "assert (>= run-id 1)\n"
           "window := check-type (pickle.slice handle run-id 10 5) List\n"
           "assert (== window [10 11 12 13 14])\n"
           "full := check-type (pickle.fetch handle 1) Record\n"
           "assert (== (length (check-type full.numbers List)) 400)\n"
           "assert (== (length (check-type full.text String)) 512)\n"
           "assert (pickle.close handle)\n");
    std::ifstream input{file, std::ios::binary};
    const std::string bytes{(std::istreambuf_iterator<char>(input)), {}};
    CHECK(bytes.starts_with("MDP1"));
    // 400 int64 values plus a 512-byte buffer: raw sections keep the file
    // far smaller than a per-value textual encoding of the same graph.
    CHECK(bytes.size() < 5000);
    std::filesystem::remove(file);
}

TEST_CASE("Pickle rejects corrupt and foreign documents")
{
    CHECK_THROWS_WITH(maindo::persist::decode("not a pickle document at all........", Object{}),
                      doctest::Contains("not a pickle document"));
    const std::string encoded = maindo::persist::encode(Object{List{{Int{1}, Int{2}}}}, Object{});
    auto damaged = encoded;
    damaged[encoded.size() / 2] ^= static_cast<char>(0xff);
    CHECK_THROWS_WITH(maindo::persist::decode(damaged, Object{}), doctest::Contains("checksum"));
}

TEST_CASE("Pickle reports unnamed host functions")
{
    pickle(R"maindo(
        streams := string-stream-operations "in"
        problem := try (pickle.to-bytes streams.0) catch raised-value { raised-value }
        text := check-type problem String
        assert (!= (find-text text "host function") nothing)
    )maindo");
}

TEST_CASE("Pickle raw mode answers with placeholder records")
{
    const Object lambda = [&] {
        const auto scope = std::make_unique<maindo::ProgramScope>();
        return maindo::eval(std::string_view("f := (lambda x Number { + x 1 })\nf"));
    }();
    const Object options = Record{{{Symbol{"raw"}, Boolean{true}}}};
    const auto encoded = maindo::persist::encode(lambda, options);
    const Object copy = [&] {
        const auto scope = std::make_unique<maindo::ProgramScope>();
        return maindo::persist::decode(encoded, options);
    }();
    const auto &entry = maindo::as<Record>(copy);
    CHECK(maindo::as<String>(entry.values.at(Object{Symbol{"kind"}})).text == "closure");
    CHECK(maindo::as<String>(entry.values.at(Object{Symbol{"expression"}})).text.find('+') != std::string::npos);
}

TEST_CASE("Pickle round-trips struct values through their class names")
{
    pickle(R"maindo(
        struct Point [x Number, y Number]
        origin := Point 0 0
        copy := check-type (pickle.from-bytes (pickle.to-bytes origin)) Point
        assert (== (class-name (value-class copy)) "Point")
        assert (== copy.x 0)
        assert (== copy.y 0)
        grid := record [corner = origin, again = origin]
        saved := check-type (pickle.from-bytes (pickle.to-bytes grid)) Record
        first := check-type saved.corner Point
        second := check-type saved.again Point
        assert (== first second)
    )maindo");
}

TEST_CASE("Pickle rebuilds anonymous generics with their methods")
{
    pickle(R"maindo(
        thing := make-generic "thing" 1
        register-typed-method thing [(make-type "Int" [])] (lambda x Int { + x 1 })
        copy := pickle.from-bytes (pickle.to-bytes thing)
        dispatch := check-type copy Generic
        assert (== (dispatch 41) 42)
    )maindo");
}

TEST_CASE("Pickle documents round-trip through the C++ API without eval context")
{
    const auto encoded = maindo::persist::encode(Object{List{{Int{1}, Int{2}, Int{3}}}}, Object{});
    const auto copy = maindo::persist::decode(encoded, Object{});
    CHECK(copy == Object{List{{Int{1}, Int{2}, Int{3}}}});
}
