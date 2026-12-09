#ifdef __x86_64__
#include <thor-internal/arch/pmc-amd.hpp>
#include <thor-internal/arch/pmc-intel.hpp>
#include <thor-internal/arch/user-profile.hpp>
#endif
#include <thor-internal/coroutine.hpp>
#include <thor-internal/cpu-state.hpp>
#include <thor-internal/fiber.hpp>
#include <thor-internal/kernel-io.hpp>
#include <thor-internal/main.hpp>
#include <thor-internal/profile.hpp>
#include <thor-internal/timer.hpp>
#include <thor-internal/arch-generic/timer.hpp>

namespace thor {

bool wantKernelProfile = false;
bool wantUserProfile = false;

namespace {
	std::atomic<bool> profileAllThreads{false};
	// Starts at 1 such that new threads (announced generation 0) are always described.
	std::atomic<uint32_t> profileGeneration{1};
}

bool userProfileAllThreads() {
	return profileAllThreads.load(std::memory_order_relaxed);
}

uint32_t userProfileGeneration() {
	return profileGeneration.load(std::memory_order_relaxed);
}

void setUserProfileAllThreads(bool enable) {
	// Describe all threads again in the new session.
	if(enable)
		profileGeneration.fetch_add(1, std::memory_order_relaxed);
	profileAllThreads.store(enable, std::memory_order_relaxed);
}

namespace {
	frg::manual_box<LogRingBuffer> globalProfileRing;
	frg::manual_box<LogRingBuffer> globalUserProfileRing;

#ifdef __x86_64__
	// Moves all available records from a per-CPU ring to a global ring.
	// Returns true if any record was moved.
	bool drainRing(SingleContextRecordRing *local, uint64_t &deqPtr,
			LogRingBuffer *global, char *buffer, size_t bufferSize) {
		bool any = false;
		while(true) {
			auto [success, recordPtr, newPtr, size] = local->dequeueAt(
					deqPtr, buffer, bufferSize);
			deqPtr = newPtr;
			if(!success)
				return any;
			assert(size);
			assert(size <= bufferSize);
			global->enqueue(buffer, size);
			any = true;
		}
	}

	// Dump the per-CPU profiling data to the global ring buffers.
	coroutine<void> copyProfileRing() {
		infoLogger() << "thor: Profiling on CPU " << getCpuData()->cpuIndex << frg::endlog;
		// The rings must be published before the PMC is enabled.
		if(wantKernelProfile)
			getCpuData()->localProfileRing = frg::construct<SingleContextRecordRing>(*kernelAlloc);
		if(wantUserProfile)
			getCpuData()->localUserProfileRing = frg::construct<SingleContextRecordRing>(*kernelAlloc);

		if(getGlobalCpuFeatures()->profileFlags & CpuFeatures::profileIntelSupported) {
			initializeIntelPmc();
			getCpuData()->profileMechanism.store(ProfileMechanism::intelPmc,
					std::memory_order_release);
			setIntelPmc();
		}else{
			assert(getGlobalCpuFeatures()->profileFlags & CpuFeatures::profileAmdSupported);
			getCpuData()->profileMechanism.store(ProfileMechanism::amdPmc,
					std::memory_order_release);
			setAmdPmc();
		}

		uint64_t kernelDeqPtr = 0;
		uint64_t userDeqPtr = 0;
		while(true) {
			bool any = false;
			if(auto *local = getCpuData()->localProfileRing) {
				char buffer[128];
				any |= drainRing(local, kernelDeqPtr, globalProfileRing.get(),
						buffer, sizeof(buffer));
			}
			if(auto *local = getCpuData()->localUserProfileRing) {
				char buffer[userProfileMaxRecordSize];
				any |= drainRing(local, userDeqPtr, globalUserProfileRing.get(),
						buffer, sizeof(buffer));
			}
			if(!any)
				co_await generalTimerEngine()->sleepFor(1'000'000);
		}
	}
#endif

