#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>

struct Object;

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

// Starts the program's listener. Each request runs action on the program
// thread with output captured; a false result or an error answers HTTP 422.
unsigned start_http_repl(const Object &port, std::function<bool(std::string)> action);
// Sends source to the listener on a loopback port using its published credentials.
HttpReplResult remote_http_eval(const Object &port, std::string_view source);

bool has_http_repl();
// Process one request on the program's execution thread.
bool poll_http_repl();
void require_local_terminal_input();
}
