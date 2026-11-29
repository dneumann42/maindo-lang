#include "../src/diagnostics.hpp"

#include <exception>
#include <iostream>

extern "C" void *maindo_entry(void *);
extern "C" void md_run(void *(*)(void *), std::ostream *, void *, int, char **);

int main(int argc, char **argv)
{
    try
    {
        md_run(maindo_entry, nullptr, nullptr, argc, argv);
        return 0;
    }
    catch (const std::exception &error)
    {
        maindo::print_error(std::cerr, error);
        return 1;
    }
}
