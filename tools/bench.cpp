// Benchmarks for the Maindo compiler's pipeline stages. Links the compiler as
// a library the same way tools/compile_cli.cpp does, so each stage can be
// timed in isolation and repeated without the CLI's process and cache layers.
//
//   bin/maindo-bench [options] mode FILE...
//
// Modes (each includes the previous one):
//   parse       Read(): source text to AST
//   frontend    compile_file(): load library, lower, typecheck, render LLVM IR text
//   object      frontend + emit_native_object() at -O0 (LLVM parse, verify, codegen)
//   object-opt  frontend + emit_native_object() at default<O1>
//   link        frontend + native object and executable link
//   eval        compile and execute the file as eval source
//   repl        repeat one input using a retained REPL session
//   reload      reload a project module by its source filename
//   jit         frontend + NativeJit: parse, verify, add module, resolve entry
//
// Options:
//   -n N        runs per file (default 5; the first run doubles as warm-up)
//   -e          compile with eval enabled, the way `maindo --run` does
//   -o FILE     append machine-readable results as JSON lines
//   -s          print only the summary line per file
//
// Environment:
//   MAINDO_PROFILE=1          per-stage table from inside the compiler on exit
//   MAINDO_PROFILE_JSON=PATH  Chrome trace (Perfetto) of the same stages
//
// With perf, the same runs profile the compiled code itself, including LLVM:
//   perf record -g -- bin/maindo-bench object-opt examples/gallery.maindo

#include "../src/build_cache.hpp"
#include "../src/eval_internal.hpp"
#include "../src/jit/internal.hpp"
#include "../src/libraries.hpp"
#include "../src/profile.hpp"
#include "../src/reader.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include <unistd.h>

namespace
{
using Clock = std::chrono::steady_clock;

struct Options
{
    std::string mode = "frontend";
    int runs = 5;
    bool enable_eval = false;
    const char *json_output = nullptr;
    bool summary_only = false;
    std::vector<std::string> files;
};

double median(std::vector<double> &samples)
{
    std::sort(samples.begin(), samples.end());
    const auto middle = samples.size() / 2;
    return samples.size() % 2 ? samples[middle] : 0.5 * (samples[middle - 1] + samples[middle]);
}

// Keeps results alive so optimizations cannot delete the work measured.
volatile std::size_t sink = 0;

std::string slurp(const std::string &path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("unable to open " + path);
    return {std::istreambuf_iterator<char>(input), {}};
}

// One iteration of the selected mode; returns a size to report.
std::size_t run_once(const Options &options, const std::string &path, const std::string &source)
{
    if (options.mode == "parse")
    {
        maindo::profile::Stage stage("benchmark: parse");
        const Node program = Read(source, path);
        return program.children.size();
    }
    if (options.mode == "eval")
    {
        maindo::eval(std::string_view(source));
        return source.size();
    }
    const auto ir = maindo::compile_file(path, options.enable_eval);
    if (options.mode == "link")
    {
        maindo::build_cache::BuildDirectory scratch(maindo::build_cache::project_cache(path));
        const auto output = scratch.path / "program";
        maindo::finish_build(ir, path, {}, output, options.enable_eval, false, false, {});
        return std::filesystem::file_size(output);
    }
    if (options.mode == "frontend") return ir.size();

    if (options.mode == "jit")
    {
        maindo::NativeJit jit;
        const auto image = jit.compile(ir, "maindo_entry");
        if (!image.entry) throw std::runtime_error("JIT entry lookup failed");
        return ir.size();
    }
    const bool optimize = options.mode == "object-opt";
    const auto object = std::string("/tmp/maindo-bench-") + std::to_string(::getpid()) + ".o";
    maindo::emit_native_object(ir, object, optimize);
    std::error_code error;
    const auto size = std::filesystem::file_size(object, error);
    std::filesystem::remove(object, error);
    return ir.size() + static_cast<std::size_t>(size);
}

void usage()
{
    std::fprintf(stderr,
        "usage: maindo-bench [options] mode FILE...\n"
        "  modes: parse frontend object object-opt link jit eval repl reload\n"
        "  -n N  runs per file (default 5)   -e  enable eval   -o FILE  JSON lines   -s  quiet\n");
}
}

