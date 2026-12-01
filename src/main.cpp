#include "cli_request.hpp"
#include "eval_internal.hpp"
#include "runtime.hpp"

#include <iostream>

extern "C" void *maindo_entry(void *);

int main(int argc, char **argv)
{
    try
    {
        maindo::use_project_cache();
        const auto result = maindo::run_program(maindo_entry, argc, argv);
        if (result.get_if<Nothing>()) return 0;
        return maindo::execute_cli_request(maindo::as<Record>(result));
    }
    catch (const std::exception &error)
    {
        maindo::print_error(std::cerr, error);
        return 1;
    }
}
