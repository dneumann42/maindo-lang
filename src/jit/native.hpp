#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>

namespace maindo
{
void emit_native_object(std::string_view ir, const std::filesystem::path &output, bool optimize);

// All images use one linker namespace. The compiler gives published images
// unique symbol names so subsequent images can link directly to their code.
class NativeJit
{
public:
    NativeJit();
    ~NativeJit();
    NativeJit(const NativeJit &) = delete;
    NativeJit &operator=(const NativeJit &) = delete;

    struct Image
    {
        std::uintptr_t entry;
        std::shared_ptr<void> storage;
    };

    Image compile(std::string_view ir, std::string_view entry, bool isolated = false);

    // Loads object code from memory that the caller has already read and checked.
    Image load_object(std::string_view object, std::string_view entry);

private:
    Image find_entry(std::string_view entry, std::shared_ptr<void> image);
    struct State;
    std::shared_ptr<State> state;
};
}