int main(int argc, char **argv) try
{
    Options options;
    for (int i = 1; i < argc; ++i)
    {
        const std::string argument = argv[i];
        if (argument == "-n" && i + 1 < argc) options.runs = std::atoi(argv[++i]);
        else if (argument == "-e") options.enable_eval = true;
        else if (argument == "-o" && i + 1 < argc) options.json_output = argv[++i];
        else if (argument == "-s") options.summary_only = true;
        else if (argument == "-h" || argument == "--help") { usage(); return 0; }
        else if (argument == "parse" || argument == "frontend" || argument == "object" ||
                 argument == "object-opt" || argument == "link" || argument == "jit" || argument == "eval" || argument == "repl" || argument == "reload") options.mode = argument;
        else if (argument.starts_with('-')) { usage(); return 2; }
        else options.files.push_back(argument);
    }
    if (options.files.empty() || options.runs < 1) { usage(); return 2; }

    std::FILE *json = options.json_output ? std::fopen(options.json_output, "ae") : nullptr;
    if (options.json_output && !json)
    {
        std::fprintf(stderr, "maindo-bench: cannot write %s\n", options.json_output);
        return 2;
    }

    std::printf("mode %-11s runs %d  eval %s\n", options.mode.c_str(), options.runs,
                options.enable_eval ? "on" : "off");
    if (!options.summary_only) std::printf("%-44s %9s %9s %9s %9s %10s\n", "file",
                                           "first ms", "med ms", "min ms", "max ms", "bytes");
    double total = 0;
    for (const auto &path : options.files)
    {
        const bool repl = options.mode == "repl" || options.mode == "reload";
        const bool reload = options.mode == "reload";
        const std::string source = options.mode == "parse" || options.mode == "eval" || repl
            ? slurp(path) : std::string{};
        std::optional<maindo::ProgramScope> program;
        std::optional<maindo::EvalCache::ReplSession> session;
        Environment environment;
        maindo::Bindings bindings;
        std::shared_ptr<const std::string> inspection;
        const auto evaluate = [&](const std::string &input) {
            maindo::jit_detail::run_repl_input(*session, String{input}, bindings, nullptr,
                                               environment, inspection, "<repl>");
        };
        const auto module = std::filesystem::path(path).stem().string();
        if (repl)
        {
            program.emplace();
            session.emplace();
            session->root = std::filesystem::absolute(path).parent_path();
            if (reload) evaluate("use " + module);
        }
        const std::string input = reload ? "reload " + module : source;
        std::vector<double> samples;
        std::size_t bytes = 0;
        for (int run = 0; run < options.runs; ++run)
        {
            const auto start = Clock::now();
            {
                const auto *stage = run == 0 ? "benchmark: first run" : "benchmark: repeated run";
                maindo::profile::Stage sample(stage);
                if (repl)
                {
                    evaluate(input);
                    bytes = inspection ? inspection->size() : 0;
                }
                else bytes = run_once(options, path, source);
            }
            const auto end = Clock::now();
            const auto ms = std::chrono::duration<double, std::milli>(end - start).count();
            samples.push_back(ms);
            sink += bytes;
            if (json) std::fprintf(json, "{\"mode\":\"%s\",\"file\":\"%s\",\"run\":%d,\"ms\":%.3f}\n",
                                   options.mode.c_str(), path.c_str(), run, ms);
        }
        const auto first = samples.empty() ? 0.0 : samples.front();
        const auto med = median(samples);  // sorts samples in place
        total += med;
        std::printf("%-44s %9.2f %9.2f %9.2f %9.2f %10zu\n", path.c_str(), first, med,
                    samples.front(), samples.back(), bytes);
    }
    std::printf("%-44s %9s %9.2f\n", "total (median per file)", "", total);
    if (json) std::fclose(json);

    // Flush the stage report before the exit handler, which stays silent once
    // the counters are drained.
    maindo::profile::dump();
    return 0;
}
catch (const std::exception &error)
{
    std::fprintf(stderr, "maindo-bench: %s\n", error.what());
    return 1;
}