	initgraph::Task initProfilingSinks{&globalInitEngine, "generic.init-profiling-sinks",
		initgraph::Requires{getFibersAvailableStage(),
			getIoChannelsDiscoveredStage()},
		[] {
			if(auto *ring = getGlobalProfileRing())
				spawnOnWorkQueue(*kernelAlloc, WorkQueue::generalQueue().lock(),
						dumpRingToChannel(ring, "kernel-profile", 2048));

			if(auto *ring = getGlobalUserProfileRing())
				spawnOnWorkQueue(*kernelAlloc, WorkQueue::generalQueue().lock(),
						dumpRingToChannel(ring, "user-profile", userProfileMaxRecordSize));
		}
	};
}

void initializeProfile() {
#ifdef __x86_64__
	if(!wantKernelProfile && !wantUserProfile)
		return;

	if(!(getGlobalCpuFeatures()->profileFlags & CpuFeatures::profileIntelSupported)
			&& !(getGlobalCpuFeatures()->profileFlags & CpuFeatures::profileAmdSupported)) {
		urgentLogger() << "thor: Profiling was requested but"
				" no hardware support is available" << frg::endlog;
		wantKernelProfile = false;
		wantUserProfile = false;
		return;
	}

	if(wantKernelProfile) {
		void *profileMemory = kernelAlloc->allocate(1 << 20);
		globalProfileRing.initialize(reinterpret_cast<uintptr_t>(profileMemory), 1 << 20);
	}
	if(wantUserProfile) {
		initializeUserProfileSampling();
		void *profileMemory = kernelAlloc->allocate(1 << 22);
		globalUserProfileRing.initialize(reinterpret_cast<uintptr_t>(profileMemory), 1 << 22);
	}

	// The APs have not booted yet, so their general WQs do not exist yet.
	for (size_t c = 0; c < getCpuCount(); ++c) {
		spawnOnWorkQueue(*kernelAlloc, WorkQueue::generalQueue().lock(),
				[] (CpuData *cpu) -> coroutine<void> {
			// async_wait_if() only waits for a single raise(), but cpuStateEvent()
			// is raised whenever *any* CPU comes online. Hence, we need to loop.
			while(cpu->cpuState.load(std::memory_order_acquire) != CpuState::online) {
				co_await cpuStateEvent().async_wait_if([&] {
					return cpu->cpuState.load(std::memory_order_acquire) != CpuState::online;
				});
			}
			spawnOnWorkQueue(*kernelAlloc, cpu->generalWorkQueue, copyProfileRing());
		}(getCpuData(c)));
	}
#endif
}

void emitUserProfileMmap(AddressSpace *space, uintptr_t address, size_t size,
		uintptr_t offset, frg::string_view path) {
	if(!globalUserProfileRing.valid())
		return;

	auto pathLength = frg::min(path.size(), userProfileMaxPathLength - 1);
	UserProfileMmap record{};
	record.header.type = userProfileMmapRecord;
	record.header.size = (sizeof(UserProfileMmap) + pathLength + 1 + 7) & ~size_t(7);
	record.pathLength = pathLength;
	record.timestamp = getClockNanos();
	record.addressSpace = reinterpret_cast<uintptr_t>(space);
	record.address = address;
	record.size = size;
	record.offset = offset;

	char tail[userProfileMaxPathLength + 8]{};
	memcpy(tail, path.data(), pathLength);
	frg::span<const char> pieces[] = {
		{reinterpret_cast<const char *>(&record), sizeof(record)},
		{tail, record.header.size - sizeof(record)},
	};
	globalUserProfileRing->enqueue({pieces, 2});
}

void emitUserProfileMunmap(AddressSpace *space, uintptr_t address, size_t size) {
	if(!globalUserProfileRing.valid())
		return;

	UserProfileMunmap record{};
	record.header.type = userProfileMunmapRecord;
	record.header.size = sizeof(record);
	record.timestamp = getClockNanos();
	record.addressSpace = reinterpret_cast<uintptr_t>(space);
	record.address = address;
	record.size = size;
	globalUserProfileRing->enqueue(&record, sizeof(record));
}

LogRingBuffer *getGlobalUserProfileRing() {
	if(!globalUserProfileRing.valid())
		return nullptr;
	return globalUserProfileRing.get();
}

LogRingBuffer *getGlobalProfileRing() {
	if(!globalProfileRing.valid())
		return nullptr;
	return globalProfileRing.get();
}

} // namespace thor
