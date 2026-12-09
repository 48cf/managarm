// uprof: user-space profiler front end.
//
// Turns on PMC sampling for a command or a running process via /proc/<pid>/profiling.
// The samples (user-profile.bin) and the posix events (ostrace.bin) are written on the host;
// analyze them there with tools/analyze-uprof.py.
// Requires booting with the "user-profile" and "ostrace" kernel options.

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <string>

namespace {

volatile sig_atomic_t stopRequested = 0;

void handleStop(int) {
	stopRequested = 1;
}

void usage(FILE *out) {
	fprintf(out,
		"usage: uprof record [-f] -- COMMAND [ARGS...]\n"
		"       uprof record [-f] -p PID [-d SECONDS]\n"
		"       uprof record -a [-d SECONDS] [-- COMMAND [ARGS...]]\n"
		"\n"
		"options:\n"
		"  -f, --follow-forks    also profile children created by fork() and clone()\n"
		"  -p, --pid PID         profile a running process until Ctrl-C (or -d expires)\n"
		"  -a, --all             profile the whole system (all processes, servers and the\n"
		"                        kernel) until Ctrl-C, -d expires or COMMAND exits\n"
		"  -d, --duration SECS   stop profiling after SECS seconds (with -p or -a)\n"
		"  -h, --help            show this help\n");
}

bool writeMode(const std::string &target, const char *mode) {
	auto path = "/proc/" + target + "/profiling";
	int fd = open(path.c_str(), O_WRONLY);
	if(fd < 0) {
		fprintf(stderr, "uprof: cannot open %s: %s\n", path.c_str(), strerror(errno));
		return false;
	}
	ssize_t n = write(fd, mode, strlen(mode));
	int e = errno;
	close(fd);
	if(n < 0) {
		fprintf(stderr, "uprof: cannot write %s: %s\n", path.c_str(), strerror(e));
		return false;
	}
	return true;
}

// posix silently ignores invalid writes, so read the mode back to make sure that it took effect.
bool checkMode(const std::string &target, const char *mode) {
	auto path = "/proc/" + target + "/profiling";
	int fd = open(path.c_str(), O_RDONLY);
	if(fd < 0)
		return false;
	char buf[64];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if(n <= 0)
		return false;
	buf[n] = 0;
	return !strncmp(buf, mode, strlen(mode));
}

int recordCommand(char **argv, const char *mode) {
	pid_t child = fork();
	if(child < 0) {
		perror("uprof: fork");
		return 1;
	}
	if(!child) {
		// Enable profiling in the child before exec() so that the command
		// is profiled from its first instruction (and all of its mappings are reported).
		if(!writeMode("self", mode) || !checkMode("self", mode)) {
			fprintf(stderr, "uprof: failed to enable profiling\n");
			_exit(127);
		}
		execvp(argv[0], argv);
		fprintf(stderr, "uprof: cannot execute %s: %s\n", argv[0], strerror(errno));
		_exit(127);
	}

	fprintf(stderr, "uprof: profiling %s (pid %d)\n", argv[0], child);

	// Let the command handle Ctrl-C; we just wait for it.
	signal(SIGINT, SIG_IGN);

	int status;
	while(waitpid(child, &status, 0) < 0) {
		if(errno != EINTR) {
			perror("uprof: waitpid");
			return 1;
		}
	}

	if(WIFEXITED(status)) {
		fprintf(stderr, "uprof: %s exited with status %d\n", argv[0], WEXITSTATUS(status));
		return WEXITSTATUS(status);
	}
	if(WIFSIGNALED(status)) {
		fprintf(stderr, "uprof: %s was killed by signal %d\n", argv[0], WTERMSIG(status));
		return 128 + WTERMSIG(status);
	}
	return 1;
}

bool waitForStop(int duration, pid_t pid) {
	struct sigaction sa{};
	sa.sa_handler = handleStop;
	sigaction(SIGINT, &sa, nullptr);
	sigaction(SIGTERM, &sa, nullptr);

	struct timespec start;
	clock_gettime(CLOCK_MONOTONIC, &start);
	while(!stopRequested) {
		if(pid > 0) {
			int status;
			auto r = waitpid(pid, &status, WNOHANG);
			if(r == pid)
				return true;
		}
		if(duration > 0) {
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);
			if(now.tv_sec - start.tv_sec >= duration)
				break;
		}
		usleep(100'000);
	}
	return false;
}

bool writeFile(const char *path, const char *text) {
	int fd = open(path, O_WRONLY);
	if(fd < 0) {
		fprintf(stderr, "uprof: cannot open %s: %s\n", path, strerror(errno));
		return false;
	}
	ssize_t n = write(fd, text, strlen(text));
	int e = errno;
	close(fd);
	if(n < 0) {
		fprintf(stderr, "uprof: cannot write %s: %s\n", path, strerror(e));
		return false;
	}
	return true;
}

bool fileStartsWith(const char *path, const char *prefix) {
	int fd = open(path, O_RDONLY);
	if(fd < 0)
		return false;
	char buf[64];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if(n <= 0)
		return false;
	buf[n] = 0;
	return !strncmp(buf, prefix, strlen(prefix));
}

// System-wide profiling via /proc/uprof; optionally runs a command and stops when it exits.
int recordAll(char **argv, int duration) {
	if(!writeFile("/proc/uprof", "on"))
		return 1;
	// posix silently ignores failures (e.g., kernel booted without user-profile); check the state.
	if(!fileStartsWith("/proc/uprof", "on")) {
		fprintf(stderr, "uprof: failed to enable system-wide profiling"
				" (was the kernel booted with user-profile?)\n");
		return 1;
	}

	int ret = 0;
	pid_t child = 0;
	if(argv && argv[0]) {
		child = fork();
		if(child < 0) {
			perror("uprof: fork");
			writeFile("/proc/uprof", "off");
			return 1;
		}
		if(!child) {
			execvp(argv[0], argv);
			fprintf(stderr, "uprof: cannot execute %s: %s\n", argv[0], strerror(errno));
			_exit(127);
		}
		fprintf(stderr, "uprof: profiling the whole system while %s (pid %d) runs\n",
				argv[0], child);
	}else if(duration > 0) {
		fprintf(stderr, "uprof: profiling the whole system for %d seconds\n", duration);
	}else{
		fprintf(stderr, "uprof: profiling the whole system, press Ctrl-C to stop\n");
	}

	bool childExited = waitForStop(duration, child);
	if(child && !childExited)
		fprintf(stderr, "uprof: stopping while %s is still running\n", argv[0]);

	if(!writeFile("/proc/uprof", "off"))
		ret = 1;
	fprintf(stderr, "uprof: stopped system-wide profiling\n");
	return ret;
}

int recordPid(pid_t pid, const char *mode, int duration) {
	auto target = std::to_string(pid);
	if(!writeMode(target, mode))
		return 1;
	if(!checkMode(target, mode)) {
		fprintf(stderr, "uprof: failed to enable profiling of pid %d\n", pid);
		return 1;
	}

	struct sigaction sa{};
	sa.sa_handler = handleStop;
	sigaction(SIGINT, &sa, nullptr);
	sigaction(SIGTERM, &sa, nullptr);

	if(duration > 0)
		fprintf(stderr, "uprof: profiling pid %d for %d seconds\n", pid, duration);
	else
		fprintf(stderr, "uprof: profiling pid %d, press Ctrl-C to stop\n", pid);

	struct timespec start;
	clock_gettime(CLOCK_MONOTONIC, &start);
	while(!stopRequested) {
		if(kill(pid, 0) < 0 && errno == ESRCH) {
			fprintf(stderr, "uprof: pid %d exited\n", pid);
			return 0;
		}
		if(duration > 0) {
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);
			if(now.tv_sec - start.tv_sec >= duration)
				break;
		}
		usleep(100'000);
	}

	// Children that inherited profiling (with -f) keep running with profiling enabled.
	if(!writeMode(target, "off"))
		return 1;
	fprintf(stderr, "uprof: stopped profiling pid %d\n", pid);
	return 0;
}

} // anonymous namespace

