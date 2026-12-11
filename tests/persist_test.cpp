#include "envs.hpp"
#include "eval_internal.hpp"
#include "libraries.hpp"
#include "runtime.hpp"
#include "runtime/persist.hpp"

#include <atomic>
#include <cmath>
#include <doctest/doctest.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <unistd.h>

namespace
{
std::filesystem::path scratch(std::string_view name)
{
    static std::atomic<int> counter{0};
    return std::filesystem::temp_directory_path() /
           ("maindo-pickle-" + std::to_string(::getpid()) + "-" + std::to_string(counter++) + "-" + std::string(name));
}

// Runs program as the entry module of a fresh program, beside the given
// modules of the same library.
void pickle(std::string_view program, const std::map<std::string, std::string> &modules = {})
{
    const auto root = scratch("program");
    struct Clean final
    {
        std::filesystem::path at;
        ~Clean()
        {
            std::error_code ignored;
            std::filesystem::remove_all(at, ignored);
        }
    } cleaner{root};
    std::filesystem::create_directories(root / "app");
    for (const auto &[name, source] : modules) std::ofstream{root / "app" / (name + ".maindo")} << source;
    std::ofstream{root / "app" / "main.maindo"} << "use maindo.Pickle as pickle\n" << program << "\nnothing\n";
    try
    {
        maindo::eval_library(maindo::load_library(root / "app" / "main.maindo", root / "installed"));
    }
    catch (const std::exception &error)
    {
        std::ostringstream out;
        maindo::print_error(out, error);
        FAIL(out.str());
    }
}

// A document path to save in one program and load in another.
struct Document
{
    std::filesystem::path path = scratch("document.mdo");
    ~Document() { std::filesystem::remove(path); }
    std::string text() const { return "\"" + path.string() + "\""; }
};

Object round_trip(const Object &value) { return maindo::persist::decode(maindo::persist::encode(value, {}), {}); }

std::uint32_t crc32(std::string_view bytes)
{
    std::uint32_t value = 0xffffffffU;
    for (const unsigned char byte : bytes)
    {
        value ^= byte;
        for (int bit = 0; bit < 8; ++bit) value = (value >> 1) ^ (0xedb88320U & (0U - (value & 1U)));
    }
    return ~value;
}

void fix_crc(std::string &document)
{
    const auto body_end = document.size() - 20;
    const std::uint64_t sum = crc32(std::string_view(document).substr(0, body_end + 8));
    for (int i = 0; i < 8; ++i) document[body_end + 8 + i] = static_cast<char>((sum >> (8 * i)) & 0xff);
}
} // namespace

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

