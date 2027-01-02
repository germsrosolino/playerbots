#include "playerbot/AutoAllocatorTrimPolicy.h"
#include <cassert>
#include <cstdint>
using namespace ai;

// Test UTC timestamps without depending on the process's timezone.
static int64_t Epoch(int year, int month, int day, int hour, int minute = 0, int second = 0)
{
    std::tm t {};
    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = day;
    t.tm_hour = hour;
    t.tm_min = minute;
    t.tm_sec = second;
#if defined(_WIN32)
    return _mkgmtime(&t);
#else
    return timegm(&t);
#endif
}

int main()
{
    AutoAllocatorTrimConfig cfg;
    cfg.Normalize();
    // Winter noon in Chicago = 18:00 UTC, summer noon = 17:00 UTC.
    const auto noon = Epoch(2027, 1, 2, 18);
    assert(CentralUtcOffsetSeconds(noon) == -21600);
    assert(CentralUtcOffsetSeconds(Epoch(2027, 7, 2, 17)) == -18000);
    assert(OpenAllocatorTrimSlot(noon - 1, cfg) == -1);
    const auto slot = OpenAllocatorTrimSlot(noon, cfg);
    assert(slot >= 0);
    assert(OpenAllocatorTrimSlot(noon + 599, cfg) == slot);
    assert(OpenAllocatorTrimSlot(noon + 600, cfg) == -1);
    assert(OpenAllocatorTrimSlot(noon + 3600, cfg) == -1);
    assert(OpenAllocatorTrimSlot(noon + 7200, cfg) == slot + 2);
    assert(OpenAllocatorTrimSlot(Epoch(2027, 7, 2, 17), cfg) >= 0);
    assert(OpenAllocatorTrimSlot(Epoch(2027, 7, 2, 18), cfg) == -1);

    // DST spring/fall boundaries, including repeated civil 01:00.
    const auto spring = Epoch(2027, 3, 14, 8);
    const auto fall = Epoch(2027, 11, 7, 7);
    assert(CentralUtcOffsetSeconds(spring - 1) == -21600);
    assert(CentralUtcOffsetSeconds(spring) == -18000);
    assert(CentralUtcOffsetSeconds(fall - 1) == -18000);
    assert(CentralUtcOffsetSeconds(fall) == -21600);
    assert(OpenAllocatorTrimSlot(spring, cfg) == -1); // 03:00
    assert(OpenAllocatorTrimSlot(spring + 3600, cfg) >= 0); // 04:00
    assert(OpenAllocatorTrimSlot(fall, cfg) == -1); // repeated 01:00
    cfg.hours = 1;
    assert(OpenAllocatorTrimSlot(fall - 3600, cfg) == OpenAllocatorTrimSlot(fall, cfg));
    AutoAllocatorTrimSlots repeated;
    assert(repeated.Observe(fall - 3601, cfg) == -1);
    auto firstOne = repeated.Observe(fall - 3600, cfg);
    assert(firstOne >= 0);
    repeated.Finish();
    assert(repeated.Observe(fall, cfg) == -1);
    AutoAllocatorTrimSlots restarted;
    restarted.RestoreHandled(firstOne);
    assert(restarted.Observe(fall - 1, cfg) == -1);
    assert(restarted.Observe(fall, cfg) == -1);
    cfg.hours = 2;

    AutoAllocatorTrimSlots tracker;
    assert(tracker.Observe(noon - 1, cfg) == -1);
    assert(tracker.Observe(noon, cfg) == slot);
    assert(tracker.Observe(noon + 59, cfg) == slot);
    assert(tracker.Observe(noon + 600, cfg) == -1);
    assert(tracker.TakeExpired() == slot);
    assert(tracker.TakeExpired() == -1);
    assert(tracker.Observe(noon + 7200, cfg) == slot + 2);
    tracker.Finish();
    assert(tracker.Observe(noon + 7205, cfg) == -1);
    assert(tracker.Observe(noon + 100, cfg) == -1); // wall clock rollback
    AutoAllocatorTrimSlots bootInWindow;
    assert(bootInWindow.Observe(noon + 30, cfg) == -1);
    assert(bootInWindow.Observe(noon + 7200, cfg) == slot + 2);

    AutoTrimInputs in;
    in.uptimeSeconds = 3600;
    in.slot = slot;
    in.rssKiB = 6000 * 1024;
    in.availableKiB = 2400 * 1024;
    auto e = EvaluateAutoTrim(cfg, in);
    assert(e.decision == AutoTrimDecision::QueueScheduled);
    assert(e.guard.minimumRssKiB == 5120 * 1024);
    assert(e.guard.minimumFreeBytes == 512LL * 1024 * 1024);
    in.humanCombat = true;
    assert(EvaluateAutoTrim(cfg, in).decision == AutoTrimDecision::Combat);
    in.humanCombat = false;
    in.workerBusy = true;
    assert(EvaluateAutoTrim(cfg, in).decision == AutoTrimDecision::Busy);
    in.workerBusy = false;
    in.postTrimRssKiB = 5500 * 1024;
    assert(EvaluateAutoTrim(cfg, in).decision == AutoTrimDecision::InsufficientRss);
    in.postTrimRssKiB = 4000 * 1024;
    in.sinceLastQueueSeconds = 89 * 60;
    assert(EvaluateAutoTrim(cfg, in).decision == AutoTrimDecision::Cooldown);
    in.sinceLastQueueSeconds = 90 * 60;
    assert(EvaluateAutoTrim(cfg, in).decision == AutoTrimDecision::QueueScheduled);
    in.uptimeSeconds = 14 * 60;
    assert(EvaluateAutoTrim(cfg, in).decision == AutoTrimDecision::StartupGrace);
    in.uptimeSeconds = 3600;
    in.slot = -1;
    assert(EvaluateAutoTrim(cfg, in).decision == AutoTrimDecision::None);
    in.availableKiB = 512 * 1024;
    in.sinceLastQueueSeconds = 30 * 60;
    in.humanCombat = true;
    e = EvaluateAutoTrim(cfg, in);
    assert(e.decision == AutoTrimDecision::QueueEmergency);
    assert(e.guard.emergencyAvailableKiB == 512 * 1024);
    in.sinceLastQueueSeconds -= 1;
    assert(EvaluateAutoTrim(cfg, in).decision == AutoTrimDecision::None);
    in.sinceLastQueueSeconds += 1;
    in.rssKiB = 4200 * 1024;
    assert(EvaluateAutoTrim(cfg, in).decision == AutoTrimDecision::None);
    in.rssKiB = 6000 * 1024;
    in.availableKiB = -1;
    assert(EvaluateAutoTrim(cfg, in).decision == AutoTrimDecision::None);
    in.availableKiB = 100 * 1024;
    cfg.emergencyAvailableMiB = 0;
    assert(EvaluateAutoTrim(cfg, in).decision == AutoTrimDecision::None);
    cfg.hours = 5;
    cfg.windowMinutes = 999;
    cfg.startupGraceMinutes = 0;
    cfg.Normalize();
    assert(cfg.hours == 2 && cfg.windowMinutes == 15 && cfg.startupGraceMinutes == 15);
}
