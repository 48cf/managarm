#include <string.h>

#include <eir/interface.hpp>
#include <thor-internal/address-space.hpp>
#include <thor-internal/cpu-data.hpp>
#include <thor-internal/hierarchy.hpp>
#include <thor-internal/kcov.hpp>
#include <thor-internal/physical.hpp>
#include <thor-internal/profile.hpp>
#include <thor-internal/ring-buffer.hpp>
#include <thor-internal/thread.hpp>
#include <thor-internal/arch-generic/timer.hpp>
#include <thor-internal/arch/paging.hpp>
#include <thor-internal/arch/stack.hpp>
#include <thor-internal/arch/user-profile.hpp>

extern "C" bool thorFredEnabled;

namespace thor {

bool inStub(uintptr_t ip);

namespace {

// Physical RAM that the NMI handler may read through the direct map.
// We never read anything else (e.g., MMIO that a driver mapped into its address space)
// since such reads may fault or have side effects.
struct RamRange {
	PhysicalAddr base;
	size_t length;
};
RamRange ramRanges[eirMaxMemoryRegions];
size_t numRamRanges = 0;

THOR_KCOV_DISABLED bool isRam(PhysicalAddr pa, size_t size) {
	for(size_t i = 0; i < numRamRanges; ++i) {
		if(pa >= ramRanges[i].base && pa - ramRanges[i].base + size <= ramRanges[i].length)
			return true;
	}
	return false;
}

THOR_KCOV_DISABLED uint64_t loadPhysicalWord(PhysicalAddr pa) {
	auto ptr = reinterpret_cast<uint64_t *>(mapDirectPhysical(pa));
	return __atomic_load_n(ptr, __ATOMIC_RELAXED);
}

// Reads an aligned 64-bit word from user (or kernel) memory without taking page faults
// by walking the (4-level) page tables in software.
// This is safe in NMI context: it takes no locks and only reads RAM through the direct map.
// Racing with unmaps may yield stale data (i.e., bogus frames) but never crashes.
THOR_KCOV_DISABLED bool peekWord(PhysicalAddr root, uintptr_t va, bool user, uint64_t &out) {
	if(va & (sizeof(uint64_t) - 1))
		return false;
	if(user ? va >= 0x0000'8000'0000'0000 : va < 0xFFFF'8000'0000'0000)
		return false;

	PhysicalAddr table = root;
	for(int level = 3; level >= 0; --level) {
		auto index = (va >> (12 + 9 * level)) & 0x1FF;
		auto ptePa = table + index * sizeof(uint64_t);
		if(!isRam(ptePa, sizeof(uint64_t)))
			return false;
		auto pte = loadPhysicalWord(ptePa);
		if(!(pte & ptePresent) || (user && !(pte & pteUser)))
			return false;

		PhysicalAddr pagePa;
		uintptr_t pageSize;
		if(!level) {
			pagePa = pte & pteAddress;
			pageSize = kPageSize;
		}else if(pte & ptePageSize) {
			if(level > 2)
				return false;
			pageSize = uintptr_t{1} << (12 + 9 * level);
			// Masking also clears the PAT bit of huge page PTEs.
			pagePa = pte & pteAddress & ~(pageSize - 1);
		}else{
			table = pte & pteAddress;
			continue;
		}

		auto pa = pagePa + (va & (pageSize - 1));
		if(!isRam(pa, sizeof(uint64_t)))
			return false;
		out = loadPhysicalWord(pa);
		return true;
	}
	__builtin_unreachable();
}

THOR_KCOV_DISABLED bool peekUserWord(PhysicalAddr root, uintptr_t va, uint64_t &out) {
	return peekWord(root, va, true, out);
}

// Walks the kernel stack starting at the frame pointer bp, appending return addresses.
// Unlike walkStack(), this does not trust bp: an NMI can interrupt code that uses rbp as a
// general purpose register (or has not set up its frame yet), so every read is validated.
THOR_KCOV_DISABLED void walkKernelStack(PhysicalAddr root, uintptr_t bp,
		uint64_t *frames, size_t maxFrames, size_t &n) {
	while(bp && n < maxFrames) {
		uint64_t nextBp, retIp;
		if(!peekWord(root, bp, false, nextBp) || !peekWord(root, bp + 8, false, retIp))
			break;
		if(!retIp)
			break;
		frames[n++] = retIp;
		// Stacks grow down, so frames must move towards higher addresses.
		if(nextBp <= bp)
			break;
		bp = nextBp;
	}
}

// Walks a user stack that was built with frame pointers.
// Returns true if the walk was truncated because the buffer is full.
THOR_KCOV_DISABLED bool walkUserStack(PhysicalAddr root, uintptr_t ip, uintptr_t bp,
		uint64_t *frames, size_t maxFrames, size_t &n) {
	frames[n++] = ip;
	while(bp) {
		if(n == maxFrames)
			return true;
		uint64_t nextBp, retIp;
		if(!peekUserWord(root, bp, nextBp) || !peekUserWord(root, bp + 8, retIp))
			break;
		if(!retIp)
			break;
		frames[n++] = retIp;
		// Stacks grow down, so frames must move towards higher addresses.
		// This also guarantees termination on corrupted stacks.
		if(nextBp <= bp)
			break;
		bp = nextBp;
	}
	return false;
}

THOR_KCOV_DISABLED bool isUserCs(Word cs) {
	cs &= 0xFFFF; // FRED stores additional information in the upper bits.
	return cs == kSelUserCode || cs == kSelUserCompat;
}

} // anonymous namespace

void initializeUserProfileSampling() {
	auto region = reinterpret_cast<EirRegion *>(physicalMemoryNote->regionInfo);
	for(size_t i = 0; i < physicalMemoryNote->numRegions && i < eirMaxMemoryRegions; ++i)
		ramRanges[numRamRanges++] = {region[i].address, region[i].length};
}

// Describes a thread (once per profiling session) such that the host can attribute its samples
// even if no posix process events exist (e.g., for servers that thor loaded).
THOR_KCOV_DISABLED void announceThread(CpuData *cpuData, SingleContextRecordRing *ring,
		Thread *thread) {
	auto generation = userProfileGeneration();
	if(thread->profileAnnouncedGeneration.load(std::memory_order_relaxed) == generation)
		return;
	thread->profileAnnouncedGeneration.store(generation, std::memory_order_relaxed);

	struct {
		UserProfileThread thread;
		char name[userProfileMaxNameLength + 8];
	} record;
	memset(&record, 0, sizeof(record));

	// The hierarchy tag is immutable after the hierarchy is created, so reading it here is safe.
	frg::string_view name;
	if(auto hierarchy = thread->getHierarchy())
		name = hierarchy->tag();
	auto nameLength = frg::min(name.size(), userProfileMaxNameLength - 1);
	memcpy(record.name, name.data(), nameLength);

	auto &header = record.thread;
	header.header.type = userProfileThreadRecord;
	header.header.size = (sizeof(UserProfileThread) + nameLength + 1 + 7) & ~size_t(7);
	header.nameLength = nameLength;
	header.timestamp = getClockNanos();
	auto credentials = thread->credentials();
	memcpy(header.credentials, credentials.data(), sizeof(header.credentials));
	header.addressSpace = reinterpret_cast<uintptr_t>(thread->getAddressSpace().get());
	(void)cpuData;

	ring->enqueue(&record, header.header.size);
}

THOR_KCOV_DISABLED void emitUserProfileSample(CpuData *cpuData, NmiImageAccessor image,
		bool wasIdle) {
	auto *ring = cpuData->localUserProfileRing;
	if(!ring)
		return;
	bool allThreads = userProfileAllThreads();

	bool userMode = isUserCs(*image.cs());

	// In kernel mode, only attribute the sample to the thread if we are on its kernel stack.
	// Otherwise, activeThread may be stale (e.g., during a context switch)
	// or the CPU may execute a fiber or idle on behalf of nobody.
	auto stackTop = reinterpret_cast<uintptr_t>(cpuData->syscallStack);
	bool onThreadStack = false;
	if(!userMode) {
		auto sp = *image.sp();
		onThreadStack = stackTop && sp <= stackTop && sp >= stackTop - UniqueKernelStack::kSize;
	}

	auto *thread = cpuData->activeThread;
	if(thread && !wasIdle && (userMode || onThreadStack)) {
		if(!allThreads && !thread->profilingEnabled.load(std::memory_order_relaxed))
			return;
	}else{
		// No thread context: only sampled in system-wide mode.
		if(!allThreads)
			return;
		thread = nullptr;
	}

	if(thread)
		announceThread(cpuData, ring, thread);

	struct {
		UserProfileSample sample;
		uint64_t frames[userProfileMaxKernelFrames + userProfileMaxUserFrames];
	} record;
	memset(&record.sample, 0, sizeof(record.sample));

	uint32_t flags = 0;
	if(!(*image.rflags() & 0x200))
		flags |= userProfileIntsDisabled;
	if(!thread) {
		flags |= userProfileNoThread;
		if(wasIdle)
			flags |= userProfileIdle;
	}

	uint64_t cr3;
	asm volatile ("mov %%cr3, %0" : "=r"(cr3));
	PhysicalAddr root = cr3 & pteAddress;

	size_t numKernel = 0;
	size_t numUser = 0;
	if(userMode) {
		// We interrupted the thread in user mode.
		if(walkUserStack(root, *image.ip(), *image.bp(),
				record.frames, userProfileMaxUserFrames, numUser))
			flags |= userProfileUserTruncated;
	}else{
		flags |= userProfileInKernel;

		record.frames[numKernel++] = *image.ip();
#ifdef THOR_HAS_FRAME_POINTERS
		// The entry stubs may still run with the user-space RBP.
		if(!inStub(*image.ip()))
			walkKernelStack(root, *image.bp(), record.frames, userProfileMaxKernelFrames, numKernel);
#endif

		if(thread) {
			// All entries from user mode push a Frame at the top of the kernel stack.
			// FRED additionally stores event data and a reserved word above the frame.
			// If we interrupted an entry stub, the frame may be incomplete; skip it in that case.
			auto frameAddr = stackTop - sizeof(Frame) - (thorFredEnabled ? 16 : 0);
			auto *userFrame = reinterpret_cast<Frame *>(frameAddr);
			bool syscallFrame = !(userFrame->cs & 0xFFFF); // syscallStub pushes zero.
			if(!inStub(*image.ip()) && (syscallFrame || isUserCs(userFrame->cs))) {
				if(walkUserStack(root, userFrame->rip, userFrame->rbp,
						record.frames + numKernel, userProfileMaxUserFrames, numUser))
					flags |= userProfileUserTruncated;
			}else{
				flags |= userProfileNoUserRegs;
			}
		}
	}

	auto &sample = record.sample;
	sample.header.type = userProfileSampleRecord;
	sample.header.size = sizeof(UserProfileSample) + (numKernel + numUser) * sizeof(uint64_t);
	sample.flags = flags;
	sample.cpu = cpuData->cpuIndex;
	sample.timestamp = getClockNanos();
	if(thread) {
		auto credentials = thread->credentials();
		memcpy(sample.credentials, credentials.data(), sizeof(sample.credentials));
	}
	sample.numKernelFrames = numKernel;
	sample.numUserFrames = numUser;

	ring->enqueue(&record, sample.header.size);
}

} // namespace thor
