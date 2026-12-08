#pragma once
// Phase 07: bounded, synchronous native worker pool. The calling thread owns
// the Maya context, cache, profiling and progress. Workers receive only pure
// native row ranges; they must not access Maya or call the profiler.
#include "sbr_profile.hpp"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace skin_brush { namespace parallel {
constexpr unsigned max_lanes = 8; // includes caller
// Conservative automatic grains: measured dispatch overhead dominated short
// strokes on the test host. Explicit thread settings bypass these thresholds.
constexpr std::size_t smooth_grain = 8192;
constexpr std::size_t normalize_grain = 8192;
constexpr std::size_t constraints_grain = 4096;
constexpr std::size_t pose_sample_grain = 4096;
constexpr std::size_t svd_grain = 1024;
constexpr std::size_t matrix_grain = 2048;
constexpr std::size_t gradient_grain = 2048;
inline bool& in_job() { static thread_local bool value = false; return value; }
struct JobGuard {
    JobGuard() { in_job() = true; }
    ~JobGuard() { in_job() = false; }
    JobGuard(const JobGuard&) = delete;
    JobGuard& operator=(const JobGuard&) = delete;
};
inline unsigned automatic_limit(unsigned hardware) {
    // Conservative cap to leave resources for Maya's evaluation and UI.
    return std::min(4u, std::max(1u, hardware / 2u));
}
inline unsigned hardware_limit() { static const unsigned limit=automatic_limit(std::thread::hardware_concurrency()); return limit; }
inline std::atomic<unsigned>& setting() { static std::atomic<unsigned> count(0); return count; }
inline unsigned requested() { return setting().load(std::memory_order_relaxed); }
inline void configure(unsigned count) {
    if (in_job() || count > max_lanes) throw std::invalid_argument("SBR: parallelThreads must be 0 through 8, outside a worker job");
    setting().store(count, std::memory_order_relaxed);
}
inline unsigned lanes_for(std::size_t count, std::size_t grain) {
    if (!count) return 0;
    const unsigned chosen = requested();
    // Explicit count is a diagnostic/user override; automatic mode requires
    // at least grain rows per lane. Never start workers for an empty range.
    const std::size_t budget = chosen ? chosen : std::min<std::size_t>(hardware_limit(), std::max<std::size_t>(1, count / std::max<std::size_t>(1, grain)));
    return static_cast<unsigned>(std::min(count, budget));
}
inline std::size_t boundary(std::size_t count, unsigned lanes, unsigned lane) {
    // Avoid count*lane overflow. Contiguous static partition, exact coverage.
    return (count / lanes) * lane + std::min<std::size_t>(count % lanes, lane);
}
class Pool {
public:
    using Task = std::function<void(unsigned,std::size_t,std::size_t)>;
    Pool() = default;
    ~Pool() { shutdown(); }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    void run(std::size_t count, unsigned lanes, const Task& fn) {
        if (!count) return;
        if (in_job()) throw std::logic_error("SBR: nested native dispatch is not supported");
        if (!lanes || lanes > max_lanes || lanes > count) throw std::invalid_argument("SBR: invalid worker range");
        std::lock_guard<std::mutex> dispatch(_dispatch);
        if (lanes == 1) { JobGuard guard; fn(0, 0, count); return; }
        // Reserve once before creating any threads. If thread creation fails,
        // no job has started; already created workers remain safely idle.
        _workers.reserve(max_lanes - 1);
        while (_workers.size() < lanes - 1) {
            const unsigned lane = static_cast<unsigned>(_workers.size()) + 1;
            std::uint64_t initial;
            { std::lock_guard<std::mutex> lock(_mutex); initial = _epoch; }
            _workers.emplace_back([this,lane,initial] { worker(lane, initial); });
        }
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _count = count; _lanes = lanes; _pending = lanes - 1;
            _error = nullptr; _task = &fn; ++_epoch;
        }
        _ready.notify_all();
        execute(fn, count, lanes, 0);
        std::exception_ptr error;
        {
            std::unique_lock<std::mutex> lock(_mutex);
            _done.wait(lock, [this] { return _pending == 0; });
            error = _error; _error = nullptr; _task = nullptr;
        }
        // All lanes are joined at the barrier even on failure. No callable,
        // reference or exception may outlive the synchronous dispatch.
        if (error) std::rethrow_exception(error);
    }
    void shutdown() {
        if (in_job()) throw std::logic_error("SBR: cannot shut down workers from a native job");
        std::lock_guard<std::mutex> dispatch(_dispatch);
        { std::lock_guard<std::mutex> lock(_mutex); _stopping = true; }
        _ready.notify_all();
        for (auto& t : _workers) if (t.joinable()) t.join();
        _workers.clear();
        { std::lock_guard<std::mutex> lock(_mutex); _stopping = false; _task = nullptr; _error = nullptr; }
    }
    std::size_t worker_count() {
        if (in_job()) throw std::logic_error("SBR: worker query inside native job");
        std::lock_guard<std::mutex> lock(_dispatch); return _workers.size();
    }
private:
    void execute(const Task& fn, std::size_t count, unsigned lanes, unsigned lane) {
        try { JobGuard guard; fn(lane, boundary(count, lanes, lane), boundary(count, lanes, lane+1)); }
        catch (...) {
            std::lock_guard<std::mutex> lock(_mutex);
            if (!_error) _error = std::current_exception();
        }
    }
    void worker(unsigned lane, std::uint64_t seen) {
        for (;;) {
            const Task* fn; std::size_t count; unsigned lanes;
            {
                std::unique_lock<std::mutex> lock(_mutex);
                _ready.wait(lock, [&] { return _stopping || _epoch != seen; });
                if (_stopping) return;
                seen = _epoch;
                if (lane >= _lanes || !_task) continue;
                fn = _task; count = _count; lanes = _lanes;
            }
            execute(*fn, count, lanes, lane);
            { std::lock_guard<std::mutex> lock(_mutex); if (--_pending == 0) _done.notify_one(); }
        }
    }
    std::mutex _dispatch, _mutex;
    std::condition_variable _ready, _done;
    std::vector<std::thread> _workers;
    const Task* _task = nullptr;
    std::exception_ptr _error;
    std::uint64_t _epoch = 0;
    std::size_t _count = 0;
    unsigned _lanes = 0, _pending = 0;
    bool _stopping = false;
};
// One pool across translation units; explicitly joined on successful plugin
// unload (also safe to restart after a failed unload or a diagnostic clear).
inline Pool& pool() { static Pool value; return value; }
inline void shutdown() { pool().shutdown(); }
inline void report(unsigned lanes) {
    // Main-thread-only profiling. No worker calls into the shared Record.
    profile::set("parallel_requested_threads", requested());
    profile::maximum("parallel_max_threads", lanes);
    profile::add(lanes > 1 ? "parallel_dispatches" : "serial_dispatches");
}
template<class F>
inline void run_chunks(std::size_t count, unsigned lanes, const F& fn) {
    if (!count) return;
    if (in_job()) throw std::logic_error("SBR: nested native dispatch is not supported");
    report(lanes);
    if (lanes == 1) { JobGuard guard; fn(0,0,count); } // allocation-free fast path
    else pool().run(count,lanes,fn);
}
template<class F>
inline void for_rows(std::size_t count, std::size_t grain, const F& fn) {
    run_chunks(count, lanes_for(count,grain), [&](unsigned lane,std::size_t first,std::size_t last) {
        for (std::size_t i=first;i<last;++i) fn(lane,i);
    });
}
}} // namespace skin_brush::parallel
