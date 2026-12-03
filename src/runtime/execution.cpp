#include "state.hpp"
#include "../diagnostics.hpp"

namespace maindo::runtime_detail
{
thread_local Boxes *arena;
thread_local ModuleState *modules;
thread_local ModuleState *ExecutionLock::active;
std::atomic<std::uint64_t> released_images{0};

namespace
{
// An image entered through run on this thread. Code reached from it can
// only leave a pointer into generated code behind by one of the calls that
// pin it, so an unpinned image is unused once its entry returns.
struct RunningImage
{
    const void *image;
    bool pinned;
    RunningImage *previous;
};
thread_local RunningImage *running_image = nullptr;
}

void pin_running_image() noexcept
{
    if (!running_image) return;
    // The same image can be running again further out, through the eval cache.
    for (auto *frame = running_image; frame; frame = frame->previous)
        if (frame->image == running_image->image) frame->pinned = true;
}

// Forgets the caches keyed by addresses in generated code once any image has
// been unmapped, before code that may live at those addresses runs here.
void forget_released_addresses(ModuleState &state) noexcept
{
    const auto released = released_images.load(std::memory_order_acquire);
    if (state.seen_image_releases == released) return;
    state.seen_image_releases = released;
    state.globals_fast.clear();
    state.initialized_fast.clear();
    state.constants.clear();
    state.sources.clear();
}

ExecutionLock::ExecutionLock(ModuleState *state)
    : lock(state->execution_mutex, std::defer_lock)
{
    if (!previous || previous == state) lock.lock();
    // Waiting while running another program could deadlock if it calls back.
    else if (!lock.try_lock()) throw std::runtime_error("called program is busy on another thread");
    active = state;
}

ExecutionLock::~ExecutionLock() { active = previous; }
}

using namespace maindo;
using namespace maindo::runtime_detail;

bool maindo::can_call_native(const std::weak_ptr<ModuleState> &program)
{
    return modules && program.lock().get() == modules;
}

bool maindo::can_access_borrow(const BorrowedRef &ref)
{
    return ref.owner == std::this_thread::get_id() &&
           ExecutionLock::owns_current_program() && can_call_native(ref.program);
}

Object maindo::program_arguments()
{
    if (!modules) throw std::runtime_error("program arguments require an active program");
    return modules->arguments;
}


namespace
{
Object run(void *(*entry)(void *), void *bindings, int argc, char **argv,
           std::shared_ptr<void> code, bool releasable)
{
    std::shared_ptr<ModuleState> local_modules;
    if (!modules)
    {
        local_modules = std::make_shared<ModuleState>();
        for (int i = 1; i < argc; ++i)
            local_modules->arguments.items.emplace_back(String{argv[i]});
    }
    struct RestoreTrace
    {
        std::size_t depth;
        ~RestoreTrace() { maindo::restore_trace(depth); }
    } restore_trace{maindo::trace_depth()};
    ExecutionLock execution(modules ? modules : local_modules.get());
    Boxes values;
    Installed installed(modules ? modules : local_modules.get(), &values);
    forget_released_addresses(*modules);
    // Only this run's own isolated image can go here: other images are linked
    // to by later ones, or were already retained by an earlier run.
    struct Unload
    {
        RunningImage frame{nullptr, true, running_image};
        ModuleState *state = modules;
        std::size_t trace_depth = maindo::trace_depth();
        maindo::TraceSite trace_site = maindo::trace_site();
        ~Unload()
        {
            running_image = frame.previous;
            if (frame.pinned) return;
            // The caller's frame may hold a site in the image's source text.
            maindo::restore_trace(trace_depth, trace_site);
            state->code->erase(const_cast<void *>(frame.image));
        }
    } unload;
    try
    {
        if (code)
        {
            if (!modules->code) modules->code = std::make_shared<ModuleState::Code>();
            auto *image = code.get();
            unload.frame.image = image;
            unload.frame.pinned = !modules->code->try_emplace(image, std::move(code)).second || !releasable;
        }
        running_image = &unload.frame;
        return take(static_cast<Box *>(entry(bindings)));
    }
    catch (const maindo::Raised &) { throw; }
    catch (const maindo::Diagnostic &) { throw; }
    catch (const std::exception &error)
    {
        throw maindo::Diagnostic(error.what(), maindo::stack_trace(), std::current_exception(), true);
    }
}
}

struct maindo::ProgramScope::State
{
    std::shared_ptr<ModuleState> owned = modules ? nullptr : std::make_shared<ModuleState>();
    Boxes values;
    Installed installed{modules ? modules : owned.get(), arena ? arena : &values};
};

maindo::ProgramScope::ProgramScope()
{
    if (!modules || !arena) state = std::make_unique<State>();
}

maindo::ProgramScope::~ProgramScope() = default;

std::shared_ptr<maindo::EvalCache> &maindo::execution_eval_cache()
{
    return modules->eval_cache;
}

Object md_run_eval(void *(*entry)(void *), maindo::Bindings &bindings, std::shared_ptr<void> code,
                   bool releasable)
{
    return run(entry, &bindings, 0, nullptr, std::move(code), releasable);
}

Object maindo::run_program(void *(*entry)(void *), int argc, char **argv)
{
    return run(entry, nullptr, argc, argv, {}, false);
}

extern "C" void md_run(void *(*entry)(void *), int argc, char **argv)
{
    maindo::run_program(entry, argc, argv);
}
