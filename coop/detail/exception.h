#pragma once

#include <cstdio>
#include <exception>

namespace coop::detail
{

// Detached work has no caller to receive an exception. Report it at the containment boundary
// while the current exception is still active; callers with a result retain their own failure path.
//
inline void ReportUnhandledException(char const* operation) noexcept
{
    try
    {
        throw;
    }
    catch (std::exception const& error)
    {
        std::fprintf(stderr, "coop: %s threw: %s\n", operation, error.what());
    }
    catch (...)
    {
        std::fprintf(stderr, "coop: %s threw a non-standard exception\n", operation);
    }
}

} // namespace coop::detail
