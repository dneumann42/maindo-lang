#include "envs.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>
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
    auto parent = std::make_shared<Environment>(init_environment());
    (*parent)[Symbol{"x"}] = Number{1};
    auto child = init_environment(parent);
    CHECK(child[Symbol{"x"}] == Object{Number{1}});
    child[Symbol{"x"}] = Number{2};
    CHECK((*parent)[Symbol{"x"}] == Object{Number{2}});

    child.env[Symbol{"x"}] = Number{3};
    const auto &scope = child;
    CHECK(scope[Symbol{"x"}] == Object{Number{3}});
    CHECK((*parent)[Symbol{"x"}] == Object{Number{2}});

    CHECK(scope.find(Symbol{"missing"}) == nullptr);
    CHECK_THROWS_AS(scope[Symbol{"missing"}], std::out_of_range);
    CHECK(child[Symbol{"missing"}] == Object{Nothing{}});
    CHECK(parent->find(Symbol{"missing"}) == nullptr);
}

TEST_CASE("Environment handle keys keep their identity as bindings change")
{
    auto scope = std::make_shared<Environment>(init_environment());
    const std::unordered_map<Object, Object> values{{scope, Boolean{true}}};

    (*scope)[Symbol{"x"}] = Number{1};
    CHECK(values.at(scope) == Object{Boolean{true}});
    CHECK(values.count(std::make_shared<Environment>(*scope)) == 0);
}
