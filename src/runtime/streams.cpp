#include "../runtime.hpp"
#include <fstream>
#include <sstream>

namespace maindo
{
namespace
{
List stream_operations(std::shared_ptr<std::istream> input,
                       std::shared_ptr<std::ostream> output)
{
    auto mutex = std::make_shared<std::mutex>();
    using Operation = std::function<Object(std::vector<Object>)>;
    auto read = std::make_shared<const Operation>(
        [input = std::move(input), mutex](std::vector<Object> args) -> Object
        {
            if (!args.empty()) throw std::runtime_error("stream read expects no arguments");
            if (!input) throw std::runtime_error("stream is write-only");
            std::lock_guard lock(*mutex);
            std::string line;
            if (std::getline(*input, line)) return String{std::move(line)};
            if (input->eof() && !input->bad()) return Nothing{};
            throw std::runtime_error("stream read failed");
        });
    auto write = std::make_shared<const Operation>(
        [output = std::move(output), mutex](std::vector<Object> args) -> Object
        {
            if (args.size() != 1) throw std::runtime_error("stream write expects one argument");
            if (!output) throw std::runtime_error("stream is read-only");
            std::lock_guard lock(*mutex);
            // A string stream can receive more text after a read reaches EOF.
            if (output->eof() && !output->bad()) output->clear();
            *output << string_bytes(args[0]) << std::flush;
            if (!*output) throw std::runtime_error("stream write failed");
            return Nothing{};
        });
    return List{{Callable{std::move(read)}, Callable{std::move(write)}}};
}
}

Object file_stream_operations(const std::string &path, std::string_view mode)
{
    if (path.find('\0') != std::string::npos)
        throw std::runtime_error("file stream path contains a null byte");
    if (mode == "r")
    {
        auto input = std::make_shared<std::ifstream>(path, std::ios::binary);
        if (!*input) throw std::runtime_error("cannot open file stream: " + path);
        return stream_operations(std::move(input), nullptr);
    }
    if (mode == "w" || mode == "a")
    {
        const auto flags = mode == "a" ? std::ios::app : std::ios::trunc;
        auto output = std::make_shared<std::ofstream>(path, std::ios::binary | flags);
        if (!*output) throw std::runtime_error("cannot open file stream: " + path);
        return stream_operations(nullptr, std::move(output));
    }
    throw std::runtime_error("file stream mode must be r, w, or a");
}

Object string_stream_operations(const std::string &text)
{
    auto buffer = std::make_shared<std::stringstream>(text, std::ios::in | std::ios::out | std::ios::ate);
    return stream_operations(buffer, buffer);
}
}
