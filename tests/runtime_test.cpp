#include "eval_internal.hpp"
#include "evaluator.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>
#include <barrier>
#include <future>
#include <thread>

TEST_CASE("A closure runs on another thread while its program state lives")
{
    maindo::ProgramScope scope;
    const auto add1 = maindo::eval(std::string_view("fun add1 x { + x 1 }\nadd1"));
    Object result;
    std::thread([&] { result = maindo::invoke(add1, {Object{Number{41}}}); }).join();
    CHECK(result == Object{Number{42}});
    CHECK(maindo::invoke(add1, {Object{Number{1}}}) == Object{Number{2}});
}

TEST_CASE("A closure called after its program ended raises an error")
{
    const auto add1 = maindo::eval(std::string_view("fun add1 x { + x 1 }\nadd1"));
    CHECK_THROWS_WITH(maindo::invoke(add1, {Object{Number{41}}}),
                      "function called after its program ended");
}

TEST_CASE("Field assignment rejects a unique reference like record construction")
{
    CHECK_THROWS_WITH(maindo::eval(Read("u := &^ 1\nr := record [a = 0]\nr.a @= move u")),
                      "unique reference must be moved");
    CHECK_THROWS_WITH(maindo::eval(Read("u := &^ 1\nr := record [a = [0]]\nr.a @= [(move u)]")),
                      "unique reference must be moved");
    CHECK(maindo::eval(Read("r := record [a = 0, b = (record [c = 1])]\nr.b.c @= 42\nr.b.c")) ==
          Object{Number{42}});
}

TEST_CASE("An eval environment rejects rebinding a name to a unique reference")
{
    CHECK_THROWS(maindo::eval(Read(R"maindo(
scope := (make-environment)
eval "x := 1" scope
eval "x @= &^ 5" scope
)maindo")));
}

TEST_CASE("Rest parameters bind fixed arguments by the regular rule")
{
    CHECK(maindo::eval(Read("fun g a b rest... { [a b rest] }\ng 1 2 3 4")) ==
          Object{List{{Number{1}, Number{2}, List{{Number{3}, Number{4}}}}}});
    CHECK(maindo::eval(Read("fun g a b rest... { [a b rest] }\ng 1 (b = 2)")) ==
          Object{List{{Number{1}, Number{2}, List{}}}});
    CHECK_THROWS_WITH(maindo::eval(Read("fun g a b rest... { [a b rest] }\ng 2 (a = 1)")),
                      "duplicate argument a");
    CHECK_THROWS_WITH(maindo::eval(Read("fun f a b { [a b] }\nf 2 (a = 1)")),
                      "duplicate argument a");
}

TEST_CASE("Concurrent C++ calls serialize updates to a program's globals")
{
    maindo::ProgramScope scope;
    const auto step = maindo::eval(std::string_view(R"maindo(
counter := &+ 0
fun step {
    counter @= (+ (@ counter) 1)
    @ counter
}
step
)maindo"));
    std::barrier start(4);
    std::vector<std::future<void>> workers;
    for (int i = 0; i < 4; ++i)
        workers.push_back(std::async(std::launch::async, [&] {
            start.arrive_and_wait();
            for (int j = 0; j < 100; ++j) maindo::invoke(step, {});
        }));
    for (auto &worker : workers) worker.get();
    CHECK(maindo::invoke(step, {}) == Object{Int{401}});
}

TEST_CASE("Concurrent compilers isolate command globals")
{
    constexpr std::string_view source = "command answer { ^ 42 }\n(answer)";
    const auto ir = maindo::compile_source("&+ 40", "<command cache test>");
    std::barrier start(4);
    std::vector<std::future<std::pair<Object, Object>>> workers;
    for (int i = 0; i < 4; ++i)
        workers.push_back(std::async(std::launch::async, [&, i] {
            start.arrive_and_wait();
            auto result = maindo::eval(source);
            maindo::ProgramScope scope;
            auto cell = maindo::load_commands("test.concurrent-command-state", [&] { return ir; });
            maindo::write_reference(cell, Int{i});
            return std::pair{std::move(result), std::move(cell)};
        }));
    std::vector<std::pair<Object, Object>> results;
    for (auto &worker : workers) results.push_back(worker.get());
    for (std::size_t i = 0; i < results.size(); ++i)
    {
        const auto &[value, cell] = results[i];
        CHECK(value == Object{Int{42}});
        CHECK(maindo::read_reference(cell) == Object{Int{static_cast<std::int64_t>(i)}});
    }
}

TEST_CASE("C++ callers can append to a shared cell from multiple threads")
{
    const Object cell = maindo::builtin("&+", {List{}});
    const auto initial = maindo::read_reference(cell);
    std::barrier start(4);
    std::vector<std::future<void>> workers;
    for (int i = 0; i < 4; ++i)
        workers.push_back(std::async(std::launch::async, [&, i] {
            start.arrive_and_wait();
            for (int j = 0; j < 100; ++j)
                maindo::builtin("$append-list-ref", {cell, Int{100 * i + j}});
        }));
    for (auto &worker : workers) worker.get();
    const auto result = maindo::read_reference(cell);
    auto entries = maindo::as<List>(result).items;
    std::ranges::sort(entries, {}, maindo::as_real);
    REQUIRE(entries.size() == 400);
    for (std::size_t i = 0; i < entries.size(); ++i)
        CHECK(entries[i] == Object{Int{static_cast<std::int64_t>(i)}});
    CHECK(maindo::as<List>(initial).items.empty());
}
