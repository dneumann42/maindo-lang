#include "../src/eval_internal.hpp"
#include "../src/reader.hpp"
#include "../src/jit/native.hpp"

#include <fstream>
#include <iostream>
#include <iterator>

int main(int argc, char **argv)
{
    if (argc != 3) return 1;
    try
    {
        std::ifstream input(argv[1], std::ios::binary);
        if (!input) throw std::runtime_error("unable to open CLI source");
        const std::string source{std::istreambuf_iterator<char>(input), {}};
        const owl::SourceLibrary cli{{owl::SourceModule{
            "", "Cli", Read(source, argv[1]), {argv[1], source}
        }}, 0};
        owl::emit_native_object(owl::compile_ir(cli, true, {}), argv[2], false);
        return 0;
    }
    catch (const std::exception &error)
    {
        owl::print_error(std::cerr, error);
        return 1;
    }
}
