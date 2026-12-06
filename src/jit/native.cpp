#include "native.hpp"

#include "../profile.hpp"

#include <atomic>

#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <llvm-c/IRReader.h>
#include <llvm-c/LLJIT.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>

#include <mutex>
#include <stdexcept>
#include <string>

namespace maindo
{
// Declared with the module state in runtime/state.hpp.
namespace runtime_detail { extern std::atomic<std::uint64_t> released_images; }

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

// ORC registers unwind tables in a process-wide runtime registry.
std::recursive_mutex &jit_mutex()
{
    // Retained images can be destroyed by other function-local statics.
    static auto *mutex = new std::recursive_mutex;
    return *mutex;
}

struct ImageStorage
{
    std::shared_ptr<void> linker;
    LLVMOrcResourceTrackerRef tracker;

    ~ImageStorage()
    {
        std::lock_guard lock(jit_mutex());
        if (auto error = LLVMOrcResourceTrackerRemove(tracker)) LLVMConsumeError(error);
        LLVMOrcReleaseResourceTracker(tracker);
        // Later images may be mapped at this one's addresses.
        runtime_detail::released_images.fetch_add(1, std::memory_order_release);
    }
};
}

namespace
{
using Message = std::unique_ptr<char, decltype(&LLVMDisposeMessage)>;

void initialize_native_target()
{
    static const bool initialized =
        LLVMInitializeNativeTarget() == 0 && LLVMInitializeNativeAsmPrinter() == 0;
    if (!initialized) throw std::runtime_error("LLVM native target initialization failed");
}

void check_ir(bool failed, char *message)
{
    const Message details(message, LLVMDisposeMessage);
    if (failed) throw std::runtime_error(details ? details.get() : "LLVM object generation failed");
}
}

void emit_native_object(std::string_view ir, const std::filesystem::path &output, bool optimize)
{
    initialize_native_target();

    const std::unique_ptr<LLVMOpaqueContext, decltype(&LLVMContextDispose)> context(
        LLVMContextCreate(), LLVMContextDispose);
    const std::unique_ptr<LLVMOpaqueMemoryBuffer, decltype(&LLVMDisposeMemoryBuffer)> input(
        LLVMCreateMemoryBufferWithMemoryRangeCopy(ir.data(), ir.size(), "maindo"), LLVMDisposeMemoryBuffer);
    LLVMModuleRef parsed = nullptr;
    char *message = nullptr;
    bool failed;
    {
        profile::Stage stage("llvm: parse IR");
        failed = LLVMParseIRInContext2(context.get(), input.get(), &parsed, &message);
    }
    check_ir(failed, message);
    const std::unique_ptr<LLVMOpaqueModule, decltype(&LLVMDisposeModule)> module(parsed, LLVMDisposeModule);

    const Message triple(LLVMGetDefaultTargetTriple(), LLVMDisposeMessage);
    LLVMTargetRef target = nullptr;
    const bool missing_target = LLVMGetTargetFromTriple(triple.get(), &target, &message);
    check_ir(missing_target, missing_target ? message : nullptr);
    const std::unique_ptr<LLVMOpaqueTargetMachine, decltype(&LLVMDisposeTargetMachine)> machine(
        LLVMCreateTargetMachine(target, triple.get(), "", "",
            optimize ? LLVMCodeGenLevelDefault : LLVMCodeGenLevelNone,
            LLVMRelocPIC, LLVMCodeModelDefault), LLVMDisposeTargetMachine);
    if (!machine) throw std::runtime_error("LLVM native target machine creation failed");
    LLVMSetTarget(module.get(), triple.get());
    const std::unique_ptr<LLVMOpaqueTargetData, decltype(&LLVMDisposeTargetData)> layout(
        LLVMCreateTargetDataLayout(machine.get()), LLVMDisposeTargetData);
    LLVMSetModuleDataLayout(module.get(), layout.get());
    bool invalid;
    {
        profile::Stage stage("llvm: verify");
        invalid = LLVMVerifyModule(module.get(), LLVMReturnStatusAction, &message);
    }
    check_ir(invalid, message);

    if (optimize)
    {
        profile::Stage stage("llvm: optimize O1");
        auto options = LLVMCreatePassBuilderOptions();
        auto error = LLVMRunPasses(module.get(), "default<O1>", machine.get(), options);
        LLVMDisposePassBuilderOptions(options);
        if (error)
        {
            const std::unique_ptr<char, decltype(&LLVMDisposeErrorMessage)> details(
                LLVMGetErrorMessage(error), LLVMDisposeErrorMessage);
            throw std::runtime_error(details.get());
        }
    }

    auto filename = output.string();
    message = nullptr;
    bool emit_failed;
    {
        profile::Stage stage("llvm: emit object");
        emit_failed = LLVMTargetMachineEmitToFile(
            machine.get(), module.get(), filename.data(), LLVMObjectFile, &message);
    }
    check_ir(emit_failed, message);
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
        std::lock_guard lock(jit_mutex());
        if (jit)
            if (auto error = LLVMOrcDisposeLLJIT(jit)) LLVMConsumeError(error);
    }
};

