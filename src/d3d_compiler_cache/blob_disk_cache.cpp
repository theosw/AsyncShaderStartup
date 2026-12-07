#include "d3d_compiler_cache/blob_disk_cache.h"

#include "common/hashing.h"
#include "common/sync.h"

#include <algorithm>
#include <cstring>
#include <unordered_set>

namespace asyncshader::compiler_cache
{
    namespace
    {
        struct DiskHeader
        {
            char magic[8];
            std::uint32_t version;
            std::uint32_t entryCount;
            std::uint64_t payloadBytes;
            std::uint32_t indexCrc32;
            std::uint32_t payloadCrc32;
            std::uint8_t compilerSha256[32];
        };

        struct DiskEntry
        {
            std::uint8_t key[32];
            std::uint64_t offset;
            std::uint32_t length;
            std::uint32_t reserved;
        };

        static_assert(sizeof(DiskHeader) == 64);
        static_assert(sizeof(DiskEntry) == 48);

        bool ReadAll(HANDLE h, void* dst, std::size_t total) noexcept
        {
            std::size_t done = 0;
            while (done < total) {
                const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(total - done, 32u << 20));
                DWORD got = 0;
                if (!ReadFile(h, static_cast<std::uint8_t*>(dst) + done, chunk, &got, nullptr) || got == 0) {
                    return false;
                }
                done += got;
            }
            return true;
        }

