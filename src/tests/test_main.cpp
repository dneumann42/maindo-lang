#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "eval_internal.hpp"

int main(int argc, char **argv)
{
    owl::use_project_cache();
    return doctest::Context(argc, argv).run();
}
