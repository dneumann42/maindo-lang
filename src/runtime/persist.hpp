#pragma once

#include "../runtime.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace maindo::persist
{
// Save and restore any Maindo value, including closures, as a binary
// document. The options record may hold:
//   :run-min      a homogeneous list at least this long is stored raw
//   :blob-min     a string at least this long is stored in its own section
//   :named        a record of dotted names bound to modules, functions,
//                 classes, and generics; unnamed callables need this
//   :reconstruct  a callable that rebuilds placeholder records
//   :raw          keep placeholders instead of reconstructing them
// File layout: magic MDP1, a tagged value tree, raw run and blob sections,
// a symbol table, then a footer directory with per-section offsets, sizes,
// element counts, and min/max statistics, so runs load and query without
// walking the tree.
std::string encode(const Object &value, const Object &options);
Object decode(std::string_view bytes, const Object &options);
void save(const Object &value, const std::string &path, const Object &options);
Object load(const std::string &path, const Object &options);

// Opened documents answer queries per section.
std::int64_t open(const std::string &path);
Object describe(std::int64_t handle);
// Options may hold :start, :count (a window of a run or blob) and
// :reconstruct and :raw as above.
Object fetch(std::int64_t handle, std::int64_t section, const Object &options);
bool close(std::int64_t handle);
}
