#ifndef PLAYERBOT_LINUX_MEMORY_SAMPLE_H
#define PLAYERBOT_LINUX_MEMORY_SAMPLE_H

#include <algorithm>
#include <chrono>
#include <limits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#if defined(__linux__) && defined(__GLIBC__)
#include <malloc.h>
#endif

namespace ai
{
    struct LinuxMemorySample
    {
        // Process memory in KiB; allocator sizes in bytes, counts and timing named explicitly.
        // -1 means unavailable.
        int64_t rssKiB = -1, anonKiB = -1, fileKiB = -1, swapKiB = -1;
        int64_t heapArenaBytes = -1, heapUsedBytes = -1, heapFreeBytes = -1, heapMmapBytes = -1;
        int64_t heapFreeChunks = -1, heapFastbinChunks = -1, heapFastbinBytes = -1;
        int64_t heapMainTopBytes = -1, heapMmapRegions = -1;
        int64_t heapSampleUs = -1;

        // malloc_info reports arena/bin statistics without trimming or changing allocator policy.
        static constexpr bool SupportsAllocatorSnapshot()
        {
#if defined(__linux__) && defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 10)
            return true;
#endif
#endif
            return false;
        }

        // A log of separately framed XML snapshots, not a single XML document.
        // Call at a low cadence: allocator statistics briefly acquire arena locks.
        static bool WriteAllocatorSnapshot(FILE* file, int64_t unixSeconds, int64_t uptimeMs)
        {
#if defined(__linux__) && defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 10)
            if (!file || std::fprintf(file, "<!-- allocator snapshot unix_s=%lld uptime_ms=%lld -->\n",
                    static_cast<long long>(unixSeconds), static_cast<long long>(uptimeMs)) < 0)
                return false;
            const auto start = std::chrono::steady_clock::now();
            const int result = malloc_info(0, file);
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - start).count();
            const bool footer = std::fprintf(file, "\n<!-- allocator snapshot end result=%d duration_us=%lld -->\n",
                result, static_cast<long long>(elapsed)) >= 0;
            return result == 0 && footer && !std::ferror(file);
#endif
#endif
            (void)file;
            (void)unixSeconds;
            (void)uptimeMs;
            return false;
        }

        // Reading /proc is cheap and must never acquire allocator arena locks
        // through mallinfo2/malloc_info on the world update path.
        static LinuxMemorySample ReadProcess()
        {
            LinuxMemorySample sample;
#if defined(__linux__)
            if (FILE* file = std::fopen("/proc/self/status", "r"))
            {
                char line[256];
                unsigned long long value;
                while (std::fgets(line, sizeof(line), file))
                {
                    if (std::sscanf(line, "VmRSS: %llu kB", &value) == 1)
                        sample.rssKiB = value;
                    else if (std::sscanf(line, "RssAnon: %llu kB", &value) == 1)
                        sample.anonKiB = value;
                    else if (std::sscanf(line, "RssFile: %llu kB", &value) == 1)
                        sample.fileKiB = value;
                    else if (std::sscanf(line, "VmSwap: %llu kB", &value) == 1)
                        sample.swapKiB = value;
                }
                std::fclose(file);
            }
#endif
            return sample;
        }

        // Available memory in the Linux guest, limited by a finite cgroup v2
        // budget (credit inactive file cache as reclaimable). -1 = unavailable.
        static int64_t ReadAvailableMemoryKiB()
        {
            int64_t available = -1;
#if defined(__linux__)
            if (FILE* file = std::fopen("/proc/meminfo", "r"))
            {
                char line[256];
                unsigned long long value;
                while (std::fgets(line, sizeof(line), file))
                    if (std::sscanf(line, "MemAvailable: %llu kB", &value) == 1)
                    {
                        available = static_cast<int64_t>(value);
                        break;
                    }
                std::fclose(file);
            }
            // Docker cgroup v2 mount is rooted in the container's cgroup.
            // If unavailable or unlimited, retain the guest measurement.
            const auto readBytes = [](const char* path) -> int64_t
            {
                FILE* file = std::fopen(path, "r");
                if (!file)
                    return -1;
                unsigned long long bytes = 0;
                const bool valid = std::fscanf(file, "%llu", &bytes) == 1 &&
                    bytes <= static_cast<unsigned long long>(std::numeric_limits<int64_t>::max());
                std::fclose(file);
                return valid ? static_cast<int64_t>(bytes) : -1;
            };
            const int64_t limit = readBytes("/sys/fs/cgroup/memory.max");
            const int64_t current = limit >= 0 ? readBytes("/sys/fs/cgroup/memory.current") : -1;
            if (limit >= 0 && current >= 0)
            {
                int64_t inactive = 0;
                if (FILE* file = std::fopen("/sys/fs/cgroup/memory.stat", "r"))
                {
                    char line[256];
                    unsigned long long value;
                    while (std::fgets(line, sizeof(line), file))
                        if (std::sscanf(line, "inactive_file %llu", &value) == 1)
                        {
                            if (value <= static_cast<unsigned long long>(current))
                                inactive = static_cast<int64_t>(value);
                            break;
                        }
                    std::fclose(file);
                }
                const int64_t headroom = std::max<int64_t>(0, limit - (current - inactive)) / 1024;
                available = available < 0 ? headroom : std::min(available, headroom);
            }
#endif
            return available;
        }

        static constexpr bool SupportsAllocatorCounters()
        {
#if defined(__linux__) && defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 33)
            return true;
#endif
#endif
            return false;
        }

        // These calls are for the single allocator worker only.
        static LinuxMemorySample ReadAllocator()
        {
            LinuxMemorySample sample;
#if defined(__linux__) && defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 33)
            // mallinfo() uses 32-bit fields; it silently overflows on this realm.
            const auto start = std::chrono::steady_clock::now();
            const auto heap = mallinfo2();
            sample.heapSampleUs = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - start).count();
            sample.heapArenaBytes = heap.arena;
            sample.heapUsedBytes = heap.uordblks;
            sample.heapFreeBytes = heap.fordblks;
            sample.heapMmapBytes = heap.hblkhd;
            sample.heapFreeChunks = heap.ordblks;
            sample.heapFastbinChunks = heap.smblks;
            sample.heapFastbinBytes = heap.fsmblks;
            sample.heapMainTopBytes = heap.keepcost;
            sample.heapMmapRegions = heap.hblks;
#endif
#endif
            return sample;
        }

        static constexpr bool SupportsTrim() { return SupportsAllocatorCounters(); }

        // Only called by the single allocator worker after measuring and logging.
        static int TrimAllocator()
        {
#if defined(__linux__) && defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 33)
            return malloc_trim(0);
#endif
#endif
            return -1;
        }
    };
}
#endif
