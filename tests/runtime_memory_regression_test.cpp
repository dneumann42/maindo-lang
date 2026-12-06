#include "eval_internal.hpp"
#include "jit/jit.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>
#include <barrier>
#include <filesystem>
#include <future>

TEST_CASE("Shared cell writes preserve published snapshots")
{
    SharedCell cell{Int{1}};
    CHECK(cell.read() == Object{Int{1}});
    const auto first = cell.snapshot();
    cell.store(Int{2});
    const auto second = cell.snapshot();
    cell.store(Int{3});
    cell.store(Int{4});
    CHECK(*first == Object{Int{1}});
    CHECK(*second == Object{Int{2}});
    CHECK(cell.read() == Object{Int{4}});
}

TEST_CASE("A nested field write through a reference to its own record replaces the record")
{
    // The write frees the records on the field path while they are being updated.
    CHECK(maindo::eval(Read(R"(
        r := record [inner = (record [self = (as 0 Object), pad = [1 2 3]]), more = [4 5]]
        b := & r
        r.inner.self @= b
        r.inner.self @= 5
        r
    )")) == Object{Int{5}});
    CHECK(maindo::eval(Read(R"(
        r := record [self = (as 0 Object), pad = [1 2 3]]
        b := & r
        r.self @= b
        r.self @= 5
        r
    )")) == Object{Int{5}});
    // Through a borrowed binding, and replacing rather than writing through.
    CHECK(maindo::eval(Read(R"(
        r := record [inner = (record [self = (as 0 Object)])]
        b := & r
        r.inner.self @= b
        alias := & r
        alias.inner.self @= 7
        assert (== r 7)
        q := record [inner = (record [self = (as 0 Object)])]
        c := & q
        q.inner.self @= c
        $set-field q.inner.self 3
        q.inner.self
    )")) == Object{Int{3}});
}

TEST_CASE("Eval functions read and write environment bindings through stable slots")
{
    CHECK(maindo::eval(R"maindo(
        env := (make-environment)
        environment-define env "counter" 0
        eval "fun bump n {
          i := 0
          while (< i n) {
            counter @= + counter 1
            i @= + i 1
          }
          counter
        }" env
        assert (== (eval "bump 1000" env) 1000)
        ; A later environment-define stays visible to the same function.
        environment-define env "counter" 5
        assert (== (eval "bump 2" env) 7)
        assert (== (eval "counter" env) 7)
        eval "fun twice { + counter counter }" env
        eval "(twice)" env
    )maindo") == Object{Int{14}});
}

TEST_CASE("Closures and functions created by eval outlive many later evals")
{
    CHECK(maindo::eval(R"(
        f := check-type (eval "lambda x { + x 1000 }") (Number -> Object)
        env := (make-environment)
        eval "fun grow x { + x 1 }" env
        i := 0
        total := 0
        while (< i 12) {
          total @= + total (check-type (eval (concat-text ["(+ " (tostring i) " (length [1 2 3])) "])) Int)
          i @= + i 1
        }
        assert (== total 102)
        assert (== (f 1) 1001)
        assert (== (eval "grow 41" env) 42)
        (f 2)
    )") == Object{Int{1002}});
}

TEST_CASE("File streams do not leak into processes that exec starts")
{
    const auto path = std::filesystem::temp_directory_path() / "maindo-runtime-memory-fd-test.txt";
    const auto source = "out := open-file-stream \"" + path.string() + "\" \"w\"\n"
        "stream-write out \"text\"\n"
        "in := open-file-stream \"" + path.string() + "\" \"r\"\n"
        "exec-words [\"/bin/sh\" \"-c\" \"ls /proc/$$/fd | tr '\\\\n' ' '\"]";
    CHECK(maindo::eval(std::string_view(source)) == Object{String{"0 1 2 "}});
    std::filesystem::remove(path);
}

TEST_CASE("Generic call sites in shared images stay correct across threads")
{
    constexpr std::string_view source = R"maindo(
generic size Object -> Object
method size x Int -> Object { x }
method size x String -> Object { length x }
i := 0
total := 0
while (< i 2000) {
  total @= + total (size i)
  total @= + total (size "ab")
  when (== i 0) { total @= + total 1 }
  i @= + i 1
}
total
)maindo";
    std::barrier start(4);
    std::vector<std::future<Object>> workers;
    for (int i = 0; i < 4; ++i)
        workers.push_back(std::async(std::launch::async, [&] {
            start.arrive_and_wait();
            return maindo::eval(source);
        }));
    for (auto &worker : workers) CHECK(worker.get() == Object{Int{1999000 + 4000 + 1}});
}
