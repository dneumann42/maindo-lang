#include "../runtime.hpp"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <optional>
#include <spawn.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>

extern char **environ;

namespace maindo
{
namespace
{
void check_spawn(int error)
{
    if (error) throw std::system_error(error, std::generic_category(), "configure exec redirection");
}

// Children inherit only stdin, stdout, and stderr. Without closefrom the
// runtime's own descriptors still close on exec, since it opens them O_CLOEXEC.
void close_inherited(posix_spawn_file_actions_t &actions)
{
#if defined(__GLIBC__) && __GLIBC_PREREQ(2, 34)
    check_spawn(posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1));
#else
    (void)actions;
#endif
}

struct SpawnActions
{
    posix_spawn_file_actions_t actions;
    SpawnActions() { check_spawn(posix_spawn_file_actions_init(&actions)); }
    ~SpawnActions() { posix_spawn_file_actions_destroy(&actions); }
    SpawnActions(const SpawnActions &) = delete;
    SpawnActions &operator=(const SpawnActions &) = delete;
};
}

int spawn_and_wait(char *const argv[], char *const environment[], const posix_spawn_file_actions_t *actions)
{
    std::optional<SpawnActions> defaults;
    if (!actions)
    {
        close_inherited(defaults.emplace().actions);
        actions = &defaults->actions;
    }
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
class Capture
{
    struct CloseFile
    {
        void operator()(std::FILE *stream) const { std::fclose(stream); }
    };

public:
    Capture()
    {
        // Anonymous and close-on-exec, so a concurrent spawn cannot inherit it.
        int fd = open(P_tmpdir, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
        if (fd == -1)
        {
            char name[] = P_tmpdir "/maindo-exec-XXXXXX";
            fd = mkostemp(name, O_CLOEXEC);
            if (fd != -1) unlink(name);
        }
        if (fd == -1) throw std::system_error(errno, std::generic_category(), "create exec capture");
        if (fd <= STDERR_FILENO)
        {
            const int moved = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            const int error = errno;
            close(fd);
            if (moved == -1) throw std::system_error(error, std::generic_category(), "duplicate exec capture");
            fd = moved;
        }
        file.reset(fdopen(fd, "w+b"));
        if (!file)
        {
            const int error = errno;
            close(fd);
            throw std::system_error(error, std::generic_category(), "open exec capture");
        }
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
    SpawnActions spawn;
    output.redirect(spawn.actions, STDOUT_FILENO);
    errors.redirect(spawn.actions, STDERR_FILENO);
    close_inherited(spawn.actions);
    const int status = spawn_and_wait(argv.data(), environ, &spawn.actions);
    auto error = errors.read();
    if (!error.empty()) raise_value(String{std::move(error)});
    if (status != 0)
        raise_value(String{"process exited with status " + std::to_string(status)});
    return String{output.read()};
}
}
