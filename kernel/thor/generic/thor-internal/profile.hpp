#pragma once

#include <atomic>
#include <stdint.h>
#include <frg/string.hpp>
#include <thor-internal/ring-buffer.hpp>

namespace thor {

extern bool wantKernelProfile;
extern bool wantUserProfile;

struct AddressSpace;

// Record format of the user-profile ring (and thus of user-profile.bin on the host).
// Records are concatenated without additional framing; each record starts with
// a UserProfileRecordHeader. All fields are in native (little) endianness.
struct UserProfileRecordHeader {
	uint32_t type;
	// Size of the entire record (including this header) in bytes.
	uint32_t size;
};
static_assert(sizeof(UserProfileRecordHeader) == 8);

inline constexpr uint32_t userProfileSampleRecord = 1;
inline constexpr uint32_t userProfileThreadRecord = 2;
inline constexpr uint32_t userProfileMmapRecord = 3;
inline constexpr uint32_t userProfileMunmapRecord = 4;

// The sample was taken while the CPU had interrupts disabled.
inline constexpr uint32_t userProfileIntsDisabled = 1 << 0;
// The sample was taken while the CPU executed in kernel mode.
inline constexpr uint32_t userProfileInKernel = 1 << 1;
// The user stack walk stopped because the maximal depth was reached.
inline constexpr uint32_t userProfileUserTruncated = 1 << 2;
// The user-mode registers of the thread could not be determined.
inline constexpr uint32_t userProfileNoUserRegs = 1 << 3;
// The sample was taken without a thread context (kernel fibers, work queues, IRQs, idle).
// The credentials are zero and there are no user frames.
inline constexpr uint32_t userProfileNoThread = 1 << 4;
// The sample was taken while the CPU was idle (only together with userProfileNoThread).
inline constexpr uint32_t userProfileIdle = 1 << 5;

// A PMC sample of a thread that has profiling enabled.
// Followed by numKernelFrames kernel IPs and then numUserFrames user IPs (each uint64_t).
// Both lists start at the innermost frame.
struct UserProfileSample {
	UserProfileRecordHeader header;
	uint32_t flags;
	uint32_t cpu;
	// Value of getClockNanos() (i.e., CLOCK_MONOTONIC) when the sample was taken.
	uint64_t timestamp;
	// Credentials of the sampled thread; posix maps these to PIDs/TIDs.
	char credentials[16];
	uint16_t numKernelFrames;
	uint16_t numUserFrames;
	uint32_t reserved;
};
static_assert(sizeof(UserProfileSample) == 48);

// Describes a thread the first time it is sampled in a profiling session.
// Followed by a NUL-terminated name (the thread's hierarchy tag), padded to the record size.
struct UserProfileThread {
	UserProfileRecordHeader header;
	uint32_t reserved;
	uint32_t nameLength;
	uint64_t timestamp;
	char credentials[16];
	// Identifies the address space in mmap/munmap records.
	uint64_t addressSpace;
};
static_assert(sizeof(UserProfileThread) == 48);
inline constexpr size_t userProfileMaxNameLength = 96;

// A file-backed mapping that the kernel established (e.g., for servers loaded from the initrd).
// Followed by a NUL-terminated path, padded to the record size.
struct UserProfileMmap {
	UserProfileRecordHeader header;
	uint32_t reserved;
	uint32_t pathLength;
	uint64_t timestamp;
	uint64_t addressSpace;
	uint64_t address;
	uint64_t size;
	// File offset that corresponds to address.
	uint64_t offset;
};
static_assert(sizeof(UserProfileMmap) == 56);
inline constexpr size_t userProfileMaxPathLength = 256;

struct UserProfileMunmap {
	UserProfileRecordHeader header;
	uint64_t timestamp;
	uint64_t addressSpace;
	uint64_t address;
	uint64_t size;
};
static_assert(sizeof(UserProfileMunmap) == 40);

// If set, all threads are sampled (regardless of Thread::profilingEnabled),
// as well as contexts without a thread.
bool userProfileAllThreads();
// Returns the current profiling session; incremented whenever sampling of all threads is enabled
// such that threads are described again (see UserProfileThread).
uint32_t userProfileGeneration();
void setUserProfileAllThreads(bool enable);

// Report file-backed mappings that the kernel establishes on behalf of user space.
// No-ops unless the kernel was booted with user-profile.
void emitUserProfileMmap(AddressSpace *space, uintptr_t address, size_t size,
		uintptr_t offset, frg::string_view path);
void emitUserProfileMunmap(AddressSpace *space, uintptr_t address, size_t size);

inline constexpr size_t userProfileMaxKernelFrames = 16;
inline constexpr size_t userProfileMaxUserFrames = 64;
inline constexpr size_t userProfileMaxRecordSize = sizeof(UserProfileSample)
		+ (userProfileMaxKernelFrames + userProfileMaxUserFrames) * sizeof(uint64_t);

void initializeProfile();
LogRingBuffer *getGlobalProfileRing();
LogRingBuffer *getGlobalUserProfileRing();

} // namespace thor
