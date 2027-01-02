#include "playerbot/LinuxAllocatorWorker.h"
#include <atomic>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iterator>

using namespace ai;

static std::string ReadFile(const std::filesystem::path& path)
{
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

template<class Worker>
static AllocatorStatus WaitIdle(Worker& worker)
{
    const auto deadline = AllocatorClock::now() + std::chrono::seconds(5);
    while (AllocatorClock::now() < deadline)
    {
        const auto status = worker.Status();
        if (status.activeJob == AllocatorJob::Idle)
            return status;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(false && "worker did not finish");
    return {};
}

struct FakeBackend
{
    static inline std::mutex gateMutex;
    static inline std::condition_variable gate;
    static inline bool blocked = true, entered = false;
    static inline std::atomic<int> reads {0}, snapshots {0}, trims {0};
    static inline std::string trimLog;
    static inline int64_t availableKiB = 100;
    static int64_t ReadAvailableMemoryKiB() { return availableKiB; }

    static constexpr bool SupportsAllocatorCounters() { return true; }
    static constexpr bool SupportsAllocatorSnapshot() { return true; }
    static constexpr bool SupportsTrim() { return true; }

    static LinuxMemorySample ReadAllocator()
    {
        ++reads;
        {
            std::unique_lock<std::mutex> lock(gateMutex);
            entered = true;
            gate.notify_all();
            gate.wait(lock, [] { return !blocked; });
        }
        LinuxMemorySample sample;
        sample.heapArenaBytes = 5000;
        sample.heapUsedBytes = 2000;
        sample.heapFreeBytes = 3000;
        sample.heapSampleUs = 123;
        return sample;
    }

    static LinuxMemorySample ReadProcess()
    {
        LinuxMemorySample sample;
        sample.rssKiB = trims ? 700 : 1000;
        sample.anonKiB = trims ? 600 : 900;
        return sample;
    }

    static bool WriteAllocatorSnapshot(FILE* file, int64_t, int64_t)
    {
        ++snapshots;
        return std::fprintf(file, "<malloc/>\n") >= 0;
    }

    static int TrimAllocator()
    {
        // The measured baseline must reach the audit log before trim executes.
        const std::string baseline = ReadFile(trimLog);
        assert(baseline.find("trim begin") != std::string::npos);
        assert(baseline.find("before rss_kib=1000") != std::string::npos);
        ++trims;
        return 1;
    }
};

int main(int argc, char** argv)
{
    assert(argc == 2);
    const auto path = std::filesystem::path(argv[1]);
    std::filesystem::create_directories(path);
    const auto xmlPath = (path / "allocator.log").string();
    const auto trimPath = (path / "trim.log").string();
    FakeBackend::trimLog = trimPath;

    // Scheduling uses independent enable flags/cadences; due jobs are not
    // postponed by simply asking whether a job is due or by rejected work.
    AllocatorSchedule schedule;
    const auto start = AllocatorClock::now();
    assert(!schedule.Due(start, 0, 0, true, true).Any());
    assert(!schedule.Due(start, 600, 600, false, false).Any());
    auto due = schedule.Due(start, 600, 600, true, true);
    assert(due.counters && due.xml);
    assert(schedule.Due(start, 600, 600, true, true).Any());
    schedule.OnQueued(start, due);
    assert(!schedule.Due(start + std::chrono::minutes(9), 600, 600, true, true).Any());
    due = schedule.Due(start + std::chrono::minutes(10), 600, 600, true, true);
    assert(due.counters && due.xml);
    due = schedule.Due(start, 0, 30, true, true);
    assert(!due.counters && due.xml);
    schedule.OnQueued(start, due);
    assert(!schedule.Due(start + std::chrono::seconds(59), 0, 30, true, true).Any());
    assert(schedule.Due(start + std::chrono::seconds(60), 0, 30, true, true).xml);

    {
        BasicAllocatorWorker<FakeBackend> worker;
        assert(worker.QueueSample({false, false}, xmlPath, start) == AllocatorQueueResult::Unsupported);
        assert(worker.QueueSample({true, true}, xmlPath, start) == AllocatorQueueResult::Queued);
        {
            std::unique_lock<std::mutex> lock(FakeBackend::gateMutex);
            assert(FakeBackend::gate.wait_for(lock, std::chrono::seconds(2), [] { return FakeBackend::entered; }));
        }
        // While a backend allocator call is intentionally blocked, caller
        // status and scheduling must not wait on allocator work.
        auto status = worker.Status();
        assert(status.activeJob == AllocatorJob::Sample);
        assert(status.reading.unixSeconds == -1);
        assert(worker.QueueTrim(trimPath, 27, start) == AllocatorQueueResult::Busy);
        assert(worker.QueueSample({true, true}, xmlPath, start) == AllocatorQueueResult::Busy);
        {
            std::lock_guard<std::mutex> lock(FakeBackend::gateMutex);
            FakeBackend::blocked = false;
        }
        FakeBackend::gate.notify_all();

        status = WaitIdle(worker);
        assert(FakeBackend::reads == 1 && FakeBackend::snapshots == 1 && FakeBackend::trims == 0);
        assert(status.reading.heap.heapSampleUs == 123 && !status.reading.fromTrim);
        assert(status.snapshotWritten);
        assert(ReadFile(xmlPath).find("<malloc/>") != std::string::npos);

        const auto sampleTime = status.reading.completed;
        auto view = GetAllocatorView(status.reading, 600, true, sampleTime + std::chrono::minutes(1));
        assert(view.ageMs == 60000 && std::string(view.status) == "cached");
        assert(view.heap.heapFreeBytes == 3000 && std::string(view.source) == "periodic");
        view = GetAllocatorView(status.reading, 600, true, sampleTime + std::chrono::minutes(13));
        assert(std::string(view.status) == "stale");
        view = GetAllocatorView(status.reading, 0, true, sampleTime);
        assert(std::string(view.status) == "disabled" && view.heap.heapSampleUs == -1);
        view = GetAllocatorView(status.reading, 600, false, sampleTime);
        assert(std::string(view.status) == "unsupported" && view.heap.heapSampleUs == -1);
        view = GetAllocatorView({}, 600, true, sampleTime);
        assert(std::string(view.status) == "waiting" && view.unixSeconds == -1);

        // No delayed trim after a busy refusal. A bad audit path also
        // rejects the experiment before any allocator call.
        assert(worker.QueueTrim((path / "missing" / "trim.log").string(), 27, start)
            == AllocatorQueueResult::Queued);
        status = WaitIdle(worker);
        assert(FakeBackend::reads == 1 && FakeBackend::trims == 0);
        assert(status.trim.outcome == AllocatorTrimReport::Outcome::LogUnavailable);
        assert(worker.QueueTrim(trimPath, 27, start) == AllocatorQueueResult::Queued);
        status = WaitIdle(worker);
        assert(FakeBackend::trims == 1 && FakeBackend::reads == 3);
        assert(status.trim.outcome == AllocatorTrimReport::Outcome::Complete);
        assert(status.trim.beforeProcess.rssKiB == 1000 && status.trim.afterProcess.rssKiB == 700);
        assert(status.trim.result == 1 && status.trim.logWritten);
        assert(status.trim.accountId == 27 && status.trim.trimUs >= 0);
        assert(status.reading.fromTrim);
        assert(ReadFile(trimPath).find("after rss_kib=700") != std::string::npos);
        // Scheduled trims use fresh worker-side RSS and free heap, not a
        // potentially stale reading from the periodic diagnostics.
        AllocatorTrimGuard guard;
        guard.source = AllocatorTrimSource::Scheduled;
        guard.slot = 1234;
        guard.minimumRssKiB = 800;
        guard.minimumFreeBytes = 1000;
        assert(worker.QueueTrim(trimPath, 0, start, guard) == AllocatorQueueResult::Queued);
        status = WaitIdle(worker);
        assert(status.trim.outcome == AllocatorTrimReport::Outcome::PolicySkipped);
        assert(std::string(status.trim.skipReason) == "rss_below_threshold");
        assert(status.lastPostTrimRssKiB == 700 && FakeBackend::trims == 1);
        guard.minimumRssKiB = 650;
        guard.minimumFreeBytes = 4000;
        assert(worker.QueueTrim(trimPath, 0, start, guard) == AllocatorQueueResult::Queued);
        status = WaitIdle(worker);
        assert(status.trim.outcome == AllocatorTrimReport::Outcome::PolicySkipped);
        assert(std::string(status.trim.skipReason) == "free_heap_below_threshold");
        guard.minimumFreeBytes = 1000;
        guard.source = AllocatorTrimSource::Emergency;
        guard.emergencyAvailableKiB = 50;
        assert(worker.QueueTrim(trimPath, 0, start, guard) == AllocatorQueueResult::Queued);
        status = WaitIdle(worker);
        assert(status.trim.outcome == AllocatorTrimReport::Outcome::PolicySkipped);
        assert(std::string(status.trim.skipReason) == "pressure_cleared_or_unavailable");
        assert(FakeBackend::trims == 1);
        guard.emergencyAvailableKiB = 100;
        assert(worker.QueueTrim(trimPath, 0, start, guard) == AllocatorQueueResult::Queued);
        status = WaitIdle(worker);
        assert(status.trim.outcome == AllocatorTrimReport::Outcome::Complete);
        assert(FakeBackend::trims == 2 && status.trim.guard.source == AllocatorTrimSource::Emergency);
        auto audit = ReadFile(trimPath);
        assert(audit.find("source=emergency slot=1234") != std::string::npos);
        assert(audit.find("trim skipped reason=free_heap_below_threshold") != std::string::npos);
        assert(status.lastTrimQueued <= status.lastTrimFinished);
        guard.source = AllocatorTrimSource::Scheduled;
        guard.slot = 1236;
        guard.emergencyAvailableKiB = 0;
        assert(worker.QueueTrim(trimPath, 0, start, guard) == AllocatorQueueResult::Queued);
        status = WaitIdle(worker);
        assert(status.trim.outcome == AllocatorTrimReport::Outcome::Complete);
        assert(FakeBackend::trims == 3 && status.trim.guard.source == AllocatorTrimSource::Scheduled);
        assert(ReadFile(trimPath).find("source=scheduled slot=1236") != std::string::npos);
    } // destructor joins the worker.

    // Exercise the actual libc implementation as well. A successful trim
    // call can release no pages; do not assert a particular RSS reduction.
    {
        AllocatorWorker worker;
        if (LinuxMemorySample::SupportsAllocatorCounters())
        {
            assert(worker.QueueSample({true, LinuxMemorySample::SupportsAllocatorSnapshot()},
                (path / "libc-allocator.log").string(), start) == AllocatorQueueResult::Queued);
            auto status = WaitIdle(worker);
            assert(status.reading.heap.heapSampleUs >= 0);
            assert(!status.reading.fromTrim);
            assert(worker.QueueTrim((path / "libc-trim.log").string(), 0, start)
                == AllocatorQueueResult::Queued);
            status = WaitIdle(worker);
            assert(status.trim.outcome == AllocatorTrimReport::Outcome::Complete);
            assert(status.trim.beforeProcess.rssKiB > 0 && status.trim.afterProcess.rssKiB > 0);
            assert(status.trim.result == 0 || status.trim.result == 1);
            assert(status.trim.logWritten && status.reading.fromTrim);
        }
        else
        {
            assert(worker.QueueTrim(trimPath, 0, start) == AllocatorQueueResult::Unsupported);
        }
    }
}
