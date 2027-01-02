#include "playerbot/LinuxMemorySample.h"
#include <cassert>
#include <string>
#include <thread>
#include <vector>

int main()
{
    const auto process = ai::LinuxMemorySample::ReadProcess();
    const auto s = ai::LinuxMemorySample::ReadAllocator();
    assert(process.heapSampleUs == -1 && process.heapArenaBytes == -1);
    assert(s.rssKiB == -1);
#if defined(__linux__)
    assert(process.rssKiB > 0);
    assert(process.anonKiB >= 0 && process.fileKiB >= 0 && process.swapKiB >= 0);
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 33)
    assert(s.heapArenaBytes >= 0 && s.heapUsedBytes >= 0);
    assert(s.heapFreeBytes >= 0 && s.heapMmapBytes >= 0);
    assert(s.heapFreeChunks >= 0 && s.heapFastbinChunks >= 0);
    assert(s.heapFastbinBytes >= 0 && s.heapMainTopBytes >= 0);
    assert(s.heapMmapRegions >= 0 && s.heapSampleUs >= 0);
#endif
#endif
#else
    assert(process.rssKiB == -1);
#endif
    if (ai::LinuxMemorySample::SupportsAllocatorSnapshot())
    {
        // Exercise snapshot generation while allocations are active on another thread.
        std::thread worker([] {
            for (int i = 0; i < 1000; ++i)
            {
                std::vector<char> block(8192 + i, 'x');
                assert(block[0] == 'x');
            }
        });
        FILE* file = std::tmpfile();
        assert(file);
        assert(!ai::LinuxMemorySample::WriteAllocatorSnapshot(nullptr, 0, 0));
        assert(ai::LinuxMemorySample::WriteAllocatorSnapshot(file, 123, 456));
        assert(ai::LinuxMemorySample::WriteAllocatorSnapshot(file, 124, 457));
        worker.join();
        assert(std::fflush(file) == 0);
        std::rewind(file);
        std::string output;
        char buffer[512];
        while (std::fgets(buffer, sizeof(buffer), file))
            output += buffer;
        assert(std::fclose(file) == 0);
        assert(output.find("unix_s=123 uptime_ms=456") != std::string::npos);
        assert(output.find("unix_s=124 uptime_ms=457") != std::string::npos);
        assert(output.find("<malloc version=") != std::string::npos);
        assert(output.find("<heap nr=") != std::string::npos);
        assert(output.find("</malloc>") != std::string::npos);
        const std::string footer = "result=0 duration_us=";
        const auto first = output.find(footer);
        assert(first != std::string::npos);
        assert(output.find(footer, first + footer.size()) != std::string::npos);
    }
    else
    {
        assert(!ai::LinuxMemorySample::WriteAllocatorSnapshot(nullptr, 0, 0));
    }
    if (!ai::LinuxMemorySample::SupportsAllocatorCounters())
    {
        assert(s.heapFreeChunks == -1 && s.heapFastbinChunks == -1);
        assert(s.heapFastbinBytes == -1 && s.heapMainTopBytes == -1);
        assert(s.heapMmapRegions == -1 && s.heapSampleUs == -1);
        assert(!ai::LinuxMemorySample::SupportsTrim());
    }
}
