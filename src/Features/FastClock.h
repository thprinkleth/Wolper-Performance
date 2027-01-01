#pragma once

#include <atomic>
#include <cstdint>

#if defined(_WIN32)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif

// Zero-syscall monotonic clock in QueryPerformanceCounter tick units.
// On native Windows, QueryPerformanceCounter already reads the invariant TSC
// in user space via KUSER_SHARED_DATA, so this delegates directly to QPC.
// Under Wine/Proton, every QueryPerformanceCounter crosses the PE->Unix
// syscall dispatcher into ntdll.so -> clock_gettime; when the CPU advertises
// an invariant TSC, this calibrates once against QPC without blocking and
// serves subsequent reads in user space via RDTSC with seamless QPC continuity.
namespace FastClock {
    namespace detail {
        struct State {
            std::atomic<bool> ready{false};
            std::int64_t baseQpc = 0;
            std::uint64_t baseTsc = 0;
            std::uint64_t mul = 0;
        };

        extern State g_state;

        inline std::uint64_t ReadTsc() {
            return __rdtsc();
        }

        inline std::uint64_t MulShift40(const std::uint64_t delta, const std::uint64_t mul) {
#if defined(__SIZEOF_INT128__)
            return static_cast<std::uint64_t>((static_cast<unsigned __int128>(delta) * mul) >> 40);
#elif defined(_MSC_VER) && defined(_M_X64)
            std::uint64_t high = 0;
            const std::uint64_t low = _umul128(delta, mul, &high);
            return __shiftright128(low, high, 40);
#else
            return static_cast<std::uint64_t>(static_cast<long double>(delta) * static_cast<long double>(mul) / 1099511627776.0L);
#endif
        }

        std::int64_t SlowTicks();
    } // namespace detail

    std::int64_t Frequency();
    double InverseFrequency();

    inline std::int64_t Ticks() {
        if (detail::g_state.ready.load(std::memory_order_acquire)) [[likely]] {
            const std::uint64_t tsc = detail::ReadTsc();
            const std::uint64_t delta = tsc > detail::g_state.baseTsc ? tsc - detail::g_state.baseTsc : 0;
            return detail::g_state.baseQpc + static_cast<std::int64_t>(detail::MulShift40(delta, detail::g_state.mul));
        }
        return detail::SlowTicks();
    }

    inline double Seconds() {
        return static_cast<double>(Ticks()) * InverseFrequency();
    }
} // namespace FastClock
