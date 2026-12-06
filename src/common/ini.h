#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <string>

namespace asyncshader::ini
{
    inline std::wstring GetGameDirectory()
    {
        std::wstring buf(MAX_PATH * 4, L'\0');
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size() - 1));
        buf.resize(len);
        const std::size_t slash = buf.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            buf.resize(slash);
        }
        return buf;
    }

    inline std::wstring GetPluginIniPath(const wchar_t* iniFileName)
    {
        return GetGameDirectory() + L"\\Data\\SKSE\\Plugins\\" + iniFileName;
    }

    inline int ReadInt(const std::wstring& path, const wchar_t* section, const wchar_t* key, int defaultValue)
    {
        return static_cast<int>(GetPrivateProfileIntW(section, key, defaultValue, path.c_str()));
    }

    inline bool ReadBool(const std::wstring& path, const wchar_t* section, const wchar_t* key, bool defaultValue)
    {
        return ReadInt(path, section, key, defaultValue ? 1 : 0) != 0;
    }
}  // namespace asyncshader::ini
