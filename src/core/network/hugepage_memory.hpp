#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <iostream>

#if defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

namespace network {

enum class HugepageSize {
    DEFAULT_2MB,
    PAGE_1GB,
    STANDARD_4KB
};

class HugepageMemory {
public:
    static void* allocate(size_t size, HugepageSize page_size = HugepageSize::DEFAULT_2MB) {
        // Align to page size boundary
        size_t page_bytes = 2 * 1024 * 1024; // 2MB default
        if (page_size == HugepageSize::PAGE_1GB) {
            page_bytes = 1024 * 1024 * 1024;
        } else if (page_size == HugepageSize::STANDARD_4KB) {
            page_bytes = 4096;
        }

        size_t alloc_size = (size + page_bytes - 1) & ~(page_bytes - 1);

#if defined(__linux__)
        int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE;
        if (page_size == HugepageSize::DEFAULT_2MB) {
            flags |= MAP_HUGETLB;
        } else if (page_size == HugepageSize::PAGE_1GB) {
            // MAP_HUGE_1GB = 30 << MAP_HUGE_SHIFT
            flags |= MAP_HUGETLB | (30 << 26);
        }

        void* ptr = mmap(nullptr, alloc_size, PROT_READ | PROT_WRITE, flags, -1, 0);
        if (ptr == MAP_FAILED) {
            // Fallback to standard mmap if hugepages not configured on system
            ptr = mmap(nullptr, alloc_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
            if (ptr == MAP_FAILED) {
                return nullptr;
            }
        }

        // Lock memory to prevent swapping and page faults
        mlock(ptr, alloc_size);
        return ptr;

#elif defined(_WIN32)
        // Large-page support on Windows (requires SeLockMemoryPrivilege)
        HANDLE token;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
            TOKEN_PRIVILEGES tp;
            LookupPrivilegeValue(NULL, SE_LOCK_MEMORY_NAME, &tp.Privileges[0].Luid);
            tp.PrivilegeCount = 1;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            AdjustTokenPrivileges(token, FALSE, &tp, 0, NULL, 0);
            CloseHandle(token);
        }

        void* ptr = nullptr;
        if (page_size != HugepageSize::STANDARD_4KB) {
            ptr = VirtualAlloc(NULL, alloc_size, MEM_COMMIT | MEM_RESERVE | MEM_LARGE_PAGES, PAGE_READWRITE);
        }
        if (!ptr) {
            ptr = VirtualAlloc(NULL, alloc_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        }
        if (ptr) {
            VirtualLock(ptr, alloc_size);
        }
        return ptr;
#else
        void* ptr = nullptr;
        if (posix_memalign(&ptr, page_bytes, alloc_size) != 0) {
            return nullptr;
        }
        return ptr;
#endif
    }

    static void deallocate(void* ptr, size_t size, HugepageSize page_size = HugepageSize::DEFAULT_2MB) {
        if (!ptr) return;

        size_t page_bytes = (page_size == HugepageSize::PAGE_1GB) ? (1024 * 1024 * 1024) :
                            (page_size == HugepageSize::DEFAULT_2MB) ? (2 * 1024 * 1024) : 4096;
        size_t alloc_size = (size + page_bytes - 1) & ~(page_bytes - 1);

#if defined(__linux__)
        munlock(ptr, alloc_size);
        munmap(ptr, alloc_size);
#elif defined(_WIN32)
        VirtualUnlock(ptr, alloc_size);
        VirtualFree(ptr, 0, MEM_RELEASE);
#else
        free(ptr);
#endif
    }
};

} // namespace network
