#include "cli_request.hpp"
#include "eval_internal.hpp"
#include "runtime.hpp"

#include <iostream>

extern "C" void *OWL_entry(void *);

int main(int argc, char **argv)
{
    try
    {
        owl::use_project_cache();
        const auto result = owl::run_program(OWL_entry, argc, argv);
        if (result.get_if<Nothing>()) return 0;
        return owl::execute_cli_request(owl::as<Record>(result));
    }
    catch (const std::exception &error)
    {
        owl::print_error(std::cerr, error);
        return 1;
    }
}