TEST_CASE("Pickle keeps keys, tuples, types, and syntax intact")
{
    pickle(R"maindo(
        values := [7.0 0 (char "z") (record [1 = "int key", "str" = 2])
                   (pair 1 2) (make-type "List" [Int]) '(a b (c 1))]
        copy := check-type (pickle.from-bytes (pickle.to-bytes values)) List
        assert (== copy values)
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
        assert (== (five 10) 15)
        shout := check-type copy.shout (String -> Object)
        assert (== (shout "hi") "hi!")
        lookup := (lambda table Record { lambda key Symbol { check-type table.(key) Number } }) (record [a = 1, b = 2])
        restored := check-type (pickle.from-bytes (pickle.to-bytes lookup)) (Symbol -> Number)
        assert (== (restored (symbol "b")) 2)
    )maindo");
}

TEST_CASE("Pickle keeps a function's identity where the graph repeats it")
{
    pickle(R"maindo(
        add := #x Number { + x 1 }
        copy := check-type (pickle.from-bytes (pickle.to-bytes [add add])) List
        assert (== copy.0 copy.1)
    )maindo");
}

TEST_CASE("Pickle restores defaults and rest parameters")
{
    pickle(R"maindo(
        with-default := (lambda (x Number = 7) { + x 1 })
        rest := (lambda xs... { length xs })
        probe := #ignored { [(with-default) (with-default 1) (rest 1 2 3)] }
        copy := check-type (pickle.from-bytes (pickle.to-bytes probe)) (Object -> Object)
        assert (== (copy nothing) [8 2 3])
    )maindo");
}

TEST_CASE("Pickle preserves shared references, their aliasing, and cycles")
{
    pickle(R"maindo(
        cell := &+ [1 2]
        copy := check-type (pickle.from-bytes (pickle.to-bytes [cell cell])) List
        left := check-type copy.0 SharedRef
        right := check-type copy.1 SharedRef
        assert (== left right)
        write-ref left [3]
        assert (== (read-ref right) [3])
        assert (== (read-ref cell) [1 2])

        loop := &+ []
        $append-list-ref loop (record [self = loop, number = 7])
        back := check-type (pickle.from-bytes (pickle.to-bytes loop)) SharedRef
        entry := check-type (check-type (read-ref back) List).0 Record
        assert (== entry.number 7)
        assert (== (check-type entry.self SharedRef) back)
    )maindo");
}

TEST_CASE("Pickle restores closures in cyclic containers")
{
    pickle(R"maindo(
        holder := &+ []
        describe := (lambda ignored { length (read-ref holder) })
        $append-list-ref holder describe
        copy := check-type (pickle.from-bytes (pickle.to-bytes holder)) SharedRef
        items := check-type (read-ref copy) List
        fn := check-type items.0 (Object -> Object)
        assert (== (fn nothing) 1)
        $append-list-ref copy 2
        assert (== (fn nothing) 2)
    )maindo");
}

TEST_CASE("Pickle keeps weak references to cells the document holds")
{
    pickle(R"maindo(
        cell := &+ 42
        copy := check-type (pickle.from-bytes (pickle.to-bytes [cell (&! cell)])) List
        shared := check-type copy.0 SharedRef
        weak := check-type copy.1 WeakRef
        assert (== (lock weak) shared)
        alone := check-type (pickle.from-bytes (pickle.to-bytes (&! cell))) WeakRef
        assert (== (lock alone) nothing)
    )maindo");
}

TEST_CASE("Pickle refuses borrowed references")
{
    pickle(R"maindo(
        target := 5
        problem := try (pickle.to-bytes (& target)) catch raised-value { raised-value }
        assert (!= (find-text (check-type problem String) "borrowed reference") nothing)
    )maindo");
}

TEST_CASE("Pickle saves the standard library by name")
{
    pickle(R"maindo(
        state := record [probe = maindo.Os.path-exists, binary = maindo.Binary, show = maindo.Tostring.tostring]
        copy := check-type (pickle.from-bytes (pickle.to-bytes state)) Record
        live := check-type copy.probe (String -> Boolean)
        assert (live "/")
        assert (== (to-source live) (to-source maindo.Os.path-exists))
        binary := check-type copy.binary Record
        assert (== (to-source binary.evaluate-binary-expression) (to-source maindo.Binary.evaluate-binary-expression))
        assert (== copy.show maindo.Tostring.tostring)
    )maindo");
}

TEST_CASE("Pickle saves every builtin module namespace by name")
{
    for (const auto &module : maindo::builtin_modules())
    {
        const auto &name = module.name;
        if (name.starts_with("Repl") || name == "Cli" || name == "Base") continue;
        CAPTURE(name);
        pickle("copy := check-type (pickle.from-bytes (pickle.to-bytes maindo." + name + ")) Record\n" +
               "assert (== (pickle.to-bytes copy) (pickle.to-bytes maindo." + name + "))\n");
    }
}

TEST_CASE("Pickle names host functions through :named")
{
    pickle(R"maindo(
        streams := string-stream-operations "in"
        problem := try (pickle.to-bytes streams.0) catch raised-value { raised-value }
        assert (!= (find-text (check-type problem String) "host function") nothing)
        host := streams.0
        names := record [reader = host]
        bytes := pickle.to-bytes [host] (named = names)
        missing := try (pickle.from-bytes bytes) catch raised-value { raised-value }
        assert (!= (find-text (check-type missing String) "pass it in :named") nothing)
        copy := check-type (pickle.from-bytes bytes (named = names)) List
        assert (== copy.0 host)
    )maindo");
}

TEST_CASE("Pickle restores functions with the module values they read, in a new program")
{
    Document document;
    pickle(R"maindo(
        offset := 100
        tally := 0
        fun helper x Number -> Number { + x offset }
        fun fact n Number -> Number { if (<= n 1) { 1 } else { * n (fact (- n 1)) } }
        fun ping n Number -> Number { if (<= n 0) { 0 } else { pong (- n 1) } }
        fun pong n Number -> Number { if (<= n 0) { 1 } else { ping (- n 1) } }
        bump := (lambda ignored { tally += 1 })
        peek := (lambda ignored { tally })
        make-adder := #n Number { #x { + x n } }
        adders := []
        index := 0
        while (< index 50) {
            adders @= append (move adders) (make-adder index)
            index += 1
        }
        assert (pickle.save (record [helper = helper, fact = fact, ping = ping, bump = bump, peek = peek,
                                     adders = adders]) )maindo" + document.text() + R"maindo()
    )maindo");
    pickle(R"maindo(
        state := check-type (pickle.load )maindo" + document.text() + R"maindo() Record
        helper := check-type state.helper (Number -> Number)
        assert (== (helper 5) 105)
        fact := check-type state.fact (Number -> Number)
        assert (== (fact 5) 120)
        ping := check-type state.ping (Number -> Number)
        assert (== (ping 3) 1)
        assert (== (ping 4) 0)
        bump := check-type state.bump (Object -> Object)
        peek := check-type state.peek (Object -> Object)
        (bump nothing)
        (bump nothing)
        assert (== (peek nothing) 2)
        adders := check-type state.adders List
        assert (== (length adders) 50)
        last := check-type adders.49 (Object -> Object)
        assert (== (last 1) 50)
    )maindo");
}

TEST_CASE("Pickle restores code that reads other modules, in a new program")
{
    Document document;
    pickle(R"maindo(
        use scale
        import scale as s
        lift := #x { s.times (scale.times x) }
        assert (pickle.save lift )maindo" + document.text() + R"maindo()
    )maindo",
           {{"scale", "export [times]\nfactor := 3\nfun times x { * x factor }\n"}});
    pickle(R"maindo(
        lift := check-type (pickle.load )maindo" + document.text() + R"maindo() (Object -> Object)
        assert (== (lift 2) 18)
    )maindo");
}