        bool WriteAll(HANDLE h, const void* src, std::size_t total) noexcept
        {
            std::size_t done = 0;
            while (done < total) {
                const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(total - done, 32u << 20));
                DWORD written = 0;
                if (!WriteFile(h, static_cast<const std::uint8_t*>(src) + done, chunk, &written, nullptr) ||
                    written != chunk) {
                    return false;
                }
                done += written;
            }
            return true;
        }
    }  // namespace

    std::size_t BlobKeyHash::operator()(const BlobKey& k) const noexcept
    {
        std::uint64_t a = 0;
        std::uint64_t b = 0;
        std::memcpy(&a, k.bytes.data(), 8);
        std::memcpy(&b, k.bytes.data() + 8, 8);
        return static_cast<std::size_t>(a ^ (b * 0x9E3779B97F4A7C15ull));
    }

    void BlobDiskCache::Initialize(
        const std::wstring& cacheFilePath,
        const std::array<std::uint8_t, 32>& compilerSha256,
        const CacheLimits& limits)
    {
        sync::SrwExclusiveGuard guard(m_lock);
        m_cachePath = cacheFilePath;
        m_compilerSha = compilerSha256;
        m_limits = limits;
        m_maxPayloadBytes = static_cast<std::uint64_t>(limits.maxCacheMB) * 1024ull * 1024ull;
        m_map.clear();
        m_totalPayloadBytes = 0;
        m_dirty = false;
        m_quarantined = false;
        m_preloaded = 0;
        m_saved = 0;
        m_hits.store(0, std::memory_order_relaxed);
        m_misses.store(0, std::memory_order_relaxed);
        m_checks.store(0, std::memory_order_relaxed);
        m_mismatches.store(0, std::memory_order_relaxed);
        m_skippedLimit.store(0, std::memory_order_relaxed);

        if (!m_cachePath.empty()) {
            try {
                LoadFromDiskLocked();
            } catch (...) {
                m_map.clear();
                m_totalPayloadBytes = 0;
                m_preloaded = 0;
            }
        }
        m_active.store(true, std::memory_order_release);
    }

    bool BlobDiskCache::LoadFromDiskLocked()
    {
        HANDLE h = CreateFileW(
            m_cachePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;

        bool loaded = false;
        LARGE_INTEGER fsz{};
        if (GetFileSizeEx(h, &fsz) && fsz.QuadPart >= static_cast<LONGLONG>(sizeof(DiskHeader))) {
            DiskHeader hdr{};
            if (ReadAll(h, &hdr, sizeof(hdr)) &&
                std::memcmp(hdr.magic, "ASSBC01\0", 8) == 0 &&
                hdr.version == 1u &&
                std::memcmp(hdr.compilerSha256, m_compilerSha.data(), 32) == 0 &&
                hdr.entryCount <= m_limits.maxEntries &&
                hdr.payloadBytes <= m_maxPayloadBytes) {
                const std::uint64_t indexBytes = static_cast<std::uint64_t>(hdr.entryCount) * sizeof(DiskEntry);
                const std::uint64_t expectedSize = sizeof(DiskHeader) + indexBytes + hdr.payloadBytes;
                if (expectedSize == static_cast<std::uint64_t>(fsz.QuadPart)) {
                    std::vector<DiskEntry> idx(hdr.entryCount);
                    std::vector<std::uint8_t> payload(static_cast<std::size_t>(hdr.payloadBytes));
                    bool ok = true;
                    if (indexBytes > 0) ok = ReadAll(h, idx.data(), static_cast<std::size_t>(indexBytes));
                    if (ok && hdr.payloadBytes > 0) ok = ReadAll(h, payload.data(), static_cast<std::size_t>(hdr.payloadBytes));
                    if (ok) {
                        const std::uint32_t idxCrc =
                            indexBytes > 0 ? hash::Crc32(idx.data(), static_cast<std::size_t>(indexBytes)) : 0u;
                        const std::uint32_t payCrc =
                            hdr.payloadBytes > 0 ? hash::Crc32(payload.data(), static_cast<std::size_t>(hdr.payloadBytes)) : 0u;
                        if (idxCrc == hdr.indexCrc32 && payCrc == hdr.payloadCrc32) {
                            // Validate every index entry before allocating per-entry vectors:
                            // reject out-of-bounds ranges, overlapping ranges, duplicate keys, or
                            // aggregate decoded bytes exceeding m_maxPayloadBytes.
                            std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
                            ranges.reserve(idx.size());
                            std::unordered_set<BlobKey, BlobKeyHash> seenKeys;
                            seenKeys.reserve(idx.size() + 16u);
                            std::uint64_t aggregateBytes = 0;
                            bool indexValid = true;

                            for (const DiskEntry& e : idx) {
                                if (e.length == 0 || e.length > m_limits.maxSingleBlobBytes ||
                                    e.offset > hdr.payloadBytes || e.length > (hdr.payloadBytes - e.offset)) {
                                    indexValid = false;
                                    break;
                                }
                                if (aggregateBytes > m_maxPayloadBytes - e.length) {
                                    indexValid = false;
                                    break;
                                }
                                aggregateBytes += e.length;
                                BlobKey k{};
                                std::memcpy(k.bytes.data(), e.key, 32);
                                if (!seenKeys.insert(k).second) {
                                    indexValid = false;
                                    break;
                                }
                                ranges.emplace_back(e.offset, e.offset + e.length);
                            }

                            if (indexValid && !ranges.empty()) {
                                std::sort(ranges.begin(), ranges.end());
                                for (std::size_t i = 1; i < ranges.size(); ++i) {
                                    if (ranges[i].first < ranges[i - 1].second) {
                                        indexValid = false;  // overlapping ranges rejected
                                        break;
                                    }
                                }
                            }

                            if (indexValid) {
                                m_map.reserve(static_cast<std::size_t>(hdr.entryCount) + 64u);
                                for (const DiskEntry& e : idx) {
                                    BlobKey key{};
                                    std::memcpy(key.bytes.data(), e.key, 32);
                                    std::vector<std::uint8_t> blob(
                                        payload.data() + e.offset,
                                        payload.data() + e.offset + e.length);
                                    m_map.emplace(key, std::move(blob));
                                    m_totalPayloadBytes += e.length;
                                }
                                m_preloaded = m_map.size();
                                loaded = true;
                            }
                        }
                    }
                }
            }
        }
        CloseHandle(h);
        return loaded;
    }

    bool BlobDiskCache::Lookup(const BlobKey& key, std::vector<std::uint8_t>& outBytes)
    {
        if (!m_active.load(std::memory_order_acquire)) return false;
        try {
            sync::SrwSharedGuard guard(m_lock);
            auto it = m_map.find(key);
            if (it != m_map.end()) {
                outBytes = it->second;
                return true;
            }
            return false;
        } catch (...) {
            return false;
        }
    }

    bool BlobDiskCache::Insert(const BlobKey& key, std::vector<std::uint8_t> bytes)
    {
        if (!m_active.load(std::memory_order_acquire)) return false;
        if (bytes.empty() || bytes.size() > m_limits.maxSingleBlobBytes) {
            m_skippedLimit.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        try {
            sync::SrwExclusiveGuard guard(m_lock);
            if (!m_active.load(std::memory_order_acquire) || m_quarantined) return false;
            if (m_map.find(key) != m_map.end()) return false;
            if (m_map.size() >= m_limits.maxEntries ||
                bytes.size() > m_maxPayloadBytes ||
                m_totalPayloadBytes > (m_maxPayloadBytes - bytes.size())) {
                m_skippedLimit.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            const std::size_t sz = bytes.size();
            m_map.emplace(key, std::move(bytes));
            m_totalPayloadBytes += sz;
            m_dirty = true;
            return true;
        } catch (...) {
            return false;
        }
    }

    bool BlobDiskCache::QuarantineOnMismatch()
    {
        m_mismatches.fetch_add(1, std::memory_order_relaxed);
        std::wstring pathToDelete;
        bool firstQuarantine = false;
        {
            sync::SrwExclusiveGuard guard(m_lock);
            m_active.store(false, std::memory_order_release);
            firstQuarantine = !m_quarantined;
            m_quarantined = true;
            m_dirty = false;
            pathToDelete = m_cachePath;
        }
        // Always delete on disk even if FlushAndClear already ran (prevents stale cache surviving race).
        if (!pathToDelete.empty()) {
            DeleteFileW(pathToDelete.c_str());
        }
        return firstQuarantine;
    }

    std::size_t BlobDiskCache::SaveToDiskLocked()
    {
        if (m_cachePath.empty() || !m_dirty || m_quarantined ||
            m_mismatches.load(std::memory_order_relaxed) != 0) {
            return 0;
        }

        std::vector<DiskEntry> idx;
        std::vector<std::uint8_t> payload;
        idx.reserve(m_map.size());
        payload.reserve(static_cast<std::size_t>(m_totalPayloadBytes));

        for (const auto& kv : m_map) {
            DiskEntry de{};
            std::memcpy(de.key, kv.first.bytes.data(), 32);
            de.offset = payload.size();
            de.length = static_cast<std::uint32_t>(kv.second.size());
            de.reserved = 0;
            payload.insert(payload.end(), kv.second.begin(), kv.second.end());
            idx.push_back(de);
        }

        DiskHeader hdr{};
        std::memcpy(hdr.magic, "ASSBC01\0", 8);
        hdr.version = 1u;
        hdr.entryCount = static_cast<std::uint32_t>(idx.size());
        hdr.payloadBytes = payload.size();
        hdr.indexCrc32 = idx.empty() ? 0u : hash::Crc32(idx.data(), idx.size() * sizeof(DiskEntry));
        hdr.payloadCrc32 = payload.empty() ? 0u : hash::Crc32(payload.data(), payload.size());
        std::memcpy(hdr.compilerSha256, m_compilerSha.data(), 32);

        const std::wstring tmpPath = m_cachePath + L".tmp";
        HANDLE h = CreateFileW(
            tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return 0;

        bool ok = WriteAll(h, &hdr, sizeof(hdr));
        if (ok && !idx.empty()) ok = WriteAll(h, idx.data(), idx.size() * sizeof(DiskEntry));
        if (ok && !payload.empty()) ok = WriteAll(h, payload.data(), payload.size());
        if (ok) FlushFileBuffers(h);
        CloseHandle(h);

        if (ok && MoveFileExW(tmpPath.c_str(), m_cachePath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            m_dirty = false;
            return idx.size();
        }
        DeleteFileW(tmpPath.c_str());
        return 0;
    }

    CacheStats BlobDiskCache::FlushDirtyToDisk()
    {
        CacheStats snap{};
        {
            sync::SrwExclusiveGuard guard(m_lock);
            const bool wasDirty = m_dirty;
            std::size_t saved = 0;
            try {
                saved = SaveToDiskLocked();
            } catch (...) {
                saved = 0;
            }
            if (saved > 0) {
                m_saved = saved;
            }
            snap.preloadedEntries = m_preloaded;
            snap.savedEntries = m_saved;
            snap.hits = m_hits.load(std::memory_order_relaxed);
            snap.misses = m_misses.load(std::memory_order_relaxed);
            snap.checks = m_checks.load(std::memory_order_relaxed);
            snap.mismatches = m_mismatches.load(std::memory_order_relaxed);
            snap.skippedLimit = m_skippedLimit.load(std::memory_order_relaxed);
            snap.active = m_active.load(std::memory_order_acquire);
            snap.dirty = wasDirty;
        }
        return snap;
    }

    CacheStats BlobDiskCache::FlushAndClear()
    {
        CacheStats snap{};
        std::wstring deleteIfQuarantined;
        {
            sync::SrwExclusiveGuard guard(m_lock);
            m_active.store(false, std::memory_order_release);
            const bool wasDirty = m_dirty;
            std::size_t saved = 0;
            try {
                saved = SaveToDiskLocked();
            } catch (...) {
                saved = 0;
            }
            if (m_quarantined) {
                deleteIfQuarantined = m_cachePath;
            }
            m_saved = saved;
            snap.preloadedEntries = m_preloaded;
            snap.savedEntries = saved;
            snap.hits = m_hits.load(std::memory_order_relaxed);
            snap.misses = m_misses.load(std::memory_order_relaxed);
            snap.checks = m_checks.load(std::memory_order_relaxed);
            snap.mismatches = m_mismatches.load(std::memory_order_relaxed);
            snap.skippedLimit = m_skippedLimit.load(std::memory_order_relaxed);
            snap.active = false;
            snap.dirty = wasDirty;

            m_map.clear();
            m_map.rehash(0);
            m_totalPayloadBytes = 0;
        }
        if (!deleteIfQuarantined.empty()) {
            DeleteFileW(deleteIfQuarantined.c_str());
        }
        return snap;
    }

    CacheStats BlobDiskCache::GetStats() noexcept
    {
        CacheStats snap{};
        sync::SrwSharedGuard guard(m_lock);
        snap.preloadedEntries = m_preloaded;
        snap.savedEntries = m_saved;
        snap.hits = m_hits.load(std::memory_order_relaxed);
        snap.misses = m_misses.load(std::memory_order_relaxed);
        snap.checks = m_checks.load(std::memory_order_relaxed);
        snap.mismatches = m_mismatches.load(std::memory_order_relaxed);
        snap.skippedLimit = m_skippedLimit.load(std::memory_order_relaxed);
        snap.active = m_active.load(std::memory_order_acquire);
        snap.dirty = m_dirty;
        return snap;
    }
}  // namespace asyncshader::compiler_cache
