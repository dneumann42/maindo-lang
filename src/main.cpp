#include "evaluator.hpp"
#include "diagnostics.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <fstream>
#include <iterator>

int main(int argc, char **argv)
{
    try
    {
        bool eval_enabled = true;
        bool ast = false;
        bool run = false;
        bool keep_ir = false;
        std::filesystem::path input, output, ir;
        std::vector<std::string> arguments;
        for (int i = 1; i < argc; ++i)
        {
            const std::string_view arg = argv[i];
            if (arg == "--")
            {
                arguments.assign(argv + i + 1, argv + argc);
                break;
            }
            if (arg == "--no-eval") eval_enabled = false;
            else if (arg == "--ast") ast = true;
            else if (arg == "--run") run = true;
            else if (arg == "--keep-ir") keep_ir = true;
            else if (arg == "-o" || arg == "--emit-ir")
            {
                if (++i == argc) throw std::runtime_error("missing output path");
                (arg == "-o" ? output : ir) = argv[i];
            }
            else if (input.empty() && (arg == "-" || !arg.starts_with("-"))) input = arg;
            else throw std::runtime_error("usage: maindo [--no-eval] [--ast|--run] [--keep-ir] [--emit-ir path] [-o binary] [file|-] [-- args...]");
        }

        if (!run && !arguments.empty())
            throw std::runtime_error("program arguments require --run");
        if (run && ast)
            throw std::runtime_error("--run cannot be combined with --ast");
        if (ir == "-" && (run || !output.empty()))
            throw std::runtime_error("linking requires an IR file");

        const bool from_file = !input.empty() && input != "-";
        std::string text;
        if (from_file && !ast)
        {
            text = maindo::compile_file(input, eval_enabled);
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
                std::cout << maindo::syntax_text(Read(source, name)) << '\n';
                return 0;
            }
            text = maindo::compile_source(source, name, eval_enabled);
        }
        if (ir == output && !output.empty())
            throw std::runtime_error("IR and binary need separate output paths");
        return maindo::finish_build(text, input, ir, output, eval_enabled, run, keep_ir, arguments);
    }
    catch (const std::exception &error)
    {
        maindo::print_error(std::cerr, error);
        return 1;
    }
}
