#include "../src/diagnostics.hpp"

#include <exception>
#include <iostream>

extern "C" void *OWL_entry(void *);
extern "C" void md_run(void *(*)(void *), int, char **);

int main(int argc, char **argv)
{
    try
    {
        md_run(OWL_entry, argc, argv);
        return 0;
    }
    catch (const std::exception &error)
    {
        owl::print_error(std::cerr, error);
        return 1;
    }
}
