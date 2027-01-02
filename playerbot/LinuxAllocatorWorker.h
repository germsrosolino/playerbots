#ifndef PLAYERBOT_LINUX_ALLOCATOR_WORKER_H
#define PLAYERBOT_LINUX_ALLOCATOR_WORKER_H

#include "LinuxMemorySample.h"
#include "AutoAllocatorTrimPolicy.h"
#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace ai
{
    using AllocatorClock = std::chrono::steady_clock;

    enum class AllocatorJob { Idle, Sample, Trim };
    enum class AllocatorQueueResult { Queued, Busy, Unsupported, StartFailed, Stopping };

    inline const char* AllocatorJobName(AllocatorJob job)
    {
        switch (job)
        {
            case AllocatorJob::Sample: return "sample";
            case AllocatorJob::Trim: return "trim";
            default: return "idle";
        }
    }

    inline int64_t AllocatorUnixSeconds()
    {
        return std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }

    struct AllocatorReading
    {
        LinuxMemorySample heap;
        int64_t unixSeconds = -1;
        AllocatorClock::time_point completed {};
        bool fromTrim = false;
    };

    struct AllocatorView
    {
        LinuxMemorySample heap;
        int64_t unixSeconds = -1;
        int64_t ageMs = -1;
        const char* status = "waiting";
        const char* source = "none";
    };

    // Cached readings must not be mistaken for a fresh, synchronous mallinfo2 call.
    inline AllocatorView GetAllocatorView(const AllocatorReading& sample, int intervalSec,
        bool supported, AllocatorClock::time_point now)
    {
        AllocatorView view;
        if (!supported)
            view.status = "unsupported";
        else if (intervalSec <= 0)
            view.status = "disabled";
        else if (sample.unixSeconds >= 0 && sample.heap.heapSampleUs >= 0)
        {
            view.heap = sample.heap;
            view.unixSeconds = sample.unixSeconds;
            view.ageMs = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
                now - sample.completed).count());
            // The one-minute dispatch cadence can delay a due sample by up to a minute;
            // give one further minute for completion before describing it as stale.
            view.status = view.ageMs > (static_cast<int64_t>(std::max(60, intervalSec)) + 120) * 1000
                ? "stale" : "cached";
            view.source = sample.fromTrim ? "trim" : "periodic";
        }
        return view;
    }

    struct AllocatorTrimReport
    {
        enum class Outcome { None, Complete, LogUnavailable, BeforeUnavailable, PolicySkipped };
        Outcome outcome = Outcome::None;
        uint32_t accountId = 0;
        AllocatorTrimGuard guard;
        const char* skipReason = "none";
        int64_t unixSeconds = -1;
        int result = -1;
        int64_t trimUs = -1, totalUs = -1;
        bool logWritten = false;
        LinuxMemorySample beforeProcess, afterProcess, beforeHeap, afterHeap;
    };

    struct AllocatorStatus
    {
        AllocatorJob activeJob = AllocatorJob::Idle;
        AllocatorReading reading;
        int64_t snapshotUnixSeconds = -1;
        bool snapshotWritten = false;
        AllocatorTrimReport trim;
        int64_t lastPostTrimRssKiB = -1;
        AllocatorClock::time_point lastTrimQueued = AllocatorClock::time_point::min();
        AllocatorClock::time_point lastTrimFinished = AllocatorClock::time_point::min();
    };

    struct AllocatorSampleDue
    {
        bool counters = false;
        bool xml = false;
        bool Any() const { return counters || xml; }
    };

    // Only used by the caller's once-a-minute health census. A due job remains
    // due if the worker is busy; no trim is ever queued by this scheduler.
    class AllocatorSchedule
    {
    public:
        AllocatorSampleDue Due(AllocatorClock::time_point now, int counterSec,
            int xmlSec, bool counterSupported, bool xmlSupported)
        {
            RefreshInterval(counterSec, counterInterval, nextCounters);
            RefreshInterval(xmlSec, xmlInterval, nextXml);
            return {counterSupported && counterInterval > 0 && now >= nextCounters,
                    xmlSupported && xmlInterval > 0 && now >= nextXml};
        }

        void OnQueued(AllocatorClock::time_point now, AllocatorSampleDue due)
        {
            if (due.counters)
                nextCounters = now + std::chrono::seconds(counterInterval);
            if (due.xml)
                nextXml = now + std::chrono::seconds(xmlInterval);
        }

    private:
        static void RefreshInterval(int requested, int& interval, AllocatorClock::time_point& next)
        {
            int normalized = requested > 0 ? std::max(60, requested) : 0;
            if (interval != normalized)
            {
                interval = normalized;
                next = AllocatorClock::time_point::min();
            }
        }

        int counterInterval = 0, xmlInterval = 0;
        AllocatorClock::time_point nextCounters = AllocatorClock::time_point::min();
        AllocatorClock::time_point nextXml = AllocatorClock::time_point::min();
    };

    // Backend is templated only to allow deterministic standalone scheduling/
    // contention tests. Production always uses the glibc/Linux implementation.
    // No server state, game objects, config or logging callbacks cross this boundary.
    template<class Backend = LinuxMemorySample>
    class BasicAllocatorWorker
    {
    public:
        BasicAllocatorWorker() = default;
        BasicAllocatorWorker(const BasicAllocatorWorker&) = delete;
        BasicAllocatorWorker& operator=(const BasicAllocatorWorker&) = delete;

        ~BasicAllocatorWorker()
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                stopping = true;
                // A not-yet-started job can be discarded at shutdown.
                pending = false;
            }
            ready.notify_one();
            if (worker.joinable())
                worker.join();
        }

        AllocatorStatus Status() const
        {
            // Only copies fixed-size values. The worker never holds this mutex
            // while taking allocator locks, reading /proc, or writing files.
            std::lock_guard<std::mutex> lock(mutex);
            return status;
        }

        AllocatorQueueResult QueueSample(AllocatorSampleDue due, std::string xmlPath,
            AllocatorClock::time_point applicationStart)
        {
            due.counters = due.counters && Backend::SupportsAllocatorCounters();
            due.xml = due.xml && Backend::SupportsAllocatorSnapshot();
            if (!due.Any())
                return AllocatorQueueResult::Unsupported;
            Request request;
            request.job = AllocatorJob::Sample;
            request.due = due;
            request.path = std::move(xmlPath);
            request.applicationStart = applicationStart;
            return Queue(std::move(request));
        }

        AllocatorQueueResult QueueTrim(std::string logPath, uint32_t accountId,
            AllocatorClock::time_point applicationStart, AllocatorTrimGuard guard = {})
        {
            if (!Backend::SupportsTrim())
                return AllocatorQueueResult::Unsupported;
            Request request;
            request.job = AllocatorJob::Trim;
            request.path = std::move(logPath);
            request.accountId = accountId;
            request.guard = guard;
            request.applicationStart = applicationStart;
            return Queue(std::move(request));
        }

    private:
        struct Request
        {
            AllocatorJob job = AllocatorJob::Idle;
            AllocatorSampleDue due;
            std::string path;
            AllocatorClock::time_point applicationStart {};
            uint32_t accountId = 0;
            AllocatorTrimGuard guard;
        };

        static int64_t UptimeMs(AllocatorClock::time_point start)
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                AllocatorClock::now() - start).count();
        }

        static int64_t ElapsedUs(AllocatorClock::time_point start)
        {
            return std::chrono::duration_cast<std::chrono::microseconds>(
                AllocatorClock::now() - start).count();
        }

        AllocatorQueueResult Queue(Request request)
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (stopping)
                    return AllocatorQueueResult::Stopping;
                // Do not queue work behind a running job. In particular no
                // accepted-looking trim request can execute unexpectedly later.
                if (status.activeJob != AllocatorJob::Idle)
                    return AllocatorQueueResult::Busy;
                if (!worker.joinable())
                {
                    try { worker = std::thread(&BasicAllocatorWorker::Run, this); }
                    catch (const std::system_error&) { return AllocatorQueueResult::StartFailed; }
                }
                status.activeJob = request.job;
                if (request.job == AllocatorJob::Trim)
                    status.lastTrimQueued = AllocatorClock::now();
                task = std::move(request);
                pending = true;
            }
            ready.notify_one();
            return AllocatorQueueResult::Queued;
        }

        void Run()
        {
            for (;;)
            {
                Request request;
                AllocatorStatus result;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    ready.wait(lock, [this] { return stopping || pending; });
                    if (stopping)
                        return;
                    request = std::move(task);
                    pending = false;
                    result = status;
                }

                if (request.job == AllocatorJob::Sample)
                    Sample(request, result);
                else if (request.job == AllocatorJob::Trim)
                    Trim(request, result);

                {
                    std::lock_guard<std::mutex> lock(mutex);
                    result.activeJob = AllocatorJob::Idle;
                    if (request.job == AllocatorJob::Trim)
                        result.lastTrimFinished = AllocatorClock::now();
                    status = result;
                }
            }
        }

        static void SetReading(AllocatorStatus& result, const LinuxMemorySample& heap, bool fromTrim)
        {
            result.reading.heap = heap;
            result.reading.completed = AllocatorClock::now();
            result.reading.unixSeconds = AllocatorUnixSeconds();
            result.reading.fromTrim = fromTrim;
        }

        void Sample(const Request& request, AllocatorStatus& result)
        {
            if (request.due.counters)
                SetReading(result, Backend::ReadAllocator(), false);
            if (request.due.xml)
            {
                result.snapshotUnixSeconds = AllocatorUnixSeconds();
                result.snapshotWritten = false;
                if (FILE* file = std::fopen(request.path.c_str(), xmlLogStarted ? "a" : "w"))
                {
                    xmlLogStarted = true;
                    const bool written = Backend::WriteAllocatorSnapshot(file,
                        result.snapshotUnixSeconds, UptimeMs(request.applicationStart));
                    const bool closed = std::fclose(file) == 0;
                    result.snapshotWritten = written && closed;
                }
            }
        }

        static long long LL(int64_t value) { return static_cast<long long>(value); }

        static bool WriteTrimReading(FILE* file, const char* name,
            const LinuxMemorySample& process, const LinuxMemorySample& heap)
        {
            return std::fprintf(file,
                "%s rss_kib=%lld anon_kib=%lld file_kib=%lld swap_kib=%lld arena_bytes=%lld "
                "used_bytes=%lld free_bytes=%lld mmap_bytes=%lld free_chunks=%lld "
                "fastbin_chunks=%lld fastbin_bytes=%lld main_top_bytes=%lld mmap_regions=%lld sample_us=%lld\n",
                name, LL(process.rssKiB), LL(process.anonKiB), LL(process.fileKiB), LL(process.swapKiB),
                LL(heap.heapArenaBytes), LL(heap.heapUsedBytes), LL(heap.heapFreeBytes), LL(heap.heapMmapBytes),
                LL(heap.heapFreeChunks), LL(heap.heapFastbinChunks), LL(heap.heapFastbinBytes),
                LL(heap.heapMainTopBytes), LL(heap.heapMmapRegions), LL(heap.heapSampleUs)) >= 0;
        }

        void Trim(const Request& request, AllocatorStatus& result)
        {
            const auto started = AllocatorClock::now();
            AllocatorTrimReport report;
            report.accountId = request.accountId;
            report.guard = request.guard;
            report.unixSeconds = AllocatorUnixSeconds();
            // Refuse to run an unlogged/unmeasured experiment. Append across
            // restarts so the audit survives the next memory-health.csv reset.
            FILE* file = std::fopen(request.path.c_str(), "a");
            if (!file || std::fprintf(file, "trim begin unix_s=%lld uptime_ms=%lld account=%u source=%s slot=%lld min_rss_kib=%lld min_free_bytes=%lld emergency_available_kib=%lld\n",
                    LL(report.unixSeconds), LL(UptimeMs(request.applicationStart)), static_cast<unsigned>(request.accountId),
                    AllocatorTrimSourceName(request.guard.source), LL(request.guard.slot), LL(request.guard.minimumRssKiB),
                    LL(request.guard.minimumFreeBytes), LL(request.guard.emergencyAvailableKiB)) < 0
                    || std::fflush(file) != 0)
            {
                if (file)
                    std::fclose(file);
                report.outcome = AllocatorTrimReport::Outcome::LogUnavailable;
                report.totalUs = ElapsedUs(started);
                result.trim = report;
                return;
            }

            // Collect the pre-trim readings and persist them before the call,
            // so even an interrupted run preserves the measured baseline.
            // Other threads can continue allocating between these readings.
            report.beforeHeap = Backend::ReadAllocator();
            report.beforeProcess = Backend::ReadProcess();
            if (report.beforeProcess.rssKiB < 0 || report.beforeHeap.heapSampleUs < 0)
            {
                report.outcome = AllocatorTrimReport::Outcome::BeforeUnavailable;
                report.totalUs = ElapsedUs(started);
                const bool written = std::fprintf(file, "trim aborted: pre-trim readings unavailable total_us=%lld\n",
                    LL(report.totalUs)) >= 0 && !std::ferror(file);
                const bool closed = std::fclose(file) == 0;
                report.logWritten = written && closed;
                result.trim = report;
                return;
            }

            if (!WriteTrimReading(file, "before", report.beforeProcess, report.beforeHeap)
                || std::fflush(file) != 0)
            {
                std::fclose(file);
                report.outcome = AllocatorTrimReport::Outcome::LogUnavailable;
                report.totalUs = ElapsedUs(started);
                result.trim = report;
                return;
            }

            // The world thread makes a cheap dispatch decision; verify the
            // actual pre-trim readings on the worker. A stale free-heap sample
            // must not trigger an unnecessary trim, and emergency pressure
            // may have cleared before the request starts.
            if (request.guard.source != AllocatorTrimSource::Manual)
            {
                if (report.beforeProcess.rssKiB < request.guard.minimumRssKiB)
                    report.skipReason = "rss_below_threshold";
                else if (report.beforeHeap.heapFreeBytes < request.guard.minimumFreeBytes)
                    report.skipReason = "free_heap_below_threshold";
                else if (request.guard.source == AllocatorTrimSource::Emergency)
                {
                    const int64_t available = Backend::ReadAvailableMemoryKiB();
                    if (available < 0 || available > request.guard.emergencyAvailableKiB)
                        report.skipReason = "pressure_cleared_or_unavailable";
                }

                if (std::strcmp(report.skipReason, "none") != 0)
                {
                    report.outcome = AllocatorTrimReport::Outcome::PolicySkipped;
                    report.totalUs = ElapsedUs(started);
                    const bool written = std::fprintf(file, "trim skipped reason=%s total_us=%lld\n",
                        report.skipReason, LL(report.totalUs)) >= 0 && !std::ferror(file);
                    const bool closed = std::fclose(file) == 0;
                    report.logWritten = written && closed;
                    result.trim = report;
                    return;
                }
            }

            // This is the ONLY call to trim. Periodic telemetry itself never trims.
            const auto trimStart = AllocatorClock::now();
            report.result = Backend::TrimAllocator();
            report.trimUs = ElapsedUs(trimStart);
            report.afterProcess = Backend::ReadProcess();
            report.afterHeap = Backend::ReadAllocator();
            report.totalUs = ElapsedUs(started);
            report.outcome = AllocatorTrimReport::Outcome::Complete;
            if (report.afterProcess.rssKiB >= 0)
                result.lastPostTrimRssKiB = report.afterProcess.rssKiB;
            SetReading(result, report.afterHeap, true);

            const bool afterWritten = WriteTrimReading(file, "after", report.afterProcess, report.afterHeap);
            const bool endWritten = std::fprintf(file,
                "trim end result=%d trim_us=%lld total_us=%lld\n", report.result,
                LL(report.trimUs), LL(report.totalUs)) >= 0 && !std::ferror(file);
            const bool closed = std::fclose(file) == 0;
            report.logWritten = afterWritten && endWritten && closed;
            result.trim = report;
        }

        mutable std::mutex mutex;
        std::condition_variable ready;
        AllocatorStatus status;
        Request task;
        bool pending = false, stopping = false;
        bool xmlLogStarted = false; // worker thread only
        std::thread worker;
    };

    using AllocatorWorker = BasicAllocatorWorker<>;
}
#endif
