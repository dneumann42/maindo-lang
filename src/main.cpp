#include "eval_internal.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <fstream>
#include <iostream>
#include <iterator>

extern "C" void *maindo_entry(void *);

namespace
{
int compile_request(const Record &request)
{
    const auto field = [&](const char *name) -> const Object & {
        return request.values.at(Symbol{name});
    };
    const auto path = [&](const char *name) {
        return std::filesystem::path(maindo::as<String>(field(name)).text);
    };

    const auto input = path("source");
    const bool from_file = input != "-";
    const bool ast = maindo::truth(field("ast"));
    const bool eval_enabled = maindo::truth(field("eval-enabled"));
    std::string ir;
    if (from_file && !ast)
    {
        ir = maindo::compile_file(input, eval_enabled);
    }
    else
    {
        std::ifstream file;
        if (from_file)
        {
            file.open(input);
            if (!file) throw std::runtime_error("unable to open input");
        }
        std::istream &stream = from_file ? file : std::cin;
        const std::string source{std::istreambuf_iterator<char>(stream), {}};
        const auto name = from_file ? input.string() : "<stdin>";
        if (ast)
        {
            // A file reads as part of its library, so postfix commands it
            // imports from sibling modules print the way the compiler sees them.
            const auto program = from_file
                ? [&] { auto library = maindo::load_library(input, maindo::library_home());
                        return library.modules.at(library.entry).program; }()
                : Read(source, name);
            std::cout << maindo::syntax_text(program) << '\n';
            return 0;
        }
        ir = maindo::compile_source(source, name, eval_enabled);
    }

    std::vector<std::string> arguments;
    for (const auto &argument : maindo::as<List>(field("arguments")).items)
        arguments.push_back(maindo::as<String>(argument).text);
    return maindo::finish_build(ir, input, path("ir"), path("output"), eval_enabled,
                                maindo::truth(field("run")), maindo::truth(field("keep-ir")), arguments);
}
}

int main(int argc, char **argv)
{
    try
    {
        const auto result = maindo::run_program(maindo_entry, argc, argv);
        if (result.get_if<Nothing>()) return 0;
        return compile_request(maindo::as<Record>(result));
    }
    catch (const std::exception &error)
    {
        maindo::print_error(std::cerr, error);
        return 1;
    }
}
