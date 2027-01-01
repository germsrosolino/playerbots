#ifndef PLAYERBOT_LINUX_MEMORY_SAMPLE_H
#define PLAYERBOT_LINUX_MEMORY_SAMPLE_H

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
        // KiB, except allocator fields (bytes). -1 means unavailable.
        int64_t rssKiB = -1, anonKiB = -1, fileKiB = -1, swapKiB = -1;
        int64_t heapArenaBytes = -1, heapUsedBytes = -1, heapFreeBytes = -1, heapMmapBytes = -1;

        static LinuxMemorySample Read()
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
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 33)
            // mallinfo() uses 32-bit fields; it silently overflows on this realm.
            const auto heap = mallinfo2();
            sample.heapArenaBytes = heap.arena;
            sample.heapUsedBytes = heap.uordblks;
            sample.heapFreeBytes = heap.fordblks;
            sample.heapMmapBytes = heap.hblkhd;
#endif
#endif
#endif
            return sample;
        }
    };
}
#endif
