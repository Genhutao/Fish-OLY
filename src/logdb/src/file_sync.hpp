#pragma once

#include <oly/core/result.hpp>

#include <cstdio>

namespace oly::logdb::detail {

// Flush the C stream and its file to stable storage; never publish a cursor on error.
Result<void> sync_file(std::FILE* file);

}   // namespace oly::logdb::detail