int main(int argc, char **argv) {
	if(argc < 2 || strcmp(argv[1], "record")) {
		if(argc >= 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
			usage(stdout);
			return 0;
		}
		usage(stderr);
		return 1;
	}

	static const struct option options[] = {
		{"follow-forks", no_argument, nullptr, 'f'},
		{"all", no_argument, nullptr, 'a'},
		{"pid", required_argument, nullptr, 'p'},
		{"duration", required_argument, nullptr, 'd'},
		{"help", no_argument, nullptr, 'h'},
		{nullptr, 0, nullptr, 0},
	};

	bool followForks = false;
	bool all = false;
	pid_t pid = 0;
	int duration = 0;

	// Skip "record"; the leading '+' stops option parsing at the command.
	optind = 2;
	int opt;
	while((opt = getopt_long(argc, argv, "+fap:d:h", options, nullptr)) != -1) {
		switch(opt) {
		case 'f':
			followForks = true;
			break;
		case 'a':
			all = true;
			break;
		case 'p':
			pid = atoi(optarg);
			if(pid <= 0) {
				fprintf(stderr, "uprof: invalid pid '%s'\n", optarg);
				return 1;
			}
			break;
		case 'd':
			duration = atoi(optarg);
			break;
		case 'h':
			usage(stdout);
			return 0;
		default:
			usage(stderr);
			return 1;
		}
	}

	const char *mode = followForks ? "follow-forks" : "on";
	bool haveCommand = optind < argc;
	if(all) {
		if(pid || followForks) {
			fprintf(stderr, "uprof: -a cannot be combined with -p or -f\n");
			return 1;
		}
		return recordAll(haveCommand ? argv + optind : nullptr, duration);
	}
	if(pid && haveCommand) {
		fprintf(stderr, "uprof: -p and a command are mutually exclusive\n");
		return 1;
	}
	if(pid)
		return recordPid(pid, mode, duration);
	if(!haveCommand) {
		usage(stderr);
		return 1;
	}
	if(duration) {
		fprintf(stderr, "uprof: -d only applies to -p\n");
		return 1;
	}
	return recordCommand(argv + optind, mode);
}
