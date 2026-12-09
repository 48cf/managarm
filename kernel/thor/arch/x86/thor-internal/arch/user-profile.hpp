#pragma once

#include <thor-internal/arch/cpu.hpp>

namespace thor {

struct CpuData;

// Records the RAM ranges that the NMI handler may read from. Call before enabling the PMCs.
void initializeUserProfileSampling();

// Called from the NMI handler on PMC overflow.
// Writes a sample to the CPU's user-profile ring if the active thread has profiling enabled,
// or for any context if all threads are profiled (see userProfileAllThreads()).
// wasIdle: whether the CPU was halted in the idle loop when the NMI arrived.
void emitUserProfileSample(CpuData *cpuData, NmiImageAccessor image, bool wasIdle);

} // namespace thor
