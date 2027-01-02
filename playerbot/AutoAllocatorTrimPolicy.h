#ifndef PLAYERBOT_AUTO_ALLOCATOR_TRIM_POLICY_H
#define PLAYERBOT_AUTO_ALLOCATOR_TRIM_POLICY_H

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <limits>

namespace ai
{
    enum class AllocatorTrimSource { Manual, Scheduled, Emergency };

    inline const char* AllocatorTrimSourceName(AllocatorTrimSource source)
    {
        switch (source)
        {
            case AllocatorTrimSource::Scheduled: return "scheduled";
            case AllocatorTrimSource::Emergency: return "emergency";
            default: return "manual";
        }
    }

    struct AllocatorTrimGuard
    {
        AllocatorTrimSource source = AllocatorTrimSource::Manual;
        int64_t slot = -1; // civil hour index, not a Unix timestamp
        int64_t minimumRssKiB = 0;
        int64_t minimumFreeBytes = 0;
        int64_t emergencyAvailableKiB = 0;
    };

    struct AutoAllocatorTrimConfig
    {
        int hours = 2, windowMinutes = 10, startupGraceMinutes = 15;
        int cooldownMinutes = 90, emergencyCooldownMinutes = 30;
        int minimumRssMiB = 5120, growthMiB = 1024, minimumFreeMiB = 512;
        int emergencyAvailableMiB = 512, emergencyMinRssMiB = 4096, emergencyGrowthMiB = 256;
        bool centralTime = true;

        void Normalize()
        {
            // Only intervals that divide the civil day have stable wall-clock slots.
            if (hours < 1 || hours > 24 || 24 % hours != 0)
                hours = 2;
            windowMinutes = std::clamp(windowMinutes, 1, 15);
            startupGraceMinutes = std::clamp(startupGraceMinutes, windowMinutes, 1440);
            cooldownMinutes = std::clamp(cooldownMinutes, 1, 1440);
            emergencyCooldownMinutes = std::clamp(emergencyCooldownMinutes, 1, 1440);
            minimumRssMiB = std::max(1, minimumRssMiB);
            growthMiB = std::max(1, growthMiB);
            minimumFreeMiB = std::max(1, minimumFreeMiB);
            emergencyAvailableMiB = std::max(0, emergencyAvailableMiB);
            emergencyMinRssMiB = std::max(1, emergencyMinRssMiB);
            emergencyGrowthMiB = std::max(1, emergencyGrowthMiB);
        }
    };

    // America/Chicago under US DST rules in effect since 2007. No global TZ
    // changes: realm maintenance dates and other time consumers are unaffected.
    // The UTC alternative is configurable for deployments outside Central Time.
    inline int CentralUtcOffsetSeconds(int64_t unixSeconds)
    {
        const auto time = static_cast<std::time_t>(unixSeconds);
        std::tm utc {};
#if defined(_WIN32)
        if (gmtime_s(&utc, &time) != 0)
            return -6 * 3600;
#else
        if (!gmtime_r(&time, &utc))
            return -6 * 3600;
#endif
        if (utc.tm_year < 107)
            return -6 * 3600;
        const int sunday = utc.tm_mday - utc.tm_wday;
        bool daylight = utc.tm_mon > 2 && utc.tm_mon < 10;
        if (utc.tm_mon == 2) // second Sunday in March at 08:00 UTC
            daylight = sunday >= 8 && !(utc.tm_wday == 0 && sunday <= 14 && utc.tm_hour < 8);
        if (utc.tm_mon == 10) // first Sunday in November at 07:00 UTC
            daylight = sunday <= 0 || (utc.tm_wday == 0 && utc.tm_mday <= 7 && utc.tm_hour < 7);
        return -(daylight ? 5 : 6) * 3600;
    }

    inline int64_t OpenAllocatorTrimSlot(int64_t unixSeconds, const AutoAllocatorTrimConfig& cfg)
    {
        if (unixSeconds < 86400)
            return -1;
        const int64_t civilSeconds = unixSeconds + (cfg.centralTime ? CentralUtcOffsetSeconds(unixSeconds) : 0);
        const int64_t civilHour = civilSeconds / 3600;
        if ((civilHour % 24) % cfg.hours != 0 || civilSeconds % 3600 >= cfg.windowMinutes * 60)
            return -1;
        return civilHour;
    }

    // World-thread state only. A restart in an already-open slot never catches
    // it up; a repeated civil hour/clock rollback cannot re-run a handled slot.
    class AutoAllocatorTrimSlots
    {
    public:
        void RestoreHandled(int64_t slot) { handled = std::max(handled, slot); }

