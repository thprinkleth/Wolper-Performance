#include "FastClock.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <emmintrin.h>

#if defined(_WIN32)
#include <intrin.h>
#include <windows.h>
#else
#include <cpuid.h>
#include "windows.h"
#endif

namespace {
    // Wait for 100 ms of natural elapsed wall time between the seed sample and
    // calibration sample so frequency accuracy is within ~10 ppm with zero
    // startup Sleep/blocking.
    constexpr std::int64_t kCalibrationDivisor = 10; // 1 / 10 s = 100 ms
    constexpr std::uint64_t kMinTscHz = 500'000'000ull;
    constexpr std::uint64_t kMaxTscHz = 20'000'000'000ull;
    constexpr int kBracketAttempts = 4;
    // Under ~50k cycles (~10-15 us) is unpreempted.
    constexpr std::uint64_t kMaxBracketSpan = 50'000ull;
    constexpr int kMaxCalibrationRetries = 4;

    enum class Phase : int {
        Unseeded = 0,
        Seeding = 1,
        Seeded = 2,
        Calibrating = 3,
        Done = 4,
    };

    enum class Eligibility : int {
        Unknown = -1,
        No = 0,
        Yes = 1,
    };

    std::atomic<Phase> g_phase{Phase::Unseeded};
    std::int64_t g_seedQpc = 0;
    std::uint64_t g_seedTsc = 0;
    int g_calibrationRetries = 0;

    bool IsWine() {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll && GetProcAddress(ntdll, "wine_get_version");
    }

    bool HasInvariantTsc() {
#if defined(_WIN32)
        int regs[4]{};
        __cpuid(regs, static_cast<int>(0x80000000u));
        if (static_cast<unsigned>(regs[0]) < 0x80000007u) return false;
        __cpuid(regs, static_cast<int>(0x80000007u));
        return (static_cast<unsigned>(regs[3]) & (1u << 8)) != 0;
#elif defined(__x86_64__) || defined(_M_X64)
        unsigned eax = 0;
        unsigned ebx = 0;
        unsigned ecx = 0;
        unsigned edx = 0;
        if (!__get_cpuid(0x80000000u, &eax, &ebx, &ecx, &edx) || eax < 0x80000007u) return false;
        if (!__get_cpuid(0x80000007u, &eax, &ebx, &ecx, &edx)) return false;
        return (edx & (1u << 8)) != 0;
#else
        return false;
#endif
    }

    struct Sample {
        std::int64_t qpc = 0;
        std::uint64_t tsc = 0;
    };

    // Takes a QPC reading tightly bracketed by serialized RDTSC reads to
    // reject samples split by a preemption or reordered out of order.
    Sample TakeBracketedSample() {
        for (int attempt = 0; attempt < kBracketAttempts; ++attempt) {
            _mm_lfence();
            const std::uint64_t before = FastClock::detail::ReadTsc();
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            _mm_lfence();
            const std::uint64_t after = FastClock::detail::ReadTsc();
            if (after < before) continue;
            const std::uint64_t span = after - before;
            if (span < kMaxBracketSpan) {
                return {qpc.QuadPart, before + span / 2};
            }
        }
        return {};
    }

    std::uint64_t ComputeMul40(const std::uint64_t dqpc, const std::uint64_t dtsc) {
#if defined(__SIZEOF_INT128__)
        return static_cast<std::uint64_t>(((static_cast<unsigned __int128>(dqpc) << 40) + dtsc / 2) / dtsc);
#elif defined(_MSC_VER) && defined(_M_X64)
        std::uint64_t high = dqpc >> 24;
        std::uint64_t low = dqpc << 40;
        const std::uint64_t half = dtsc / 2;
        if (low > ~half) ++high;
        low += half;
        if (high >= dtsc) return 0;
        std::uint64_t remainder = 0;
        return _udiv128(high, low, dtsc, &remainder);
#else
        return static_cast<std::uint64_t>((static_cast<long double>(dqpc) * 1099511627776.0L + static_cast<long double>(dtsc) * 0.5L) / static_cast<long double>(dtsc));
#endif
    }

    std::uint64_t ComputeTscHz(const std::uint64_t dtsc, const std::uint64_t qpcFreq, const std::uint64_t dqpc) {
#if defined(__SIZEOF_INT128__)
        return static_cast<std::uint64_t>((static_cast<unsigned __int128>(dtsc) * qpcFreq) / dqpc);
#elif defined(_MSC_VER) && defined(_M_X64)
        std::uint64_t high = 0;
        const std::uint64_t low = _umul128(dtsc, qpcFreq, &high);
        if (high >= dqpc) return 0;
        std::uint64_t remainder = 0;
        return _udiv128(high, low, dqpc, &remainder);
#else
        return static_cast<std::uint64_t>(static_cast<long double>(dtsc) * static_cast<long double>(qpcFreq) / static_cast<long double>(dqpc));
#endif
    }