TEST_CASE("Pickle restores classes and generics with their methods, in a new program")
{
    Document document;
    pickle(R"maindo(
        struct Vec3 x Number y Number
        generic length2 Self -> Number
        method length2 v Vec3 -> Number { + (* v.x v.x) (* v.y v.y) }
        thing := make-generic "thing" 1
        register-typed-method thing [(make-type "Int" [])] (lambda x Int { if (<= x 0) { 100 } else { + 1 (thing (- x 1)) } })
        origin := (Vec3 0 0)
        assert (pickle.save (record [p = (Vec3 3 4), len = length2, thing = thing, corners = [origin origin]])
                            )maindo" + document.text() + R"maindo()
    )maindo");
    pickle(R"maindo(
        state := check-type (pickle.load )maindo" + document.text() + R"maindo() Record
        assert (== (class-name (value-class state.p)) "Vec3")
        len := check-type state.len Generic
        assert (== (len state.p) 25)
        built := maindo.Core.make-struct (value-class state.p) (record [x = 6, y = 8])
        assert (== (len built) 100)
        assert (== (tostring state.p) "(Vec3 (x = 3) (y = 4))")
        thing := check-type state.thing Generic
        assert (== (thing 3) 103)
        corners := check-type state.corners List
        assert (== corners.0 corners.1)
    )maindo");
}

TEST_CASE("Pickle restores environments, their parents, and their functions")
{
    pickle(R"maindo(
        outer := (make-environment)
        environment-define outer "base" 40
        eval "fun double { * base 2 }" outer
        restored := check-type (pickle.from-bytes (pickle.to-bytes outer)) Environment
        assert (== (eval "(double)" restored) 80)
        environment-define restored "base" 1
        assert (== (eval "(double)" restored) 2)
        assert (== (eval "(double)" outer) 80)
    )maindo");
}

