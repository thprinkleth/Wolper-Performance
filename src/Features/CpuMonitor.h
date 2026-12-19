#pragma once

#include <memory>
#include <string>
#include <vector>

// CPU topology and per-CPU load for the dedicated core.
namespace CpuMonitor {
    // One logical processor's CPU set.
    struct CpuSet {
        unsigned long id = 0;
        int cpu = 0;  // Logical processor number, as Task Manager shows it.
        int core = 0; // Equal for SMT siblings; not a position.
        int efficiencyClass = 0;
        int schedulingClass = 0;
        // The core's last-level cache is larger than other cores' (the die
        // with 3D V-Cache on a two-die Ryzen X3D).
        bool extraCache = false;
    };
    // Every CPU set of this PC, ordered by core, then CPU.
    std::vector<CpuSet> SystemCpuSets();
    // The CPU sets this process may use: the system's, less any its affinity
    // mask leaves out.
    std::vector<CpuSet> UsableCpuSets();
    // Physical cores with extra cache; 0 when every core has the same cache.
    int ExtraCacheCores();
    bool HasExtraCache(int cpu);

    // Running totals in 100 ns units, indexed by logical processor. Total
    // includes idle time.
    struct CpuTimes {
        long long idle = 0;
        long long total = 0;
        long long interrupts = 0;
    };
    std::vector<CpuTimes> ReadCpuTimes();

    struct ProcessShare {
        std::string name;
        float share = 0.f; // Fraction of this CPU's time.
    };
    struct Cpu {
        CpuSet set;
        int coreNumber = 0; // Physical cores numbered from 0.
        float usage = 0.f;
        float interrupts = 0.f; // Fraction spent in interrupts and DPCs.
        // Busiest first. Windows does not report where another process's
        // threads ran, so each thread counts toward its ideal processor,
        // which the scheduler uses whenever that CPU is free.
        std::vector<ProcessShare> processes;
    };
    struct Snapshot {
        std::vector<Cpu> cpus; // Grouped by physical core.
    };

    // A thread that runs on one known CPU, whatever its ideal processor.
    struct PinnedThread {
        unsigned long thread = 0;
        int cpu = -1; // Negative while the thread is not pinned.
    };

    // UI thread. Samples once per second on a worker until a few seconds
    // after the last call. Returns null until the first two samples exist,
    // then the latest snapshot, which outlives the worker.
    std::shared_ptr<const Snapshot> Watch(PinnedThread game, PinnedThread render);
} // namespace CpuMonitor
