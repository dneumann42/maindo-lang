#include "envs.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>
#include <future>
#include <limits>

TEST_CASE("Serialization preserves module records")
{
    const Object module = Record{{{Symbol{"answer"}, Int{42}}}, true};
    std::stringstream serialized;
    maindo::encode(serialized, module);
    const auto restored = maindo::decode(serialized);
    CHECK(restored == module);
    CHECK(maindo::as<Record>(restored).namespace_record);

    std::istringstream ordinary("r 0 ");
    const auto legacy = maindo::decode(ordinary);
    CHECK_FALSE(maindo::as<Record>(legacy).namespace_record);
}

TEST_CASE("Object keys preserve their type and value")
{
    std::unordered_map<Object, Object> values{
        {Nothing{}, Number{1}},
        {Number{0}, Number{2}},
        {Boolean{false}, Number{3}},
        {Symbol{"x"}, Number{4}},
        {Apply{"x", {Number{1}}}, Number{5}},
        {Type{"x", {Type{"child", {}}}}, Number{6}},
        {List{{Number{1}, Symbol{"x"}}}, Number{7}},
    };

    CHECK(values.size() == 7);
    CHECK(values.at(Number{-0.0}) == Object{Number{2}});
    CHECK(values.at(Boolean{false}) == Object{Number{3}});
    CHECK(values.count(Symbol{"y"}) == 0);
    CHECK(values.count(Apply{"x", {Number{2}}}) == 0);
    CHECK(values.count(Type{"x", {}}) == 0);
    CHECK(values.count(List{{Symbol{"x"}, Number{1}}}) == 0);

    const double nan = std::numeric_limits<double>::quiet_NaN();
    values[Number{nan}] = Boolean{true};
    CHECK(values.at(Number{-nan}) == Object{Boolean{true}});
}

TEST_CASE("Equal record keys hash independently of insertion order")
{
    Record first;
    first.values[Symbol{"a"}] = List{{Number{1}}};
    first.values[Symbol{"b"}] = Boolean{true};

    Record second;
    second.values[Symbol{"b"}] = Boolean{true};
    second.values[Symbol{"a"}] = List{{Number{1}}};

    const std::unordered_map<Object, Object> values{{first, Symbol{"found"}}};
    CHECK(values.at(second) == Object{Symbol{"found"}});
    second.values[Symbol{"a"}] = List{{Number{2}}};
    CHECK(values.count(second) == 0);
}

TEST_CASE("Environment resolves the nearest binding and inserts missing keys locally")
{
    auto parent = std::make_shared<Environment>();
    parent->assign(Symbol{"x"}, Number{1});
    Environment child(parent);
    CHECK(child.find(Symbol{"x"}) == Object{Number{1}});
    child.assign(Symbol{"x"}, Number{2});
    CHECK(parent->find(Symbol{"x"}) == Object{Number{2}});

    child.define_local(Symbol{"x"}, Number{3});
    CHECK(child.find(Symbol{"x"}) == Object{Number{3}});
    CHECK(parent->find(Symbol{"x"}) == Object{Number{2}});

    CHECK_FALSE(child.find(Symbol{"missing"}));
    child.assign(Symbol{"missing"}, Nothing{});
    CHECK(child.find(Symbol{"missing"}) == Object{Nothing{}});
    CHECK_FALSE(parent->find(Symbol{"missing"}));
}

TEST_CASE("Environment handle keys keep their identity as bindings change")
{
    auto scope = std::make_shared<Environment>();
    const std::unordered_map<Object, Object> values{{scope, Boolean{true}}};

    scope->assign(Symbol{"x"}, Number{1});
    CHECK(values.at(scope) == Object{Boolean{true}});
    CHECK(values.count(std::make_shared<Environment>(*scope)) == 0);
}

TEST_CASE("Environment serializes concurrent binding writes and iteration")
{
    Environment scope;
    auto write = std::async(std::launch::async, [&] {
        for (int i = 0; i < 512; ++i)
            scope.assign(Int{i}, Int{i});
    });
    for (int i = 0; i < 32; ++i)
        scope.visit_local([](const Object &key, const Object &value) { CHECK(key == value); });
    write.get();
    CHECK(scope.find(Int{511}) == Object{Int{511}});
}
