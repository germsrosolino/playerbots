#include "playerbot/LinuxMemorySample.h"
#include <cassert>

int main()
{
    const auto s = ai::LinuxMemorySample::Read();
#if defined(__linux__)
    assert(s.rssKiB > 0);
    assert(s.anonKiB >= 0 && s.fileKiB >= 0 && s.swapKiB >= 0);
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 33)
    assert(s.heapArenaBytes >= 0 && s.heapUsedBytes >= 0);
    assert(s.heapFreeBytes >= 0 && s.heapMmapBytes >= 0);
#endif
#endif
#else
    assert(s.rssKiB == -1);
#endif
}
