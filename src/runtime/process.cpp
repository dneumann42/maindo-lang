#include "../runtime.hpp"
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>

extern char **environ;

namespace maindo
{
int spawn_and_wait(char *const argv[], char *const environment[], const posix_spawn_file_actions_t *actions)
{
    pid_t child;
    if (int error = posix_spawnp(&child, argv[0], actions, nullptr, argv, environment))
        throw std::system_error(error, std::generic_category(), argv[0]);
    int status;
    while (waitpid(child, &status, 0) == -1)
        if (errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "waitpid");
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

namespace
{
void check_spawn(int error)
{
    if (error) throw std::system_error(error, std::generic_category(), "configure exec redirection");
}

class Capture
{
    struct CloseFile
    {
        void operator()(std::FILE *stream) const { std::fclose(stream); }
    };

public:
    Capture() : file(std::tmpfile())
    {
        if (!file) throw std::system_error(errno, std::generic_category(), "create exec capture");
        if (fileno(file.get()) > STDERR_FILENO) return;
        const int fd = fcntl(fileno(file.get()), F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        if (fd == -1) throw std::system_error(errno, std::generic_category(), "duplicate exec capture");
        auto *stream = fdopen(fd, "w+b");
        if (!stream)
        {
            const int error = errno;
            close(fd);
            throw std::system_error(error, std::generic_category(), "open exec capture");
        }
        file.reset(stream);
    }

    void redirect(posix_spawn_file_actions_t &actions, int target) const
    {
        const int fd = fileno(file.get());
        check_spawn(posix_spawn_file_actions_adddup2(&actions, fd, target));
        check_spawn(posix_spawn_file_actions_addclose(&actions, fd));
    }

    std::string read() const
    {
        if (std::fseek(file.get(), 0, SEEK_SET) != 0)
            throw std::system_error(errno, std::generic_category(), "seek exec capture");
        std::string result;
        char buffer[8192];
        while (const auto size = std::fread(buffer, 1, sizeof buffer, file.get()))
            result.append(buffer, size);
        if (std::ferror(file.get()))
            throw std::system_error(errno, std::generic_category(), "read exec capture");
        return result;
    }

private:
    std::unique_ptr<std::FILE, CloseFile> file;
};

}

Object exec_command(std::vector<std::string> command)
{
    if (command.empty() || command.front().empty())
        throw std::runtime_error("exec requires a program name");
    std::vector<char *> argv;
    argv.reserve(command.size() + 1);
    for (auto &word : command)
    {
        if (word.find('\0') != std::string::npos)
            throw std::runtime_error("exec arguments cannot contain null bytes");
        argv.push_back(word.data());
    }
    argv.push_back(nullptr);

    // Separate files let the child write to either stream while the caller waits.
    const Capture output, errors;
    posix_spawn_file_actions_t actions;
    check_spawn(posix_spawn_file_actions_init(&actions));
    auto destroy_actions = [](posix_spawn_file_actions_t *value) { posix_spawn_file_actions_destroy(value); };
    const std::unique_ptr<posix_spawn_file_actions_t, decltype(destroy_actions)> cleanup(&actions, destroy_actions);
    output.redirect(actions, STDOUT_FILENO);
    errors.redirect(actions, STDERR_FILENO);
    const int status = spawn_and_wait(argv.data(), environ, &actions);
    auto error = errors.read();
    if (!error.empty()) raise_value(String{std::move(error)});
    if (status != 0)
        raise_value(String{"process exited with status " + std::to_string(status)});
    return String{output.read()};
}
}
