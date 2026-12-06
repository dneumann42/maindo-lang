#include "state.hpp"

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <dlfcn.h>
#include <memory>
#include <mutex>
#include <unordered_map>

static_assert(sizeof(void *) == 8 && sizeof(long) == 8 && sizeof(std::size_t) == 8 &&
              sizeof(int) == 4);

using namespace maindo;
using namespace maindo::runtime_detail;

namespace
{
// Successful libraries stay open while their addresses can be called.
std::mutex load_mutex;
std::unordered_map<std::string, void *> loaded_libraries;
thread_local int foreign_errno = 0;

void *load_library(const char *library)
{
    {
        std::lock_guard lock(load_mutex);
        if (auto found = loaded_libraries.find(library); found != loaded_libraries.end())
            return found->second;
    }
    // Constructors can run during dlopen. Keep them outside the cache lock.
    void *handle = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    if (!handle)
        throw std::runtime_error(std::string{"cannot load library: "} + library + ": " + dlerror());
    auto close = [](void *value) { dlclose(value); };
    std::unique_ptr<void, decltype(close)> pending(handle, close);
    std::lock_guard lock(load_mutex);
    const auto [entry, inserted] = loaded_libraries.emplace(library, handle);
    if (inserted) pending.release();
    return entry->second;
}
}

extern "C" void *md_ffi_address(void **slot, const char *library, const char *symbol)
{
    std::atomic_ref<void *> cached(*slot);
    if (void *address = cached.load(std::memory_order_acquire)) return address;

    const int previous_errno = errno;
    void *scope = *library ? load_library(library) : RTLD_DEFAULT;
    dlerror();
    void *address = dlsym(scope, symbol);
    if (const char *error = dlerror())
        throw std::runtime_error(std::string{"unknown foreign symbol: "} + symbol + ": " + error);
    if (!address)
        throw std::runtime_error(std::string{"foreign symbol has a null address: "} + symbol);
    void *expected = nullptr;
    if (!cached.compare_exchange_strong(expected, address, std::memory_order_acq_rel))
        address = expected;
    errno = previous_errno;
    return address;
}

extern "C" void md_ffi_save_errno() noexcept { foreign_errno = errno; }

namespace maindo
{
int ffi_errno() noexcept { return foreign_errno; }
}
// The argument conversions read a Maindo number without taking its box, so
// the lowering can release every argument box once the call has returned.

extern "C" std::int64_t md_ffi_integer(Box *value)
{
    Object scratch;
    const auto &held = inspect(value, scratch);
    if (const auto *number = held.get_if<Int>()) return number->value;
    throw std::runtime_error("a foreign call expects an integer for this argument");
}

extern "C" double md_ffi_real(Box *value)
{
    Object scratch;
    const auto &held = inspect(value, scratch);
    if (const auto *number = held.get_if<Real>()) return number->value;
    if (const auto *whole = held.get_if<Int>()) return static_cast<double>(whole->value);
    throw std::runtime_error("a foreign call expects a number for this argument");
}

extern "C" float md_ffi_float(Box *value) { return static_cast<float>(md_ffi_real(value)); }

extern "C" Box *md_ffi_box_float(float value) { return temporary(Real{value}); }

// A String copy with a trailing null byte. The box owns it until the
// lowering drops it after the call. It also gives an immediate (short)
// string, which has no storage of its own, a backing buffer.
extern "C" Box *md_ffi_temp_text(Box *value, bool c_string)
{
    Object scratch;
    const auto &held = inspect(value, scratch);
    const auto *text = held.get_if<String>();
    if (!text) throw std::runtime_error("a foreign call expects a String for this argument");
    if (c_string && text->text.find('\0') != std::string::npos)
        throw std::runtime_error("a foreign C string cannot contain a null byte");
    std::string copy = text->text;
    copy.push_back('\0');
    return box(String{std::move(copy)});
}

extern "C" const char *md_ffi_text_data(Box *value)
{
    return value->value.get_if<String>()->text.c_str();
}

// The bytes before the trailing null.
extern "C" std::int64_t md_ffi_text_size(Box *value)
{
    const auto *text = value->value.get_if<String>();
    return static_cast<std::int64_t>(text->text.size()) - 1;
}

// Results that arrive as char* become owned Strings here, so no C-allocated
// memory outlives the conversion. An owned result is freed after its copy.

extern "C" Box *md_ffi_borrow_text(const char *text)
{
    if (!text) return box(Nothing{});
    return box(String{std::string(text)});
}

extern "C" Box *md_ffi_take_text(char *text)
{
    if (!text) return box(Nothing{});
    const std::unique_ptr<char, decltype(&std::free)> owned(text, std::free);
    return box(String{std::string(owned.get())});
}
