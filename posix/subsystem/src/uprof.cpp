#include <algorithm>
#include <iostream>
#include <cctype>

#include <hel.h>
#include <hel-syscalls.h>

#include "file.hpp"
#include "ostrace.hpp"
#include "process.hpp"
#include "uprof.hpp"
#include "vfs.hpp"

namespace posix::uprof {

namespace {

std::string trim(std::string text) {
	auto isSpace = [] (unsigned char c) { return std::isspace(c); };
	text.erase(text.begin(), std::find_if_not(text.begin(), text.end(), isSpace));
	text.erase(std::find_if_not(text.rbegin(), text.rend(), isSpace).base(), text.end());
	return text;
}

// Path of the file relative to the global root, such that the host can find it in the sysroot.
std::string pathOf(File *file) {
	if(!file->associatedMount() || !file->associatedLink())
		return {};
	ViewPath viewPath{file->associatedMount(), file->associatedLink()};
	return viewPath.getPath(rootPath());
}

} // anonymous namespace

bool parseMode(std::string text, Mode &mode) {
	text = trim(std::move(text));
	if(text == "0" || text == "off") {
		mode = Mode::off;
	}else if(text == "1" || text == "on") {
		mode = Mode::on;
	}else if(text == "follow-forks") {
		mode = Mode::followForks;
	}else{
		return false;
	}
	return true;
}

std::string formatMode(Mode mode) {
	switch(mode) {
	case Mode::off: return "off";
	case Mode::on: return "on";
	case Mode::followForks: return "follow-forks";
	}
	return "unknown";
}

async::result<void> setMode(ThreadGroup *group, Mode mode) {
	group->setUprofMode(static_cast<int>(mode));
	bool enable = mode != Mode::off;

	// Threads that are created concurrently observe the new mode in fork()/clone().
	for(auto &thread : group->threads()) {
		if(enable) {
			// Threads that already exited have no address space.
			auto vm = thread->vmContext();
			if(!vm)
				continue;
			co_await vm->startProfiling();
			// Report the thread before its first sample.
			emitThread(thread.get());
		}
		// This fails if the thread terminated in the meantime; there is nothing to do then.
		thread->setProfiling(enable);
	}
}

namespace {
	bool systemWide = false;
} // anonymous namespace

bool isSystemWide() {
	return systemWide;
}

bool shouldReport(ThreadGroup *group) {
	return systemWide || group->uprofMode();
}

async::result<bool> setSystemWide(bool enable, bool kernelAlreadyEnabled) {
	if(!kernelAlreadyEnabled) {
		auto e = helSetGlobalProfiling(enable);
		if(e == kHelErrUnsupportedOperation) {
			std::cout << "posix: System-wide profiling is not supported"
					" (boot with user-profile)" << std::endl;
			co_return false;
		}
		HEL_CHECK(e);
	}

	// Set the flag before taking the snapshot below, such that processes that are created
	// concurrently are reported by fork()/clone()/exec() (possibly twice, which is harmless).
	systemWide = enable;
	if(!enable)
		co_return true;

	for(auto &group : ThreadGroup::allThreadGroups()) {
		for(auto &thread : group->threads()) {
			// Threads that already exited have no address space.
			auto vm = thread->vmContext();
			if(!vm)
				continue;
			co_await vm->startProfiling();
			emitThread(thread.get());
		}
	}
	co_return true;
}

void emitThread(Process *process) {
	if(!ostContext.isActive())
		return;
	auto vm = process->vmContext();
	auto comm = process->name();
	ostContext.emit(ostEvtUprofThread,
		ostAttrPid(process->pid()),
		ostAttrTid(process->tid()),
		ostAttrVm(vm ? vm->profilingId() : 0),
		ostAttrCredentials(std::span<const char>{process->credentials().data(), 16}),
		ostAttrComm(std::span<const char>{comm.data(), comm.size()})
	);
}

void emitMapping(VmContext *vm, uintptr_t address, size_t size, intptr_t offset,
		uint32_t nativeFlags, File *file) {
	if(!ostContext.isActive())
		return;
	auto path = pathOf(file);
	ostContext.emit(ostEvtUprofMmap,
		ostAttrVm(vm->profilingId()),
		ostAttrAddress(address),
		ostAttrSize(size),
		ostAttrOffset(offset),
		ostAttrProt(nativeFlags & (kHelMapProtRead | kHelMapProtWrite | kHelMapProtExecute)),
		ostAttrPath(std::span<const char>{path.data(), path.size()})
	);
}

void emitUnmapping(VmContext *vm, uintptr_t address, size_t size) {
	if(!ostContext.isActive())
		return;
	ostContext.emit(ostEvtUprofMunmap,
		ostAttrVm(vm->profilingId()),
		ostAttrAddress(address),
		ostAttrSize(size)
	);
}

} // namespace posix::uprof
