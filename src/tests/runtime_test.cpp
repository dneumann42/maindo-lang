#include "eval_internal.hpp"
#include "jit/jit.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>
#include <barrier>
#include <future>
#include <thread>

TEST_CASE("A closure runs on another thread while its program state lives")
{
    owl::ProgramScope scope;
    const auto add1 = owl::eval(std::string_view("fun add1 x { + x 1 }\nadd1"));
    Object result;
    std::thread([&] { result = owl::invoke(add1, {Object{Number{41}}}); }).join();
    CHECK(result == Object{Number{42}});
    CHECK(owl::invoke(add1, {Object{Number{1}}}) == Object{Number{2}});
}

TEST_CASE("A closure called after its program ended raises an error")
{
    const auto add1 = owl::eval(std::string_view("fun add1 x { + x 1 }\nadd1"));
    CHECK_THROWS_WITH(owl::invoke(add1, {Object{Number{41}}}),
                      "function called after its program ended");
}

TEST_CASE("Field assignment rejects a unique reference like record construction")
{
    CHECK_THROWS_WITH(owl::eval(Read("u := &^ 1\nr := record [a = 0]\nr.a @= move u")),
                      "unique reference must be moved");
    CHECK_THROWS_WITH(owl::eval(Read("u := &^ 1\nr := record [a = [0]]\nr.a @= [(move u)]")),
                      "unique reference must be moved");
    CHECK(owl::eval(Read("r := record [a = 0, b = (record [c = 1])]\nr.b.c @= 42\nr.b.c")) ==
          Object{Number{42}});
}

TEST_CASE("An eval environment rejects rebinding a name to a unique reference")
{
    CHECK_THROWS(owl::eval(Read(R"owl(
scope := (make-environment)
eval "x := 1" scope
eval "x @= &^ 5" scope
)owl")));
}

TEST_CASE("Rest parameters bind fixed arguments by the regular rule")
{
    CHECK(owl::eval(Read("fun g a b rest... { [a b rest] }\ng 1 2 3 4")) ==
          Object{List{{Number{1}, Number{2}, List{{Number{3}, Number{4}}}}}});
    CHECK(owl::eval(Read("fun g a b rest... { [a b rest] }\ng 1 (b = 2)")) ==
          Object{List{{Number{1}, Number{2}, List{}}}});
    CHECK_THROWS_WITH(owl::eval(Read("fun g a b rest... { [a b rest] }\ng 2 (a = 1)")),
                      "duplicate argument a");
    CHECK_THROWS_WITH(owl::eval(Read("fun f a b { [a b] }\nf 2 (a = 1)")),
                      "duplicate argument a");
}

TEST_CASE("Concurrent C++ calls serialize updates to a program's globals")
{
    owl::ProgramScope scope;
    const auto step = owl::eval(std::string_view(R"owl(
counter := &+ 0
fun step {
    counter @= (+ (@ counter) 1)
    @ counter
}
step
)owl"));
    std::barrier start(4);
    std::vector<std::future<void>> workers;
    for (int i = 0; i < 4; ++i)
        workers.push_back(std::async(std::launch::async, [&] {
            start.arrive_and_wait();
            for (int j = 0; j < 100; ++j) owl::invoke(step, {});
        }));
    for (auto &worker : workers) worker.get();
    CHECK(owl::invoke(step, {}) == Object{Int{401}});
}

TEST_CASE("Concurrent compilers isolate command globals")
{
    constexpr std::string_view source = "command answer { ^ 42 }\n(answer)";
    const auto ir = owl::compile_source("&+ 40", "<command cache test>");
    std::barrier start(4);
    std::vector<std::future<std::pair<Object, Object>>> workers;
    for (int i = 0; i < 4; ++i)
        workers.push_back(std::async(std::launch::async, [&, i] {
            start.arrive_and_wait();
            auto result = owl::eval(source);
            owl::ProgramScope scope;
            auto cell = owl::load_commands("test.concurrent-command-state", [&] { return ir; });
            owl::write_reference(cell, Int{i});
            return std::pair{std::move(result), std::move(cell)};
        }));
    std::vector<std::pair<Object, Object>> results;
    for (auto &worker : workers) results.push_back(worker.get());
    for (std::size_t i = 0; i < results.size(); ++i)
    {
        const auto &[value, cell] = results[i];
        CHECK(value == Object{Int{42}});
        CHECK(owl::read_reference(cell) == Object{Int{static_cast<std::int64_t>(i)}});
    }
}

TEST_CASE("C++ callers can append to a shared cell from multiple threads")
{
    const Object cell = owl::builtin("&+", {List{}});
    const auto initial = owl::read_reference(cell);
    std::barrier start(4);
    std::vector<std::future<void>> workers;
    for (int i = 0; i < 4; ++i)
        workers.push_back(std::async(std::launch::async, [&, i] {
            start.arrive_and_wait();
            for (int j = 0; j < 100; ++j)
                owl::builtin("$append-list-ref", {cell, Int{100 * i + j}});
        }));
    for (auto &worker : workers) worker.get();
    const auto result = owl::read_reference(cell);
    auto entries = owl::as<List>(result).items;
    std::ranges::sort(entries, {}, owl::as_real);
    REQUIRE(entries.size() == 400);
    for (std::size_t i = 0; i < entries.size(); ++i)
        CHECK(entries[i] == Object{Int{static_cast<std::int64_t>(i)}});
    CHECK(owl::as<List>(initial).items.empty());
}