    std::atomic<std::int64_t> g_frequency{0};
    std::atomic<double> g_inverseFrequency{0.0};
    std::atomic<Eligibility> g_eligible{Eligibility::Unknown};

    bool Eligible() {
        const Eligibility cached = g_eligible.load(std::memory_order_acquire);
        if (cached != Eligibility::Unknown) return cached == Eligibility::Yes;
        const bool ok = IsWine() && HasInvariantTsc();
        g_eligible.store(ok ? Eligibility::Yes : Eligibility::No, std::memory_order_release);
        return ok;
    }
} // namespace

namespace FastClock {
    namespace detail {
        State g_state;

        std::int64_t SlowTicks() {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            if (!Eligible()) return now.QuadPart;

            Phase phase = g_phase.load(std::memory_order_acquire);
            if (phase == Phase::Unseeded && g_phase.compare_exchange_strong(phase, Phase::Seeding, std::memory_order_acq_rel)) {
                const Sample seed = TakeBracketedSample();
                if (seed.tsc != 0 && Frequency() >= 1000) {
                    g_seedQpc = seed.qpc;
                    g_seedTsc = seed.tsc;
                    g_phase.store(Phase::Seeded, std::memory_order_release);
                    return seed.qpc;
                }
                if (seed.tsc == 0 && ++g_calibrationRetries < kMaxCalibrationRetries) {
                    g_phase.store(Phase::Unseeded, std::memory_order_release);
                    return now.QuadPart;
                }
                g_phase.store(Phase::Done, std::memory_order_release);
                return now.QuadPart;
            }

            if (phase == Phase::Seeded) {
                const std::int64_t freq = Frequency();
                const std::int64_t minElapsed = (std::max)(freq / kCalibrationDivisor, std::int64_t{1});
                if (now.QuadPart > g_seedQpc && now.QuadPart - g_seedQpc >= minElapsed && g_phase.compare_exchange_strong(phase, Phase::Calibrating, std::memory_order_acq_rel)) {
                    const Sample end = TakeBracketedSample();
                    if (end.tsc == 0) {
                        if (++g_calibrationRetries < kMaxCalibrationRetries) {
                            g_phase.store(Phase::Seeded, std::memory_order_release);
                        } else {
                            g_phase.store(Phase::Done, std::memory_order_release);
                        }
                        return now.QuadPart;
                    }
                    if (end.qpc > g_seedQpc && end.tsc > g_seedTsc) {
                        const auto dqpc = static_cast<std::uint64_t>(end.qpc - g_seedQpc);
                        const std::uint64_t dtsc = end.tsc - g_seedTsc;
                        const std::uint64_t tscHz = ComputeTscHz(dtsc, static_cast<std::uint64_t>(freq), dqpc);
                        if (tscHz >= kMinTscHz && tscHz <= kMaxTscHz) {
                            const std::uint64_t mul = ComputeMul40(dqpc, dtsc);
                            if (mul > 0 && mul < (1ull << 40)) {
                                g_state.baseQpc = end.qpc;
                                g_state.baseTsc = end.tsc;
                                g_state.mul = mul;
                                g_state.ready.store(true, std::memory_order_release);
                                g_phase.store(Phase::Done, std::memory_order_release);
                                return end.qpc;
                            }
                        }
                    }
                    // Calibration rejected (e.g. unstable TSC): stay on QPC.
                    g_phase.store(Phase::Done, std::memory_order_release);
                    return end.qpc ? end.qpc : now.QuadPart;
                }
            }

            return now.QuadPart;
        }
    } // namespace detail

    std::int64_t Frequency() {
        std::int64_t freq = g_frequency.load(std::memory_order_acquire);
        if (freq > 0) [[likely]]
            return freq;
        LARGE_INTEGER value{};
        QueryPerformanceFrequency(&value);
        freq = (std::max)(static_cast<std::int64_t>(value.QuadPart), std::int64_t{1});
        g_inverseFrequency.store(1.0 / static_cast<double>(freq), std::memory_order_relaxed);
        g_frequency.store(freq, std::memory_order_release);
        return freq;
    }

    double InverseFrequency() {
        if (g_frequency.load(std::memory_order_acquire) <= 0) Frequency();
        return g_inverseFrequency.load(std::memory_order_relaxed);
    }
} // namespace FastClock