TEST_CASE("Pickle round-trips environments with parents through the C++ API")
{
    const auto parent = std::make_shared<Environment>();
    parent->define_local(Symbol{"base"}, Int{40});
    const auto child = std::make_shared<Environment>(parent);
    child->define_local(Symbol{"own"}, Int{2});
    child->define_local(Symbol{"self"}, Object{child});
    const auto copy = round_trip(Object{child});
    const auto *environment = copy.get_if<std::shared_ptr<Environment>>();
    REQUIRE(environment);
    REQUIRE(*environment);
    CHECK(*environment != child);
    CHECK((*environment)->find(Symbol{"base"}) == Object{Int{40}});
    CHECK((*environment)->find(Symbol{"own"}) == Object{Int{2}});
    CHECK((*environment)->find(Symbol{"self"}) == copy);
}

TEST_CASE("Pickle round-trips reference kinds through the C++ API")
{
    const auto cell = std::make_shared<SharedCell>(Int{3});
    const auto copy = round_trip(Object{Record{{{Symbol{"shared"}, Object{SharedRef{cell}}},
                                                {Symbol{"weak"}, Object{WeakRef{cell}}},
                                                {Symbol{"empty"}, Object{SharedRef{}}},
                                                {Symbol{"dead"}, Object{WeakRef{}}}}}});
    const auto &values = maindo::as<Record>(copy).values;
    const auto *shared = values.at(Object{Symbol{"shared"}}).get_if<SharedRef>();
    const auto *weak = values.at(Object{Symbol{"weak"}}).get_if<WeakRef>();
    REQUIRE(shared);
    REQUIRE(weak);
    CHECK(weak->value.lock() == shared->value);
    shared->value->store(Int{9});
    CHECK(weak->value.lock()->read() == Object{Int{9}});
    CHECK(!values.at(Object{Symbol{"empty"}}).get_if<SharedRef>()->value);
    CHECK(values.at(Object{Symbol{"dead"}}).get_if<WeakRef>()->value.expired());

    const auto empty_unique = round_trip(Object{UniqueRef{nullptr}});
    REQUIRE(empty_unique.get_if<UniqueRef>());
    CHECK(!empty_unique.get_if<UniqueRef>()->value);
    const auto unique = round_trip(Object{UniqueRef{std::make_unique<Object>(Int{7})}});
    REQUIRE(unique.get_if<UniqueRef>());
    CHECK(*unique.get_if<UniqueRef>()->value == Object{Int{7}});
}

TEST_CASE("Pickle round-trips scalar extremes through the C++ API")
{
    const auto check = [](const Object &value) { CHECK(round_trip(value) == value); };
    check(Object{Int{INT64_MIN}});
    check(Object{Int{INT64_MAX}});
    check(Object{Int{-1}});
    CHECK(std::isnan(maindo::as<Real>(round_trip(Object{Real{NAN}})).value));
    CHECK(maindo::as<Real>(round_trip(Object{Real{INFINITY}})).value == INFINITY);
    CHECK(std::signbit(maindo::as<Real>(round_trip(Object{Real{-0.0}})).value));
    check(Object{Char{U'\0'}});
    check(Object{Char{0x10FFFF}});
    check(Object{String{std::string("a\0b\0", 4)}});
    check(Object{String{""}});
    check(Object{Symbol{"not an identifier!"}});
    check(Object{Symbol{""}});
    check(Object{Boolean{true}});
    check(Object{Nothing{}});
    check(Object{Type{"Function", {{"Int", {}}, {"Union", {{"String", {}}, {"Nothing", {}}}}}}});
    check(Object{Apply{"=", {Object{Symbol{"a"}}, Object{Nothing{}}}}});
    Node annotated{Node::Type::List, {}, {{Node::Type::Symbol, "f", {}}, {Node::Type::Number, "1", {}}}};
    annotated.annotation = std::make_shared<const Type>(Type{"Int", {}});
    annotated.offset = 1234;
    const auto copy = round_trip(Object{annotated});
    CHECK(copy == Object{annotated});
    CHECK(maindo::as<Node>(copy).offset == 1234);
    CHECK(*maindo::as<Node>(copy).annotation == *annotated.annotation);
    Object failed{Int{5}};
    failed.diagnostics = std::make_shared<ErrorDetails>(ErrorDetails{"message", "trace"});
    const auto diagnosed = round_trip(failed);
    REQUIRE(diagnosed.diagnostics);
    CHECK(diagnosed.diagnostics->message == "message");
    CHECK(diagnosed.diagnostics->trace == "trace");
}