NativeJit::NativeJit() : state(std::make_shared<State>())
{
    profile::Stage stage("jit: initialize LLJIT");
    std::lock_guard lock(jit_mutex());
    initialize_native_target();

    const std::unique_ptr<char, decltype(&LLVMDisposeMessage)> triple(
        LLVMGetDefaultTargetTriple(), LLVMDisposeMessage);
    const std::unique_ptr<char, decltype(&LLVMDisposeMessage)> cpu(
        LLVMGetHostCPUName(), LLVMDisposeMessage);
    const std::unique_ptr<char, decltype(&LLVMDisposeMessage)> features(
        LLVMGetHostCPUFeatures(), LLVMDisposeMessage);
    LLVMTargetRef target = nullptr;
    char *error = nullptr;
    if (LLVMGetTargetFromTriple(triple.get(), &target, &error))
    {
        const std::unique_ptr<char, decltype(&LLVMDisposeMessage)> message(error, LLVMDisposeMessage);
        throw std::runtime_error(message.get());
    }
    // Interactive inputs favor time to first execution. Maindo's IR already
    // includes its native fast paths.
    auto machine = LLVMCreateTargetMachine(target, triple.get(), cpu.get(), features.get(),
        LLVMCodeGenLevelNone, LLVMRelocPIC, LLVMCodeModelJITDefault);
    if (!machine) throw std::runtime_error("LLVM native target machine creation failed");
    auto builder = LLVMOrcCreateLLJITBuilder();
    LLVMOrcLLJITBuilderSetJITTargetMachineBuilder(
        builder, LLVMOrcJITTargetMachineBuilderCreateFromTargetMachine(machine));
    check(LLVMOrcCreateLLJIT(&state->jit, builder));
    LLVMOrcExecutionSessionSetErrorReporter(LLVMOrcLLJITGetExecutionSession(state->jit),
                                           State::report, state.get());
    LLVMOrcDefinitionGeneratorRef host = nullptr;
    check(LLVMOrcCreateDynamicLibrarySearchGeneratorForProcess(
        &host, LLVMOrcLLJITGetGlobalPrefix(state->jit), nullptr, nullptr));
    LLVMOrcJITDylibAddGenerator(LLVMOrcLLJITGetMainJITDylib(state->jit), host);
}

NativeJit::~NativeJit() = default;

NativeJit::Image NativeJit::compile(std::string_view ir, std::string_view entry, bool isolated)
{
    std::lock_guard operation(jit_mutex());
    {
        std::lock_guard lock(state->diagnostics_mutex);
        state->diagnostics.clear();
    }
    auto context = LLVMContextCreate();
    LLVMModuleRef module = nullptr;
    char *message = nullptr;
    auto input = LLVMCreateMemoryBufferWithMemoryRangeCopy(ir.data(), ir.size(), "maindo");
    bool failed;
    {
        profile::Stage stage("llvm: parse IR");
        failed = LLVMParseIRInContext2(context, input, &module, &message);
    }
    LLVMDisposeMemoryBuffer(input);
    if (failed)
    {
        LLVMContextDispose(context);
        std::string details(message);
        LLVMDisposeMessage(message);
        throw std::runtime_error(details);
    }

    bool invalid;
    {
        profile::Stage stage("llvm: verify");
        invalid = LLVMVerifyModule(module, LLVMReturnStatusAction, &message);
    }
    if (invalid)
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
    if (isolated)
    {
        profile::Stage stage("llvm: isolate + global dce");
        // Only the entry is looked up from the host. Reachable closures still
        // keep their functions alive through the IR references to their code.
        for (auto function = LLVMGetFirstFunction(module); function; function = LLVMGetNextFunction(function))
        {
            if (LLVMIsDeclaration(function) || LLVMGetLinkage(function) != LLVMExternalLinkage) continue;
            std::size_t length = 0;
            const auto name = LLVMGetValueName2(function, &length);
            if (std::string_view(name, length) != entry) LLVMSetLinkage(function, LLVMInternalLinkage);
        }
        auto options = LLVMCreatePassBuilderOptions();
        auto error = LLVMRunPasses(module, "globaldce", nullptr, options);
        LLVMDisposePassBuilderOptions(options);
        if (error)
        {
            LLVMDisposeModule(module);
            LLVMContextDispose(context);
            check(error);
        }
    }
    auto image = std::make_shared<ImageStorage>(state,
        LLVMOrcJITDylibCreateResourceTracker(LLVMOrcLLJITGetMainJITDylib(state->jit)));
    auto safe_context = LLVMOrcCreateNewThreadSafeContextFromLLVMContext(context);
    auto thread_safe_module = LLVMOrcCreateNewThreadSafeModule(module, safe_context);
    LLVMOrcDisposeThreadSafeContext(safe_context);
    {
        profile::Stage stage("jit: add IR module");
        check(LLVMOrcLLJITAddLLVMIRModuleWithRT(state->jit, image->tracker, thread_safe_module));
    }
    return find_entry(entry, std::move(image));
}

NativeJit::Image NativeJit::load_object(std::string_view object, std::string_view entry)
{
    std::lock_guard operation(jit_mutex());
    {
        std::lock_guard lock(state->diagnostics_mutex);
        state->diagnostics.clear();
    }
    auto *input = LLVMCreateMemoryBufferWithMemoryRangeCopy(object.data(), object.size(), "maindo-commands");
    auto image = std::make_shared<ImageStorage>(state,
        LLVMOrcJITDylibCreateResourceTracker(LLVMOrcLLJITGetMainJITDylib(state->jit)));
    profile::Stage stage("jit: add object file");
    check(LLVMOrcLLJITAddObjectFileWithRT(state->jit, image->tracker, input));
    return find_entry(entry, std::move(image));
}

NativeJit::Image NativeJit::find_entry(std::string_view entry, std::shared_ptr<void> image)
{
    profile::Stage stage("jit: lookup entry");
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
