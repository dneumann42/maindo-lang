#pragma once

#include <shared_mutex>

namespace maindo::class_detail
{
// Type and capability checks can resolve other methods recursively. Hold
// one shared lock for the entire lookup so every nested read sees stable tables.
class MethodReadLock
{
public:
    MethodReadLock();
    ~MethodReadLock();
    MethodReadLock(const MethodReadLock &) = delete;
    MethodReadLock &operator=(const MethodReadLock &) = delete;

private:
    std::shared_lock<std::shared_mutex> lock;
};
}
