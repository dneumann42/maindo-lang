#include "cli_request.hpp"

#include "eval_internal.hpp"
#include "jit/jit.hpp"
#include "libraries.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <fstream>
#include <iostream>
#include <iterator>

namespace maindo
{
namespace
{
enum class InputMode { Source, Syntax, LLVM };

struct Request
{
    std::filesystem::path source;
    std::filesystem::path ir_output;
    std::filesystem::path binary_output;
    InputMode input_mode;
    bool eval_enabled;
    bool run;
    bool keep_ir;
    const List &arguments;
    std::string repl_port;

    bool from_file() const { return source != "-"; }
};

Request decode_request(const Record &record)
{
    const auto field = [&](const char *name) -> const Object & {
        return record.values.at(Symbol{name});
    };
    const auto path = [&](const char *name) -> std::filesystem::path {
        return as<String>(field(name)).text;
    };
    const auto flag = [&](const char *name) { return truth(field(name)); };
    auto mode = InputMode::Source;
    if (flag("ast")) mode = InputMode::Syntax;
    else if (flag("link-ir")) mode = InputMode::LLVM;
    return {path("source"), path("ir"), path("output"), mode, flag("eval-enabled"),
            flag("run"), flag("keep-ir"), as<List>(field("arguments")), as<String>(field("repl-port")).text};
}

void validate_output_paths(const Request &request)
{
    // Resolve aliases and symlinks before comparing source and destinations.
    const auto resolved = [](const std::filesystem::path &path) {
        return std::filesystem::weakly_canonical(std::filesystem::absolute(path));
    };
    std::filesystem::path ir, binary;
    if (!request.ir_output.empty() && request.ir_output != "-") ir = resolved(request.ir_output);
    if (!request.binary_output.empty()) binary = resolved(request.binary_output);
    if (!ir.empty() && ir == binary)
        throw std::runtime_error("IR and binary need separate output paths");
    if (request.from_file())
    {
        const auto source = resolved(request.source);
        if (source == ir || source == binary)
            throw std::runtime_error("output would overwrite the source " + request.source.string());
    }
}

std::string read_input(const Request &request)
{
    if (!request.from_file()) return {std::istreambuf_iterator<char>(std::cin), {}};
    std::ifstream file(request.source);
    if (!file) throw std::runtime_error("unable to open input");
    return {std::istreambuf_iterator<char>(file), {}};
}

Node read_syntax(const Request &request)
{
    if (!request.from_file()) return Read(read_input(request), "<stdin>");
    // Load the library so the syntax includes postfix commands imported by the file.
    auto library = load_library(request.source, library_home());
    return std::move(library.modules.at(library.entry).program);
}

std::string compile_input(const Request &request)
{
    if (request.input_mode == InputMode::LLVM) return read_input(request);
    if (request.from_file()) return compile_file(request.source, request.eval_enabled);
    return compile_source(read_input(request), "<stdin>", request.eval_enabled);
}
}

int execute_cli_request(const Record &record)
{
    const auto request = decode_request(record);
    validate_output_paths(request);
    set_project_source(request.source);
    if (request.input_mode == InputMode::Syntax)
    {
        std::cout << syntax_text(read_syntax(request)) << '\n';
        return 0;
    }

    const auto ir = compile_input(request);
    std::vector<std::string> arguments;
    arguments.reserve(request.arguments.items.size());
    for (const auto &argument : request.arguments.items)
        arguments.push_back(as<String>(argument).text);
    return finish_build(ir, request.source, request.ir_output, request.binary_output,
                        request.eval_enabled, request.run, request.keep_ir, arguments, request.repl_port);
}
}
