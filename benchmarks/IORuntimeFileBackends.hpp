/// @file IORuntimeFileBackends.hpp
/// @brief File benchmark modes provided by the target platform.
#pragma once

#include <NGIN/IO/Runtime.hpp>

#include <array>
#include <iostream>

namespace NGIN::Benchmarks
{
    inline auto FileBackendPreferences()
    {
        using Preference = IO::Runtime::FileBackendPreference;
#if defined(__linux__) || defined(_WIN32)
        // Keep native mandatory on platforms that compile a native backend.
        return std::array {Preference::Native, Preference::Fallback};
#else
        std::cout << "SKIP native file backend unavailable on this platform\n";
        return std::array {Preference::Fallback};
#endif
    }
}// namespace NGIN::Benchmarks
