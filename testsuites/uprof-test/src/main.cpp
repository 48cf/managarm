// Exercises the kernel side of the user-space profiler before posix support exists:
// the program enables PMC sampling for its own (main) thread via helSetThreadProfiling()
// and then runs workloads with known call stacks.
//
// Build with frame pointers (see meson.build) so that the kernel can unwind the user stack.
// Samples end up in user-profile.bin on the host (requires booting with "user-profile").
// Decode them with tools/analyze-uprof.py, passing the load base that this program prints.

#include <hel.h>
#include <hel-syscalls.h>

#include <chrono>
#include <cstdlib>
#include <print>
#include <string_view>

extern "C" char __ehdr_start[];

namespace {

using Clock = std::chrono::steady_clock;

volatile uint64_t sink;

// -------------------------------------------------------------------------------------
// User-mode CPU workload: main -> runCpu -> cpuLevel1 -> cpuLevel2 -> cpuLevel3.
// -------------------------------------------------------------------------------------

[[gnu::noinline]] uint64_t cpuLevel3(uint64_t x) {
	for(int i = 0; i < 10000; ++i) {
		x = x * 6364136223846793005ULL + 1442695040888963407ULL;
		asm volatile ("" : "+r"(x));
	}
	return x;
}

[[gnu::noinline]] uint64_t cpuLevel2(uint64_t x) {
	return cpuLevel3(x) ^ 0x5555;
}

[[gnu::noinline]] uint64_t cpuLevel1(uint64_t x) {
	return cpuLevel2(x) + 1;
}

[[gnu::noinline]] void runCpu(Clock::time_point deadline) {
	uint64_t x = 1;
	while(Clock::now() < deadline)
		x = cpuLevel1(x);
	sink = x;
}

// -------------------------------------------------------------------------------------
// Kernel-mode workload: main -> runSyscalls -> sysLevel1 -> sysLevel2 -> hel syscalls.
// Samples taken inside the kernel should show thor frames followed by this user stack.
// -------------------------------------------------------------------------------------

[[gnu::noinline]] void sysLevel2() {
	for(int i = 0; i < 100; ++i) {
		HelHandle universe;
		HEL_CHECK(helCreateUniverse(&universe));
		HEL_CHECK(helCloseDescriptor(kHelThisUniverse, universe));
	}
}

[[gnu::noinline]] void sysLevel1() {
	sysLevel2();
}

[[gnu::noinline]] void runSyscalls(Clock::time_point deadline) {
	while(Clock::now() < deadline)
		sysLevel1();
}

} // anonymous namespace

int main(int argc, char **argv) {
	std::string_view mode = "both";
	int seconds = 5;
	if(argc > 1)
		mode = argv[1];
	if(argc > 2)
		seconds = std::atoi(argv[2]);
	if(mode != "cpu" && mode != "syscall" && mode != "both") {
		std::println(stderr, "usage: {} [cpu|syscall|both] [seconds]", argv[0]);
		return 1;
	}

	// The host tool needs this to map user IPs back to the ELF file.
	std::println("uprof-test: load base {}", static_cast<void *>(__ehdr_start));

	auto e = helSetThreadProfiling(kHelThisThread, 1);
	if(e != kHelErrNone) {
		std::println(stderr, "uprof-test: helSetThreadProfiling() failed with error {}", e);
		return 1;
	}

	auto duration = std::chrono::seconds{seconds};
	if(mode == "cpu" || mode == "both") {
		std::println("uprof-test: running user-mode workload for {}s", seconds);
		runCpu(Clock::now() + duration);
	}
	if(mode == "syscall" || mode == "both") {
		std::println("uprof-test: running syscall workload for {}s", seconds);
		runSyscalls(Clock::now() + duration);
	}

	HEL_CHECK(helSetThreadProfiling(kHelThisThread, 0));
	std::println("uprof-test: done");
	return 0;
}
