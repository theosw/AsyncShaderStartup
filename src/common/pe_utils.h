#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <iterator>
#include <string>

namespace asyncshader::pe
{
    inline HMODULE ModuleFromAddress(const void* addr) noexcept
    {
        if (!addr) return nullptr;
        HMODULE mod = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                static_cast<LPCWSTR>(addr), &mod)) {
            return nullptr;
        }
        return mod;
    }

    inline std::string DescribeAddressModule(const void* addr)
    {
        HMODULE mod = ModuleFromAddress(addr);
        if (!mod) return "<unknown>";
        wchar_t path[MAX_PATH * 4]{};
        const DWORD len = GetModuleFileNameW(mod, path, static_cast<DWORD>(std::size(path) - 1));
        if (len == 0) return "<unknown>";
        const wchar_t* base = path;
        for (DWORD i = 0; i < len; ++i) {
            if (path[i] == L'\\' || path[i] == L'/') base = path + i + 1;
        }
        char utf8[MAX_PATH * 2]{};
        const int n = WideCharToMultiByte(CP_UTF8, 0, base, -1, utf8, static_cast<int>(std::size(utf8)), nullptr, nullptr);
        return n > 0 ? std::string(utf8) : "<unknown>";
    }
}  // namespace asyncshader::pe