        int64_t Observe(int64_t unixSeconds, const AutoAllocatorTrimConfig& cfg)
        {
            const int64_t slot = OpenAllocatorTrimSlot(unixSeconds, cfg);
            if (!initialized)
            {
                initialized = true;
                if (slot >= 0)
                    handled = std::max(handled, slot);
            }
            if (pending >= 0 && slot != pending)
            {
                handled = std::max(handled, pending);
                expired = pending;
                pending = -1;
            }
            if (slot >= 0 && slot > handled)
                pending = slot;
            return pending;
        }

        void Finish()
        {
            if (pending >= 0)
                handled = std::max(handled, pending);
            pending = -1;
        }

        int64_t TakeExpired()
        {
            const int64_t result = expired;
            expired = -1;
            return result;
        }
    private:
        bool initialized = false;
        int64_t handled = -1, pending = -1, expired = -1;
    };

    enum class AutoTrimDecision
    {
        None, StartupGrace, Cooldown, RssUnavailable, InsufficientRss,
        Combat, Busy, QueueScheduled, QueueEmergency
    };

    inline const char* AutoTrimDecisionName(AutoTrimDecision decision)
    {
        switch (decision)
        {
            case AutoTrimDecision::StartupGrace: return "skip_startup_grace";
            case AutoTrimDecision::Cooldown: return "skip_cooldown";
            case AutoTrimDecision::RssUnavailable: return "rss_unavailable";
            case AutoTrimDecision::InsufficientRss: return "skip_insufficient_rss";
            case AutoTrimDecision::Combat: return "defer_combat";
            case AutoTrimDecision::Busy: return "defer_worker_busy";
            case AutoTrimDecision::QueueScheduled: return "queue_scheduled";
            case AutoTrimDecision::QueueEmergency: return "queue_emergency";
            default: return "none";
        }
    }

    struct AutoTrimInputs
    {
        int64_t slot = -1, uptimeSeconds = 0;
        int64_t rssKiB = -1, availableKiB = -1, postTrimRssKiB = -1;
        int64_t sinceLastQueueSeconds = std::numeric_limits<int64_t>::max();
        bool humanCombat = false, workerBusy = false;
    };

    struct AutoTrimEvaluation
    {
        AutoTrimDecision decision = AutoTrimDecision::None;
        AllocatorTrimGuard guard;
    };

    inline AutoTrimEvaluation EvaluateAutoTrim(const AutoAllocatorTrimConfig& cfg, const AutoTrimInputs& in)
    {
        const bool scheduled = in.slot >= 0;
        const bool pressure = cfg.emergencyAvailableMiB > 0 && in.availableKiB >= 0 &&
            in.availableKiB <= int64_t(cfg.emergencyAvailableMiB) * 1024;
        if (!scheduled && !pressure)
            return {};
        // An emergency can bypass the normal cooldown/combat gate only with
        // sufficient RSS and its own lower, bounded cooldown.
        const int64_t emergencyFloor = std::max(int64_t(cfg.emergencyMinRssMiB) * 1024,
            in.postTrimRssKiB < 0 ? int64_t(0) : in.postTrimRssKiB + int64_t(cfg.emergencyGrowthMiB) * 1024);
        const bool emergency = pressure && in.rssKiB >= emergencyFloor &&
            in.sinceLastQueueSeconds >= int64_t(cfg.emergencyCooldownMinutes) * 60;
        if (!scheduled && !emergency)
            return {};
        const int64_t regularFloor = std::max(int64_t(cfg.minimumRssMiB) * 1024,
            in.postTrimRssKiB < 0 ? int64_t(0) : in.postTrimRssKiB + int64_t(cfg.growthMiB) * 1024);
        AllocatorTrimGuard guard;
        guard.source = emergency ? AllocatorTrimSource::Emergency : AllocatorTrimSource::Scheduled;
        guard.slot = in.slot;
        guard.minimumRssKiB = emergency ? emergencyFloor : regularFloor;
        guard.minimumFreeBytes = int64_t(cfg.minimumFreeMiB) * 1024 * 1024;
        guard.emergencyAvailableKiB = emergency ? int64_t(cfg.emergencyAvailableMiB) * 1024 : 0;
        if (in.uptimeSeconds < int64_t(cfg.startupGraceMinutes) * 60)
            return {AutoTrimDecision::StartupGrace, guard};
        if (!emergency && in.sinceLastQueueSeconds < int64_t(cfg.cooldownMinutes) * 60)
            return {AutoTrimDecision::Cooldown, guard};
        if (in.rssKiB < 0)
            return {AutoTrimDecision::RssUnavailable, guard};
        if (in.rssKiB < guard.minimumRssKiB)
            return {AutoTrimDecision::InsufficientRss, guard};
        if (in.humanCombat && !emergency)
            return {AutoTrimDecision::Combat, guard};
        if (in.workerBusy)
            return {AutoTrimDecision::Busy, guard};
        return {emergency ? AutoTrimDecision::QueueEmergency : AutoTrimDecision::QueueScheduled, guard};
    }
}
#endif
