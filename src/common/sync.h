#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace asyncshader::sync
{
    class SrwExclusiveGuard
    {
    public:
        explicit SrwExclusiveGuard(SRWLOCK& lock) noexcept : m_lock(&lock)
        {
            AcquireSRWLockExclusive(m_lock);
        }
        ~SrwExclusiveGuard()
        {
            if (m_lock) ReleaseSRWLockExclusive(m_lock);
        }
        SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
        SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;

        void Unlock() noexcept
        {
            if (m_lock) {
                ReleaseSRWLockExclusive(m_lock);
                m_lock = nullptr;
            }
        }

    private:
        SRWLOCK* m_lock = nullptr;
    };

    class SrwSharedGuard
    {
    public:
        explicit SrwSharedGuard(SRWLOCK& lock) noexcept : m_lock(&lock)
        {
            AcquireSRWLockShared(m_lock);
        }
        ~SrwSharedGuard()
        {
            if (m_lock) ReleaseSRWLockShared(m_lock);
        }
        SrwSharedGuard(const SrwSharedGuard&) = delete;
        SrwSharedGuard& operator=(const SrwSharedGuard&) = delete;

        void Unlock() noexcept
        {
            if (m_lock) {
                ReleaseSRWLockShared(m_lock);
                m_lock = nullptr;
            }
        }

    private:
        SRWLOCK* m_lock = nullptr;
    };
}  // namespace asyncshader::sync
