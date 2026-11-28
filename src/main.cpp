#include "evaluator.hpp"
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
        std::filesystem::path input, output, ir;
        for (int i = 1; i < argc; ++i)
        {
            const std::string_view arg = argv[i];
            if (arg == "--no-eval") eval_enabled = false;
            else if (arg == "--ast") ast = true;
            else if (arg == "--run") run = true;
            else if (arg == "-o" || arg == "--emit-ir")
            {
                if (++i == argc) throw std::runtime_error("missing output path");
                (arg == "-o" ? output : ir) = argv[i];
            }
            else if (input.empty() && (arg == "-" || !arg.starts_with("-"))) input = arg;
            else throw std::runtime_error("usage: maindo [--no-eval] [--ast|--run] [--emit-ir path] [-o binary] [file|-]");
        }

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
            const auto program = Read(source);
            if (ast)
            {
                std::cout << maindo::syntax_text(program) << '\n';
                return 0;
            }
            text = maindo::compile_ir(program, eval_enabled);
        }
        if (ir.empty())
        {
            if (!output.empty())
            {
                maindo::build_ir(text, output, eval_enabled, input);
                return run ? maindo::run(output) : 0;
            }
            if (run) return maindo::run_ir(text, eval_enabled, {}, input);
        }
        if (ir == output && !output.empty())
            throw std::runtime_error("IR and binary need separate output paths");
        if (ir.empty() || ir == "-")
            std::cout << text;
        else
        {
            std::ofstream out(ir, std::ios::binary);
            out.exceptions(std::ios::badbit | std::ios::failbit);
            out << text;
            out.close();
        }
        if (!output.empty())
        {
            maindo::build(ir, output, eval_enabled);
            if (run) return maindo::run(output);
        }
        if (run) return maindo::run_ir(text, eval_enabled, ir, input);
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << "maindo: " << error.what() << '\n';
        return 1;
    }
}
