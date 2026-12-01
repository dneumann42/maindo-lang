#include "boxes.hpp"
#include "../diagnostics.hpp"

#include <cxxabi.h>

namespace maindo
{
namespace
{
std::string raised_message(const Object &value, const char *diagnostic)
{
    if (diagnostic) return diagnostic;
    if (value.diagnostics) return value.diagnostics->message;
    if (auto *text = value.get_if<String>()) return text->text;
    try { return "raised " + display(value); }
    catch (const std::runtime_error &) { return "raised " + std::string(object_type(value)); }
}
}

Raised::Raised(Object value, const char *diagnostic)
    : std::runtime_error(raised_message(value, diagnostic)), value(std::move(value)),
      details(this->value.diagnostics ? this->value.diagnostics->trace : stack_trace()) {}

[[noreturn]] void raise_value(Object value, const char *diagnostic)
{
    throw Raised(std::move(value), diagnostic);
}
}

using namespace maindo;
using namespace maindo::runtime_detail;

extern "C" Box *md_catch(void *exception, Box *mark, std::uint64_t trace_mark)
{
    // The landing pad catches every unwind so it can discard the abandoned boxes.
    // Every runtime error is consumed except an arithmetic fault.
    __cxxabiv1::__cxa_begin_catch(exception);
    struct EndCatch
    {
        ~EndCatch() { __cxxabiv1::__cxa_end_catch(); }
    } caught;
    md_rewind(mark);
    try { throw; }
    catch (maindo::Raised &error)
    {
        maindo::restore_trace(trace_mark);
        if (!error.value.diagnostics)
            error.value.diagnostics = std::make_shared<const ErrorDetails>(
                ErrorDetails{error.what(), std::move(error.details)});
        return box(std::move(error.value));
    }
    catch (const maindo::Fault &) { throw; }
    catch (const std::exception &error)
    {
        // A native error is caught as its message, the way `fail message` raises it.
        auto *diagnostic = dynamic_cast<const maindo::Diagnostic *>(&error);
        Object value = String{error.what()};
        value.diagnostics = std::make_shared<const ErrorDetails>(
            ErrorDetails{error.what(), diagnostic ? diagnostic->details : maindo::stack_trace()});
        maindo::restore_trace(trace_mark);
        return box(std::move(value));
    }
}
