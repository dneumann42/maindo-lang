#pragma once

#include <functional>
#include <memory>
#include <string>

namespace maindo::runtime_detail
{
struct HttpReplResult
{
    bool success;
    std::string text;
};

class HttpRepl
{
public:
    using Evaluate = std::function<HttpReplResult(std::string)>;

    HttpRepl(unsigned port, Evaluate evaluate);
    ~HttpRepl();
    unsigned port() const;
    bool poll();

private:
    struct State;
    std::unique_ptr<State> state;
};

// Keep checkpoints inside an active eval from re-entering its compiler session.
class DeferHttpRepl
{
public:
    DeferHttpRepl();
    ~DeferHttpRepl();
    DeferHttpRepl(const DeferHttpRepl &) = delete;
    DeferHttpRepl &operator=(const DeferHttpRepl &) = delete;
};

bool has_http_repl();
// Process one request on the program's execution thread.
bool poll_http_repl();
void require_local_terminal_input();
}
