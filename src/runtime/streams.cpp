#include "../runtime.hpp"
#include <cerrno>
#include <ext/stdio_filebuf.h>
#include <fcntl.h>
#include <sstream>
#include <unistd.h>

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
    // Runtime function type checks see only a recorded signature.
    const Type nothing{"Nothing", {}};
    const Type text{"String", {}};
    Type line{"Function", {Type{"Union", {text, nothing}}}};
    Type put{"Function", {text, nothing}};
    return List{{Callable{std::move(read), std::move(line)}, Callable{std::move(write), std::move(put)}}};
}

// std::fstream cannot open with O_CLOEXEC, and an open stream must not leak
// into the processes exec starts. The buffer owns and closes the descriptor.
template <typename Stream> struct DescriptorStream : Stream
{
    __gnu_cxx::stdio_filebuf<char> buffer;
    DescriptorStream(int fd, std::ios::openmode mode) : Stream(nullptr), buffer(fd, mode | std::ios::binary)
    {
        this->rdbuf(&buffer);
    }
};

int open_stream_file(const std::string &path, int flags)
{
    int fd;
    do fd = open(path.c_str(), flags | O_CLOEXEC, 0666);
    while (fd == -1 && errno == EINTR);
    if (fd == -1) throw std::runtime_error("cannot open file stream: " + path);
    return fd;
}
}

Object file_stream_operations(const std::string &path, std::string_view mode)
{
    if (path.find('\0') != std::string::npos)
        throw std::runtime_error("file stream path contains a null byte");
    if (mode == "r")
    {
        const int fd = open_stream_file(path, O_RDONLY);
        auto input = std::make_shared<DescriptorStream<std::istream>>(fd, std::ios::in);
        return stream_operations(std::move(input), nullptr);
    }
    if (mode == "w" || mode == "a")
    {
        const bool append = mode == "a";
        const int fd = open_stream_file(path, O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC));
        auto output = std::make_shared<DescriptorStream<std::ostream>>(
            fd, std::ios::out | (append ? std::ios::app : std::ios::trunc));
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
