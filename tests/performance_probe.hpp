// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <sys/resource.h>
#endif

// Test executable only. All storage is reserved before warmup. Missing counters
// are negative, never inferred from the absence of a scheduler event.
namespace probe
{
using runtime_test::Require;
using Clock = std::chrono::steady_clock;
using Count = long long;

inline Count Now()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

struct Counters
{
    Count Voluntary = -1, Involuntary = -1, Minor = -1, Major = -1;
    Count Raw = -1, Thread = -1;
};

inline Counters Read() noexcept
{
    Counters c;
#if defined(__linux__)
    rusage stats{};
    if (getrusage(RUSAGE_THREAD, &stats) == 0)
    {
        c.Voluntary = stats.ru_nvcsw;
        c.Involuntary = stats.ru_nivcsw;
        c.Minor = stats.ru_minflt;
        c.Major = stats.ru_majflt;
    }
    timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts) == 0)
        c.Raw = ts.tv_sec * 1000000000LL + ts.tv_nsec;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
        c.Thread = ts.tv_sec * 1000000000LL + ts.tv_nsec;
#elif defined(_WIN32)
    LARGE_INTEGER stamp{};
    if (QueryPerformanceCounter(&stamp)) c.Raw = stamp.QuadPart;
    FILETIME created{}, exited{}, kernel{}, user{};
    if (GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))
    {
        auto ticks = [](FILETIME t) { return (Count(t.dwHighDateTime) << 32) + t.dwLowDateTime; };
        c.Thread = (ticks(kernel) + ticks(user)) * 100;
    }
#endif
    return c;
}

inline Count Delta(Count a, Count b)
{
    return a < 0 || b < a ? -1 : b - a;
}

inline void Emit(const Counters& a, const Counters& b)
{
    std::printf(",%lld,%lld,%lld,%lld,%lld,%lld", Delta(a.Voluntary, b.Voluntary),
        Delta(a.Involuntary, b.Involuntary), Delta(a.Minor, b.Minor), Delta(a.Major, b.Major),
        Delta(a.Thread, b.Thread), Delta(a.Raw, b.Raw));
}

inline void Identity()
{
#if defined(_WIN32)
    LARGE_INTEGER frequency{};
    REQUIRE(QueryPerformanceFrequency(&frequency));
    std::fprintf(stderr, "LF_CLOCK qpc %lld cycles %lu %lu\n", frequency.QuadPart,
        GetCurrentProcessId(), GetCurrentThreadId());
#elif defined(__linux__)
    std::fprintf(stderr, "LF_CLOCK monotonic_raw 1000000000 ns %d %ld\n", getpid(), syscall(SYS_gettid));
#else
    std::fprintf(stderr, "LF_CLOCK unavailable 0 unavailable -1 -1\n");
#endif
}

struct Frame
{
    Counters Before, After, Enter, Leave;
    unsigned Samples = 0;
};

inline thread_local Frame* Current = nullptr;

inline void Begin(Frame& row)
{
    Current = &row;
    row.Before = Read();
}

inline void SampleGC() noexcept
{
    if (Current)
    {
        auto& c = Current->Samples++ == 0 ? Current->Enter : Current->Leave;
        c = Read();
    }
}

inline void End()
{
    Current->After = Read();
    Current = nullptr;
}

inline void EmitFrame(const Frame& f)
{
    REQUIRE(f.Samples == 0 || f.Samples == 2);
    Emit(f.Before, f.After);
    Emit(f.Enter, f.Leave);
}

inline int Core()
{
#if defined(_WIN32)
    return static_cast<int>(GetCurrentProcessorNumber());
#elif defined(__linux__)
    return sched_getcpu();
#else
    return -1;
#endif
}

// This path runs before constructing a World or initializing a VM.
inline void Control(unsigned seconds, bool calibration, bool selfTest)
{
    REQUIRE(seconds > 0 && seconds <= 1800);
    Identity();
    struct Event
    {
        Count Stamp, Wall, ReadCost;
        int First, Last;
        Counters Before, After;
        unsigned Kind;
    };
    std::vector<Event> samples;
    samples.reserve(65536);
    std::vector<unsigned char> pages(1024 * 1024, 1);
    std::atomic<bool> stop{false};
    std::thread competitor;
    if (selfTest)
        competitor = std::thread([&] { while (!stop.load(std::memory_order_relaxed)) std::this_thread::yield(); });
    const auto epoch = Now();
    Count n = 0, peak = 0, slow = 0, cost = 0, dropped = 0;
    std::uint64_t value = 1;
    do
    {
        const auto startRead = Now();
        const auto first = Core();
        const auto a = Read();
        const auto start = Now();
        const unsigned kind = selfTest ? static_cast<unsigned>(n % 3) + 1 : 0;
        if (kind == 1)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        else if (kind == 2)
            std::this_thread::yield();
        else if (kind == 3)
        {
            for (std::size_t page = 0; page < pages.size(); page += 4096)
                value += ++pages[page];
        }
        else if (!calibration)
            for (int i = 0; i < 1600; ++i) value = (value ^ (value >> 13)) * 2654435761u + 1;
        const auto wall = Now() - start;
        const auto b = Read();
        const int last = Core();
        const auto readCost = start - startRead;
        cost += readCost;
        peak = (std::max)(peak, wall);
        ++n;
        if (wall >= 100000) ++slow;
        if (wall >= 100000 || first != last || n <= 512 || n % 65536 == 0 || selfTest)
        {
            if (samples.size() < samples.capacity())
                samples.push_back({start, wall, readCost, first, last, a, b, kind});
            else
                ++dropped;
        }
    } while (Now() - epoch < Count(seconds) * 1000000000);
    const auto elapsed = Now() - epoch;
    stop = true;
    if (competitor.joinable()) competitor.join();
    std::fprintf(stderr, "LF_CONTROL %lld %lld %lld %lld %lld %lld %llu\n", n, elapsed, peak,
        slow, cost / n, dropped, static_cast<unsigned long long>(value));
    std::puts("stamp,wall,readCost,core0,core1,kind,voluntary,involuntary,minor,major,threadNs,rawDelta");
    for (const auto& s : samples)
    {
        std::printf("%lld,%lld,%lld,%d,%d,%u", s.Stamp, s.Wall, s.ReadCost, s.First, s.Last, s.Kind);
        Emit(s.Before, s.After);
        std::puts("");
    }
}
}
