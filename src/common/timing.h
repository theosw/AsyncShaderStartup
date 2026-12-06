#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdint>

namespace asyncshader::timing
{
    inline std::uint64_t QpcFrequency() noexcept
    {
        static const std::uint64_t freq = []() noexcept {
            LARGE_INTEGER f{};
            QueryPerformanceFrequency(&f);
            return f.QuadPart > 0 ? static_cast<std::uint64_t>(f.QuadPart) : 1ull;
        }();
        return freq;
    }

    inline std::uint64_t NowNs() noexcept
    {
        LARGE_INTEGER t{};
        QueryPerformanceCounter(&t);
        const std::uint64_t ticks = static_cast<std::uint64_t>(t.QuadPart);
        const std::uint64_t freq = QpcFrequency();
        return (ticks / freq) * 1000000000ull + (ticks % freq) * 1000000000ull / freq;
    }
}  // namespace asyncshader::timing