TEST_CASE("Pickle rejects corrupt and foreign documents without crashing")
{
    CHECK_THROWS_WITH(maindo::persist::decode("not a pickle document at all........", {}),
                      doctest::Contains("not a pickle document"));
    List items;
    for (int index = 0; index < 40; ++index) items.items.emplace_back(Int{index});
    items.items.emplace_back(String{"two"});
    const auto encoded = maindo::persist::encode(Object{List{{Object{items}, Object{List{{Boolean{true}}}}}}}, {});
    for (std::size_t cut = 0; cut < encoded.size(); ++cut)
        CHECK_THROWS(maindo::persist::decode(encoded.substr(0, cut), {}));
    for (std::size_t at = 0; at < encoded.size(); ++at)
    {
        auto damaged = encoded;
        damaged[at] = static_cast<char>(damaged[at] ^ 0x5a);
        CHECK_THROWS(maindo::persist::decode(damaged, {}));
    }
    // With the checksum repaired, damage reaches the parser, which must
    // reject it or decode something, never read out of bounds.
    for (std::size_t at = 6; at + 20 < encoded.size(); ++at)
        for (const unsigned char flip : {0x01, 0x80, 0xff})
        {
            auto damaged = encoded;
            damaged[at] = static_cast<char>(damaged[at] ^ flip);
            fix_crc(damaged);
            try
            {
                (void)maindo::persist::decode(damaged, {});
            }
            catch (const std::exception &)
            {
            }
        }
    auto bad_tag = encoded;
    bad_tag[6] = static_cast<char>(0xfe);
    fix_crc(bad_tag);
    CHECK_THROWS_WITH(maindo::persist::decode(bad_tag, {}), doctest::Contains("bad tag"));
}

TEST_CASE("Pickle stores large buffers as sections and queries them alone")
{
    Document document;
    pickle(R"maindo(
        numbers := []
        words := []
        index := 0
        while (< index 400) {
            numbers @= append (move numbers) index
            words @= append (move words) (to-text index)
            index += 1
        }
        blob := "seed"
        fill := 0
        while (< fill 7) {
            blob @= concat-text [blob blob]
            fill += 1
        }
        assert (pickle.save (record [numbers = numbers, words = words, text = blob]) )maindo" +
           document.text() + R"maindo()
        handle := pickle.open )maindo" + document.text() + R"maindo(
        sections := check-type (pickle.describe handle).sections List
        int-run := 0
        string-run := 0
        position := 0
        while (< position (length sections)) {
            section := check-type sections.(position) Record
            when (== section.kind (symbol "run")) {
                when (== section.dtype (symbol "int")) {
                    int-run @= check-type section.id Int
                    assert (== section.min 0)
                    assert (== section.max 399)
                }
                when (== section.dtype (symbol "string")) { string-run @= check-type section.id Int }
            }
            position += 1
        }
        assert (== (pickle.slice handle int-run 10 5) [10 11 12 13 14])
        assert (== (pickle.slice handle string-run 2 3) ["2" "3" "4"])
        assert (== (pickle.slice handle string-run 1000 5) [])
        full := check-type (pickle.fetch handle 1) Record
        assert (== (length (check-type full.numbers List)) 400)
        assert (== (length (check-type full.text String)) 512)
        assert (pickle.close handle)
        assert (== (pickle.close handle) false)
    )maindo");
    std::ifstream input{document.path, std::ios::binary};
    const std::string bytes{std::istreambuf_iterator<char>(input), {}};
    CHECK(bytes.starts_with("MDP2"));
}
