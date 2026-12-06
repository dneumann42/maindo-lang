#pragma once

#include <cstdint>

// Stage profiling for the compiler itself. Inactive unless the environment
// asks for it: MAINDO_PROFILE=1 prints a per-stage table on stderr when the
// process exits, and MAINDO_PROFILE_JSON=path writes a Chrome trace that
// tools such as Perfetto display as a nested timeline. Stages nest; the table
// reports total time including nested stages and self time excluding them.
namespace maindo::profile
{
class Stage
{
public:
    explicit Stage(const char *stage_name);
    ~Stage();
    Stage(const Stage &) = delete;
    Stage &operator=(const Stage &) = delete;

private:
    const char *name;
    std::uint64_t start = 0;
    std::uint64_t children = 0;
    Stage *parent;
    bool active;
};

bool enabled();
// Writes the pending report and trace events and clears them. Runs at process
// exit; call it earlier to see progress in long compilations.
void dump();
}
