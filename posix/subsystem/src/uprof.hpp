#pragma once

// Support for the user-space profiler (uprof).
//
// The kernel tags PMC samples of threads with helSetThreadProfiling() enabled with the credentials
// of the thread. To symbolize the samples on the host, posix reports (via ostrace):
//   * uprof.thread: credentials -> pid, tid, address space (vm) and comm.
//     Emitted when a thread becomes profiled and again after exec().
//   * uprof.mmap / uprof.munmap: file mappings of profiled address spaces.
//     When an address space becomes profiled, all of its current file mappings are reported first.
// Address spaces are identified by an opaque ID ("vm") since they can be shared between processes.

#include <async/result.hpp>
#include <stdint.h>
#include <string>

struct File;
struct Process;
struct ThreadGroup;
struct VmContext;

namespace posix::uprof {

enum class Mode : int {
	off = 0,
	// Threads of the group (including new ones) are profiled.
	on = 1,
	// Additionally, children created by fork() or clone() inherit the mode.
	followForks = 2,
};

// Parses the contents written to /proc/<pid>/profiling. Returns false on invalid input.
bool parseMode(std::string text, Mode &mode);
std::string formatMode(Mode mode);

// Changes the mode of a thread group and of all of its threads.
async::result<void> setMode(ThreadGroup *group, Mode mode);

// System-wide mode: the kernel samples all threads (helSetGlobalProfiling()) and posix reports
// all processes, existing and new ones. In contrast to Mode, this never sets the per-thread
// kernel flag, so nothing remains sampled after system-wide mode is turned off.
bool isSystemWide();
// Enables or disables system-wide mode. Returns false if the kernel does not support it.
// kernelAlreadyEnabled: skip helSetGlobalProfiling() (e.g., booted with user-profile=all).
async::result<bool> setSystemWide(bool enable, bool kernelAlreadyEnabled = false);

// Whether new threads and address spaces of a group are reported to the host:
// either the group is profiled or system-wide mode is active.
bool shouldReport(ThreadGroup *group);

// Reports a thread (that has profiling enabled) to the host.
void emitThread(Process *process);

// Reports a new file mapping or the removal of mappings in a profiled address space.
void emitMapping(VmContext *vm, uintptr_t address, size_t size, intptr_t offset,
		uint32_t nativeFlags, File *file);
void emitUnmapping(VmContext *vm, uintptr_t address, size_t size);

} // namespace posix::uprof
