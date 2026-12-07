#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace asyncshader::compiler_cache
{
    struct BlobKey
    {
        std::array<std::uint8_t, 32> bytes{};

        bool operator==(const BlobKey& o) const noexcept
        {
            return bytes == o.bytes;
        }
    };

    struct BlobKeyHash
    {
        std::size_t operator()(const BlobKey& k) const noexcept;
    };

    struct CacheLimits
    {
        std::uint32_t maxEntries = 8192;
        std::uint32_t maxCacheMB = 64;
        std::uint32_t maxSingleBlobBytes = 4u << 20;
    };

    struct CacheStats
    {
        std::size_t preloadedEntries = 0;
        std::size_t savedEntries = 0;
        std::uint64_t hits = 0;
        std::uint64_t misses = 0;
        std::uint64_t checks = 0;
        std::uint64_t mismatches = 0;
        std::uint64_t skippedLimit = 0;
        bool active = false;
        bool dirty = false;
    };

    class BlobDiskCache
    {
    public:
        BlobDiskCache() = default;

        void Initialize(
            const std::wstring& cacheFilePath,
            const std::array<std::uint8_t, 32>& compilerSha256,
            const CacheLimits& limits);

        bool IsActive() const noexcept { return m_active.load(std::memory_order_acquire); }

        bool Lookup(const BlobKey& key, std::vector<std::uint8_t>& outBytes);
        bool Insert(const BlobKey& key, std::vector<std::uint8_t> bytes);

        void RecordHit() noexcept { m_hits.fetch_add(1, std::memory_order_relaxed); }
        std::uint64_t NextHitNumber() noexcept { return m_hits.fetch_add(1, std::memory_order_relaxed) + 1u; }
        void RecordMiss() noexcept { m_misses.fetch_add(1, std::memory_order_relaxed); }
        void RecordCheck() noexcept { m_checks.fetch_add(1, std::memory_order_relaxed); }

        // Returns true on the first mismatch that transitions active -> false.
        bool QuarantineOnMismatch();

        // Atomically writes dirty entries to disk while keeping the cache active in RAM.
        CacheStats FlushDirtyToDisk();

        // Disables caching, atomically writes dirty entries if 0 mismatches, and releases all RAM.
        CacheStats FlushAndClear();
        CacheStats GetStats() noexcept;

    private:
        bool LoadFromDiskLocked();
        std::size_t SaveToDiskLocked();

        SRWLOCK m_lock = SRWLOCK_INIT;
        std::wstring m_cachePath;
        std::array<std::uint8_t, 32> m_compilerSha{};
        CacheLimits m_limits{};
        std::uint64_t m_maxPayloadBytes = 64ull * 1024ull * 1024ull;
        std::uint64_t m_totalPayloadBytes = 0;
        std::unordered_map<BlobKey, std::vector<std::uint8_t>, BlobKeyHash> m_map;

        std::atomic<bool> m_active{ false };
        bool m_quarantined = false;
        bool m_dirty = false;
        std::size_t m_preloaded = 0;
        std::size_t m_saved = 0;

        std::atomic<std::uint64_t> m_hits{ 0 };
        std::atomic<std::uint64_t> m_misses{ 0 };
        std::atomic<std::uint64_t> m_checks{ 0 };
        std::atomic<std::uint64_t> m_mismatches{ 0 };
        std::atomic<std::uint64_t> m_skippedLimit{ 0 };
    };
}  // namespace asyncshader::compiler_cache
