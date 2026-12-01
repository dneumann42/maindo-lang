#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

namespace maindo
{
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

    Image compile(std::string_view ir, std::string_view entry);

private:
    struct State;
    std::shared_ptr<State> state;
};
}
