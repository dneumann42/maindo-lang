#include "native_jit.hpp"

#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <llvm-c/IRReader.h>
#include <llvm-c/LLJIT.h>
#include <llvm-c/Target.h>

#include <mutex>
#include <stdexcept>
#include <string>

namespace maindo
{
namespace
{
std::string error_message(LLVMErrorRef error)
{
    const std::unique_ptr<char, decltype(&LLVMDisposeErrorMessage)> message(
        LLVMGetErrorMessage(error), LLVMDisposeErrorMessage);
    return message.get();
}

void check(LLVMErrorRef error)
{
    if (error) throw std::runtime_error(error_message(error));
}

struct ImageStorage
{
    std::shared_ptr<void> linker;
    LLVMOrcResourceTrackerRef tracker;

    ~ImageStorage()
    {
        if (auto error = LLVMOrcResourceTrackerRemove(tracker)) LLVMConsumeError(error);
        LLVMOrcReleaseResourceTracker(tracker);
    }
};
}

struct NativeJit::State
{
    LLVMOrcLLJITRef jit = nullptr;
    std::mutex diagnostics_mutex;
    std::string diagnostics;

    static void report(void *context, LLVMErrorRef error) noexcept
    {
        auto &state = *static_cast<State *>(context);
        try
        {
            const auto message = error_message(error);
            std::lock_guard lock(state.diagnostics_mutex);
            if (!state.diagnostics.empty()) state.diagnostics += '\n';
            state.diagnostics += message;
        }
        catch (...) {}
    }

    ~State()
    {
        if (jit)
            if (auto error = LLVMOrcDisposeLLJIT(jit)) LLVMConsumeError(error);
    }
};

NativeJit::NativeJit() : state(std::make_shared<State>())
{
    static const bool initialized =
        LLVMInitializeNativeTarget() == 0 && LLVMInitializeNativeAsmPrinter() == 0;
    if (!initialized) throw std::runtime_error("LLVM native target initialization failed");

    check(LLVMOrcCreateLLJIT(&state->jit, nullptr));
    LLVMOrcExecutionSessionSetErrorReporter(LLVMOrcLLJITGetExecutionSession(state->jit),
                                           State::report, state.get());
    LLVMOrcDefinitionGeneratorRef host = nullptr;
    check(LLVMOrcCreateDynamicLibrarySearchGeneratorForProcess(
        &host, LLVMOrcLLJITGetGlobalPrefix(state->jit), nullptr, nullptr));
    LLVMOrcJITDylibAddGenerator(LLVMOrcLLJITGetMainJITDylib(state->jit), host);
}

NativeJit::~NativeJit() = default;

NativeJit::Image NativeJit::compile(std::string_view ir, std::string_view entry)
{
    {
        std::lock_guard lock(state->diagnostics_mutex);
        state->diagnostics.clear();
    }
    auto context = LLVMContextCreate();
    LLVMModuleRef module = nullptr;
    char *message = nullptr;
    auto input = LLVMCreateMemoryBufferWithMemoryRangeCopy(ir.data(), ir.size(), "maindo");
    const bool failed = LLVMParseIRInContext2(context, input, &module, &message);
    LLVMDisposeMemoryBuffer(input);
    if (failed)
    {
        LLVMContextDispose(context);
        std::string details(message);
        LLVMDisposeMessage(message);
        throw std::runtime_error(details);
    }

    if (LLVMVerifyModule(module, LLVMReturnStatusAction, &message))
    {
        std::string details(message);
        LLVMDisposeMessage(message);
        LLVMDisposeModule(module);
        LLVMContextDispose(context);
        throw std::runtime_error(details);
    }
    LLVMDisposeMessage(message);

    LLVMSetTarget(module, LLVMOrcLLJITGetTripleString(state->jit));
    LLVMSetDataLayout(module, LLVMOrcLLJITGetDataLayoutStr(state->jit));
    auto image = std::make_shared<ImageStorage>(state,
        LLVMOrcJITDylibCreateResourceTracker(LLVMOrcLLJITGetMainJITDylib(state->jit)));
    auto safe_context = LLVMOrcCreateNewThreadSafeContextFromLLVMContext(context);
    auto thread_safe_module = LLVMOrcCreateNewThreadSafeModule(module, safe_context);
    LLVMOrcDisposeThreadSafeContext(safe_context);
    check(LLVMOrcLLJITAddLLVMIRModuleWithRT(state->jit, image->tracker, thread_safe_module));
    LLVMOrcExecutorAddress address = 0;
    if (auto error = LLVMOrcLLJITLookup(state->jit, &address, std::string(entry).c_str()))
    {
        auto message = error_message(error);
        std::lock_guard lock(state->diagnostics_mutex);
        if (!state->diagnostics.empty()) message += "\n" + state->diagnostics;
        throw std::runtime_error(message);
    }
    return {static_cast<std::uintptr_t>(address), std::move(image)};
}
}
