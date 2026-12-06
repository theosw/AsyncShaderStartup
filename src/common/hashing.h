#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace asyncshader::hash
{
    inline const std::array<std::uint32_t, 256>& Crc32Table() noexcept
    {
        static const std::array<std::uint32_t, 256> tbl = []() noexcept {
            std::array<std::uint32_t, 256> t{};
            for (std::uint32_t i = 0; i < 256; ++i) {
                std::uint32_t c = i;
                for (int j = 0; j < 8; ++j) {
                    c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                }
                t[i] = c;
            }
            return t;
        }();
        return tbl;
    }

    inline std::uint32_t Crc32(const void* data, std::size_t len, std::uint32_t seed = 0) noexcept
    {
        const auto& tbl = Crc32Table();
        const auto* p = static_cast<const std::uint8_t*>(data);
        std::uint32_t c = seed ^ 0xFFFFFFFFu;
        for (std::size_t i = 0; i < len; ++i) {
            c = tbl[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
        }
        return c ^ 0xFFFFFFFFu;
    }

    // Shared process-wide SHA-256 CNG algorithm handle (thread-safe for concurrent BCryptCreateHash calls;
    // intentionally kept open for process lifetime to avoid per-shader provider open/close overhead).
    inline BCRYPT_ALG_HANDLE SharedSha256Algorithm() noexcept
    {
        static BCRYPT_ALG_HANDLE s_alg = []() noexcept -> BCRYPT_ALG_HANDLE {
            BCRYPT_ALG_HANDLE h = nullptr;
            if (BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
                return nullptr;
            }
            return h;
        }();
        return s_alg;
    }

    class Sha256Hasher
    {
    public:
        Sha256Hasher() = default;
        ~Sha256Hasher()
        {
            Reset();
        }
        Sha256Hasher(const Sha256Hasher&) = delete;
        Sha256Hasher& operator=(const Sha256Hasher&) = delete;

        bool Begin() noexcept
        {
            Reset();
            BCRYPT_ALG_HANDLE alg = SharedSha256Algorithm();
            if (!alg) return false;
            if (BCryptCreateHash(alg, &m_hash, nullptr, 0, nullptr, 0, 0) < 0) {
                m_hash = nullptr;
                return false;
            }
            return true;
        }

        bool Update(const void* data, std::size_t len) noexcept
        {
            if (!m_hash) return false;
            if (len == 0) return true;
            if (!data) return false;
            const auto* p = static_cast<const std::uint8_t*>(data);
            std::size_t off = 0;
            while (off < len) {
                const ULONG chunk = static_cast<ULONG>((len - off > 0x40000000ull) ? 0x40000000ull : (len - off));
                if (BCryptHashData(m_hash, const_cast<PUCHAR>(p + off), chunk, 0) < 0) {
                    return false;
                }
                off += chunk;
            }
            return true;
        }

        bool UpdateU32(std::uint32_t v) noexcept { return Update(&v, sizeof(v)); }
        bool UpdateU64(std::uint64_t v) noexcept { return Update(&v, sizeof(v)); }

        bool UpdateLengthPrefixedString(const char* s) noexcept
        {
            if (!s) {
                return UpdateU32(0xFFFFFFFFu);
            }
            const std::size_t len = std::strlen(s);
            if (len > 0x7FFFFFFFu) return false;
            if (!UpdateU32(static_cast<std::uint32_t>(len))) return false;
            return Update(s, len);
        }

        bool Finish(std::array<std::uint8_t, 32>& out) noexcept
        {
            if (!m_hash) return false;
            const bool ok = BCryptFinishHash(m_hash, out.data(), static_cast<ULONG>(out.size()), 0) >= 0;
            Reset();
            return ok;
        }

    private:
        void Reset() noexcept
        {
            if (m_hash) {
                BCryptDestroyHash(m_hash);
                m_hash = nullptr;
            }
        }

        BCRYPT_HASH_HANDLE m_hash = nullptr;
    };

    inline bool FileSha256(const std::wstring& path, std::array<std::uint8_t, 32>& out)
    {
        out.fill(0);
        HANDLE h = CreateFileW(
            path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;

        Sha256Hasher hasher;
        bool ok = hasher.Begin();
        if (ok) {
            std::vector<std::uint8_t> buf(65536);
            for (;;) {
                DWORD got = 0;
                if (!ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
                    ok = false;
                    break;
                }
                if (got == 0) {
                    break;  // confirmed EOF
                }
                if (!hasher.Update(buf.data(), got)) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                ok = hasher.Finish(out);
            }
        }
        CloseHandle(h);
        return ok;
    }

    inline std::string Hex32(const std::array<std::uint8_t, 32>& a)
    {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string s(64, '0');
        for (std::size_t i = 0; i < 32; ++i) {
            s[i * 2] = kHex[a[i] >> 4];
            s[i * 2 + 1] = kHex[a[i] & 0xFu];
        }
        return s;
    }
}  // namespace asyncshader::hash
