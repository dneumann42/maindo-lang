#include "diagnostics.hpp"
#include "jit/jit.hpp"
#include "primitives.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>

TEST_CASE("Typed method lambdas keep annotations on optional bindings")
{
    const auto lambda = maindo::eval(std::string_view("typed-method-lambda ['example '(value = 42) 'Int '{ value }]"));
    const auto &parameter = maindo::as<Node>(lambda).children.at(1);
    const auto &binding = parameter_binding(parameter);
    REQUIRE(binding.annotation);
    CHECK(*binding.annotation == Type{"Int", {}});
}

TEST_CASE("Syntax reflection reports kinds and types")
{
    const auto source = R"maindo(
assert (== (syntax-kind 'x) "symbol")
assert (== (syntax-kind '(List Int)) "type")
assert (== (syntax-kind '(x = 1)) "pair")
assert (== (syntax-kind '(f x)) "list")
assert (== (syntax-kind '"text") "string")
assert (== (syntax-type '(List Int)) (List Int))
assert (== (syntax-type 'x) nothing)
assert (== (make-type "List" [Int]) (List Int))
assert (== (syntax-type (syntax-annotate '(x = 1) Int).1) Int)
42
)maindo";
    CHECK(maindo::eval(std::string_view(source)) == Object{Number{42}});
}

TEST_CASE("Casts check compatibility and preserve numeric values")
{
    const auto source = R"maindo(
fun narrow value Number -> Int { as value Int }
target := (List Number)
assert (== (class-name (class-of (as 42 Number))) "Number")
assert (== (narrow 42) 42)
assert (== (narrow 42.0) 42)
assert (is (as 42 Real) Real)
assert (== (as [42] target) [42])
assert (== (unsafe-as "42" Number) 42)
assert (is (unsafe-as "0.5" Number) Real)
assert (== (unsafe-as "42.0" Int) 42)
42
)maindo";
    CHECK(maindo::eval(std::string_view(source)) == Object{Int{42}});
    CHECK_THROWS_WITH(maindo::compile_source(R"(as "42" Number)", "<cast test>"),
                      doctest::Contains("as: cannot safely cast String to Number"));
    CHECK_THROWS_WITH(maindo::builtin("as", {Real{1.5}, Type{"Int", {}}}),
                      "as: cannot cast Real to Int");
    CHECK_THROWS_WITH(maindo::builtin("as", {Real{0x1p63}, Type{"Int", {}}}),
                      "as: cannot cast Real to Int");
    CHECK_THROWS_WITH(maindo::builtin("as", {Int{9007199254740993}, Type{"Real", {}}}),
                      "as: cannot cast Int to Real");
    CHECK_THROWS_WITH(maindo::builtin("unsafe-as", {String{"42x"}, Type{"Number", {}}}),
                      "unsafe-as: cannot cast NativeString to Number");
}

TEST_CASE("Every fixed-arity intrinsic reports the expected argument count")
{
    for (const auto &primitive : maindo::primitives())
    {
        const auto name = primitive.name;
        const auto arity = primitive.arity;
        CAPTURE(name);
        if (arity < 0)
        {
            // ffi-call is variadic only as syntax: the lowering replaces it
            // with a direct foreign call, and a dynamic use must report.
            if (name == "ffi-call")
            {
                CHECK_THROWS_WITH(maindo::builtin(name, {}), doctest::Contains("literal"));
                continue;
            }
            CHECK(maindo::builtin(name, {}) == Object{List{}});
            CHECK(maindo::builtin(name, {Number{1}, Number{2}}) == Object{List{{Number{1}, Number{2}}}});
            continue;
        }

        const auto expected = "wrong argument count for " + std::string(name);
        const auto wrong_count = arity == 0 ? 1u : 0u;
        CHECK_THROWS_WITH(maindo::builtin(name, std::vector<Object>(wrong_count)), expected.c_str());
        const auto source = '(' + std::string(name) + (wrong_count ? " 1)" : ")");
        if (name == "." || name == "[]")
        {
            const Node form{Node::Type::List, {}, {{Node::Type::Symbol, std::string(name), {}}}};
            CHECK_THROWS_WITH(maindo::compile_ir(form), expected.c_str());
        }
        else if (name == "declare-class")
            CHECK_THROWS_WITH(maindo::compile_source(source, "<arity test>"),
                              "class and type declarations belong at file scope");
        else if (!reference_type_name(name).empty())
            CHECK_THROWS_WITH(maindo::compile_source("(" + std::string(name) + " 1 2)", "<arity test>"),
                              expected.c_str());
        else CHECK_THROWS_WITH(maindo::compile_source(source, "<arity test>"), expected.c_str());
    }
    CHECK_THROWS_WITH(maindo::builtin("unknown", {}), "unknown primitive: unknown");
}

TEST_CASE("Intrinsic domain errors identify the offending operation or type")
{
    struct Case
    {
        std::string_view name;
        std::vector<Object> args;
        const char *message;
    };
    const Case cases[]{
        {"to-text", {Callable{}}, "value cannot be printed as Maindo source"},
        {"to-source", {Callable{}}, "value cannot be printed as Maindo source"},
        {"native-characters", {Number{2}}, "expected string, got number"},
        {"concat-text", {List{{String{"text"}, Number{2}}}}, "expected string, got number"},
        {"write", {Number{2}}, "expected string, got number"},
        {"read-input-line", {Number{2}}, "expected string, got number"},
        {"symbol", {Number{2}}, "expected string, got number"},
        {"number", {Number{2}}, "expected string, got number"},
        {"byte", {Number{256}}, "byte expects an integer from 0 to 255"},
        {"fail", {Number{2}}, "expected string, got number"},
        {"&!", {Number{2}}, "expected shared reference, got number"},
        {"lock", {Number{2}}, "expected weak reference, got number"},
        {"length", {Number{2}}, "length expects a string, list, or syntax, got number"},
        {"length", {Record{}}, "length expects a string, list, or syntax, got record"},
        {"append", {Number{2}, Number{3}}, "append expects a list"},
        {"record", {Number{2}}, "expected list, got number"},
        {"record", {List{{Apply{"=", {Number{2}}}}}}, "record entry must be a pair"},
        {".", {Record{}, Symbol{"missing"}}, "record key not found"},
        {"[]", {List{}, Number{0}}, "list index 0 out of range (size 0)"},
        {"[]", {List{}, Number{-1}}, "invalid index: expected a non-negative integer"},
        {"[]", {Apply{"=", {Number{1}, Number{2}}}, Number{2}}, "tuple index 2 out of range (size 2)"},
        {"[]", {Node{}, Number{0}}, "syntax index 0 out of range (size 0)"},
        {"file-stream-operations", {String{"unused"}, String{"invalid"}}, "file stream mode must be r, w, or a"},
        {"string-stream-operations", {Number{2}}, "expected string, got number"},
        {"number-add", {String{"text"}, Number{2}}, "expected number, got string"},
        {"number-subtract", {String{"text"}, Number{2}}, "expected number, got string"},
        {"number-multiply", {String{"text"}, Number{2}}, "expected number, got string"},
        {"number-divide", {String{"text"}, Number{2}}, "expected number, got string"},
        {"<", {String{"text"}, Number{2}}, "expected number, got string"},
    };
    for (const auto &example : cases)
    {
        CAPTURE(example.name);
        CHECK_THROWS_WITH(maindo::builtin(example.name, example.args), example.message);
    }
    CHECK(maindo::builtin("number", {String{"invalid"}}) == Object{Nothing{}});
    CHECK(maindo::builtin("error-details", {Number{2}}) == Object{Nothing{}});
    CHECK_THROWS_WITH(maindo::builtin("argv", {}),
                      "program arguments require an active program");
}

TEST_CASE("Compiler intrinsics reject malformed forms with a source location")
{
    for (const std::string_view name : {"quote", "read", "eval", "$bind", "$set-field", "return", "$if", "$while",
                                       "catch-raised", "move", "read-ref", "@",
                                       "write-ref", "$set", "$rebind"})
    {
        CAPTURE(name);
        const Node form{Node::Type::List, {}, {{Node::Type::Symbol, std::string(name), {}}}};
        try
        {
            maindo::compile_ir(form);
            FAIL("expected an arity diagnostic");
        }
        catch (const maindo::Diagnostic &error)
        {
            CHECK(std::string_view(error.what()) == "wrong argument count for " + std::string(name));
            CHECK(error.details.find("<generated>:1:1") != std::string::npos);
        }
    }
    CHECK_THROWS_WITH(maindo::compile_source("(lambda)", "<intrinsic test>"), "missing procedure body");
    // := is a Base command that splices $bind, so it reports a command arity error.
    const Node binding{Node::Type::List, {}, {{Node::Type::Symbol, ":=", {}}}};
    CHECK_THROWS_WITH(maindo::compile_ir(binding), "wrong argument count for command :=");
}

TEST_CASE("Structs dispatch generics through typed and registered methods")
{
    CHECK(maindo::eval(R"(
        combine := +
        generic measure Object -> Object
        measure-value := lambda g Generic receiver { g receiver }
        class Measurable [amount Number]
        struct Quantity amount Number
        method measure self Measurable { self.amount }
        register-method (value-class (Quantity 0)) combine (lambda self Quantity other Number {
            + (check-type (measure-value measure self) Number) other
        })
        value := Quantity 40
        unless (is value Record) { fail "expected a struct" }
        assert (== (value-class value) (class-of value))
        assert (== (class-name (class-capabilities (class-of 1)).0) "Number")
        assert (== (class-name (value-class (&+ 0))) "shared-reference")
        assert (== (class-name (value-class (&^ 0))) "unique-reference")
        assert (== (class-name (value-class (&! nothing))) "weak-reference")
        assert (supports value measure)
        assert (supports value +)
        assert (not (supports 1 measure))
        ; Methods a class carries dispatch through the generic as a value.
        send := lambda g Generic receiver argument { g receiver argument }
        assert (== (measure-value measure value) 40)
        assert (== (send + value 2) 42)
        assert (== (send combine value 2) 42)
        assert (== value.(symbol "amount") 40)
        assert (== value (Quantity 40))
        + 20 22
    )") == Object{Number{42}});
}

TEST_CASE("Evaluated programs share an optional environment")
{
    CHECK(maindo::eval(R"(
        environment := (make-environment)
        environment-define environment "base" 40
        assert (== (eval "+ base 2" environment) 42)
        assert (== (environment-names environment) [(symbol "base")])
        environment-define environment "base" 41
        assert (== (eval "+ base 1" environment) 42)
    )") == Object{Nothing{}});

    CHECK(maindo::eval(R"(
        environment := (make-environment)
        ; Definitions made inside evaluated code land in the environment.
        eval "counter := 40" environment
        assert (== (eval "+ counter 2" environment) 42)
        ; Assignments to imported names update the environment too.
        eval "counter @= + counter 1" environment
        assert (== (eval "counter" environment) 41)
        assert (== (environment-names environment) [(symbol "counter")])
    )") == Object{Nothing{}});

    CHECK(maindo::eval(R"(
        environment := (make-environment)
        environment-define environment "value" 40
        ; Local names shadow environment entries.
        shadow := lambda {
            value := 22
            eval "value" environment
        }
        assert (== (shadow) 22)
        ; New top-level definitions of evaluated code land in the
        ; environment, even when eval runs inside a closure.
        bump := lambda x {
            eval "sparkle := + x 1" environment
            eval "sparkle" environment
        }
        assert (== (bump 1) 2)
        assert (== (eval "sparkle" environment) 2)
    )") == Object{Nothing{}});

    CHECK_THROWS_WITH(maindo::eval(R"(
        eval "1" 5
    )"), "eval environment must be an environment");
    CHECK_THROWS_WITH(maindo::eval(R"(
        environment-define (make-environment) 5 1
    )"), "environment-define expects (Environment (| Symbol String) Object), got (Environment Int Int)");
}

TEST_CASE("Rendered lambda values can be evaluated again")
{
    CHECK(maindo::eval(R"(
        original := record [action = (lambda (value Number = 40) -> Number { + value 2 })]
        restored := eval (tostring original)
        unless (is restored Record) { fail "expected a record" }
        defaulted := check-type restored.action Callable
        assert (== (defaulted) 42)
        action := check-type restored.action (Number -> Number)
        assert (== (action 1) 3)

        make-action := lambda amount Number { lambda value { + value amount } }
        captured := make-action 40
        amount := 1
        restored-action := check-type (eval (to-source captured)) (Number -> Object)
        assert (== (restored-action 2) 42)
        assert (== amount 1)
    )") == Object{Nothing{}});
}

TEST_CASE("String operations count and index UTF-8 scalars")
{
    using maindo::builtin;
    const String text{"Aé界🙂e\u0301"};
    CHECK(builtin("length", {text}) == Object{Int{6}});
    CHECK(builtin("[]", {text, Int{1}}) == Object{Char{U'é'}});
    CHECK(builtin("[]", {text, Int{2}}) == Object{Char{U'界'}});
    CHECK(builtin("[]", {text, Int{3}}) == Object{Char{U'🙂'}});
    CHECK(builtin("[]", {text, Int{5}}) == Object{Char{U'\u0301'}});
    CHECK_THROWS_WITH(builtin("[]", {text, Int{6}}), "string index 6 out of range (size 6)");
    CHECK(builtin("native-characters", {text}) ==
          Object{List{{Char{U'A'}, Char{U'é'}, Char{U'界'}, Char{U'🙂'}, Char{U'e'}, Char{U'\u0301'}}}});
    CHECK(builtin("concat-text", {List{{String{"界"}, Char{U'🙂'}, String{"\xff"}}}}) == Object{String{"界🙂\xff"}});

    const String malformed{"\xed\xa0\x80"};
    CHECK(builtin("length", {malformed}) == Object{Int{3}});
    CHECK(builtin("[]", {malformed, Int{0}}) == Object{Char{U'\ufffd'}});
    CHECK(builtin("native-characters", {malformed}) ==
          Object{List{{Char{U'\ufffd'}, Char{U'\ufffd'}, Char{U'\ufffd'}}}});
    CHECK_THROWS_WITH(builtin("char", {malformed}),
                      "char expects a string containing one Unicode scalar value");
    CHECK_THROWS_WITH(builtin("char", {Int{0xd800}}), "char expects a Unicode scalar value");
    CHECK_THROWS_WITH(builtin("char", {Int{0x110000}}), "char expects a Unicode scalar value");
}

TEST_CASE("Char literals survive source rendering and compiled evaluation")
{
    auto value = maindo::eval(Read(R"maindo(
fun first text String -> Char {
    text.0
}
rune := first "🙂"
assert (is rune Char)
assert (== rune (char "🙂"))
assert (== rune (char 128578))
assert (== rune (char "🙂"))
assert (== (codepoint rune) 128578)
assert (== (tostring rune) "🙂")
assert (== (tostring [rune]) "[(char \"🙂\")]")
assert (== (eval (to-source rune)) rune)
assert (== (eval '(char "\0")) (char 0))
assert (== (record [((char "🙂") = 7)]).(char 128578) 7)
assert (== (into-list (items "é界")) [(char "é") (char "界")])
assert (== "rune: \(rune)" "rune: 🙂")
rune
)maindo"));
    CHECK(value == Object{Char{U'🙂'}});
    CHECK_THROWS(maindo::eval(Read(R"((char "ab"))")));
    CHECK_THROWS_WITH(Read(R"(#"a")"), "1:1: a Char is written (char \"a\")");
}

TEST_CASE("String membership uses characters and size and lists reflect their elements")
{
    CHECK(maindo::eval(R"maindo(
        struct Glyphs glyphs (List Char)
        method characters self Glyphs { self.glyphs }
        method size self Glyphs { length self.glyphs }
        struct CharactersOnly contents (List Char)
        method characters self CharactersOnly { self.contents }

        class Label String
        fun decorate value Label { concat-text [value "!"] }
        fun first value String -> Char { value.0 }
        glyphs := Glyphs [(char "é")]
        assert (is glyphs String)
        assert (not (is (CharactersOnly [(char "é")]) String))
        assert (== (decorate glyphs) "é!")
        assert (== (tostring glyphs) "é")
        assert (== (first glyphs) (char "é"))
        assert (== (first "é") (char "é"))
        assert (== (class-name (class-of glyphs)) "Glyphs")
        assert (== (class-name (class-of "s")) "String")
        assert (== (class-name (class-of [1 "2" 3])) "(List (| Int String))")
        assert (== (class-of [1 "2"]) (class-of ["2" 1 1]))
        assert (== (class-name (class-of [1 2])) "(List Int)")
        assert (== (class-name (class-of [[1 "2"]])) "(List (List (| Int String)))")
        assert (== (class-name (class-of [])) "(List Never)")
        xs := [1 "2" 3]
        fun x { ^ 2 }
        i := (x)
        assert (== (class-name (class-of i)) "Int")
        assert (== (class-name (class-of xs.(- i 1))) "(| Int String)")
        counter := &+ 0
        fun change-counter -> Int {
            counter @= 1
            42
        }
        assert (== (class-name (class-of (change-counter))) "Int")
        assert (== (@ counter) 0)
        assert (== (class-name (class-of (fail "operand ran"))) "Never")
        true
    )maindo") == Object{Boolean{true}});
}
