#!/usr/bin/env python3
# Analyzes profiles of the user-space profiler (uprof).
#
# Inputs (written by QEMU into the build directory):
#   * user-profile.bin: PMC samples from thor's user-profile ring
#     (record format: kernel/thor/generic/thor-internal/profile.hpp).
#   * ostrace.bin: posix's uprof.thread / uprof.mmap / uprof.munmap events
#     (see posix/subsystem/src/uprof.hpp), which map samples to processes and files.
#
# User IPs are symbolized against the files in --sysroot; kernel IPs against --kernel.
# Run from the build directory so that the defaults resolve:
#
#   analyze-uprof.py summary
#   analyze-uprof.py folded | flamegraph.pl > profile.svg
#
# Without ostrace.bin, user IPs of a single executable can still be symbolized
# with --exe and --exe-base (e.g., as printed by uprof-test).
#
# System-wide profiles (uprof record -a or booting with user-profile=all) additionally contain
# kernel records in user-profile.bin: thread descriptions (hierarchy names such as
# "server:posix-subsystem"), mappings of servers that thor loaded from the initrd, and samples
# without a thread context, which are attributed to [kernel] or [idle].

import argparse
import bisect
import collections
import os
import shutil
import struct
import subprocess
import sys

# ---------------------------------------------------------------------------------------
# user-profile.bin
# ---------------------------------------------------------------------------------------

RECORD_HEADER = struct.Struct('<II')  # type, size
SAMPLE = struct.Struct('<IIIIQ16sHHI')  # header, flags, cpu, timestamp, creds, nk, nu, reserved
assert SAMPLE.size == 48

SAMPLE_RECORD = 1
THREAD_RECORD = 2
MMAP_RECORD = 3
MUNMAP_RECORD = 4
THREAD = struct.Struct('<IIIIQ16sQ')  # header, reserved, name length, timestamp, creds, space
MMAP = struct.Struct('<IIIIQQQQQ')  # header, reserved, path len, ts, space, addr, size, offset
MUNMAP = struct.Struct('<IIQQQQ')  # header, timestamp, space, address, size
assert THREAD.size == 48 and MMAP.size == 56 and MUNMAP.size == 40

FLAG_NO_THREAD = 1 << 4
FLAG_IDLE = 1 << 5

FLAG_NAMES = [
	(1 << 0, 'ints-off'),
	(1 << 1, 'kernel'),
	(1 << 2, 'user-truncated'),
	(1 << 3, 'no-user-regs'),
	(1 << 4, 'no-thread'),
	(1 << 5, 'idle'),
]


class Sample:
	def __init__(self, flags, cpu, timestamp, credentials, kernel_ips, user_ips):
		self.flags = flags
		self.cpu = cpu
		self.timestamp = timestamp
		self.credentials = credentials
		self.kernel_ips = kernel_ips
		self.user_ips = user_ips
		# Filled in by Profile: list of (vm id, Mapping or None) for each user IP.
		self.user_maps = None


def read_user_profile(path, stats):
	"""Returns (samples, kernel_events); events are (name, timestamp, attrs) like posix events."""
	with open(path, 'rb') as f:
		data = f.read()

	samples = []
	events = []
	offset = 0
	while offset + RECORD_HEADER.size <= len(data):
		rtype, size = RECORD_HEADER.unpack_from(data, offset)
		if size < RECORD_HEADER.size or offset + size > len(data):
			stats['truncated user-profile record'] += 1
			break
		if rtype == SAMPLE_RECORD:
			(_, _, flags, cpu, timestamp, creds, nk, nu, _) = SAMPLE.unpack_from(data, offset)
			if SAMPLE.size + (nk + nu) * 8 != size:
				print(f'warning: inconsistent sample at offset {offset:#x}, stopping',
						file=sys.stderr)
				stats['corrupt sample record'] += 1
				break
			ips = struct.unpack_from(f'<{nk + nu}Q', data, offset + SAMPLE.size)
			samples.append(Sample(flags, cpu, timestamp, creds.hex(),
					list(ips[:nk]), list(ips[nk:])))
		elif rtype == THREAD_RECORD and size >= THREAD.size:
			_, _, _, name_len, ts, creds, space = THREAD.unpack_from(data, offset)
			name = data[offset + THREAD.size:offset + THREAD.size + name_len]
			events.append(('kernel.thread', ts, {'credentials': creds, 'space': space,
					'name': name.decode('utf-8', 'replace')}))
		elif rtype == MMAP_RECORD and size >= MMAP.size:
			_, _, _, path_len, ts, space, address, msize, moffset = MMAP.unpack_from(data, offset)
			mpath = data[offset + MMAP.size:offset + MMAP.size + path_len]
			events.append(('kernel.mmap', ts, {'space': space, 'address': address, 'size': msize,
					'offset': moffset, 'path': mpath.decode('utf-8', 'replace')}))
		elif rtype == MUNMAP_RECORD and size >= MUNMAP.size:
			_, _, ts, space, address, msize = MUNMAP.unpack_from(data, offset)
			events.append(('kernel.munmap', ts, {'space': space, 'address': address, 'size': msize}))
		else:
			stats[f'unknown user-profile record type {rtype}'] += 1
		offset += size
	return samples, events


# ---------------------------------------------------------------------------------------
# ostrace.bin (see protocols/ostrace/ostrace.bragi)
# ---------------------------------------------------------------------------------------

FRAME_HEAD = struct.Struct('<IIQQQQQQ')  # id, tail size, source, seq, size, writer, first, num
MSG_FRAME = 64
MSG_DEFINITION = 1
MSG_END_OF_RECORD = 2
MSG_EVENT = 3
MSG_UINT_ATTRIBUTE = 32
MSG_BUFFER_ATTRIBUTE = 33


def read_varint(buf, pos):
	"""Decodes a bragi varint (the number of bytes is encoded in the trailing zeros of byte 0)."""
	d0 = buf[pos]
	n = (d0 & -d0).bit_length() if d0 else 9
	if n > 8:
		n = 9
	value = 0
	for i in range(1, n):
		value |= buf[pos + i] << ((i - 1) * 8)
	if n < 9:
		value <<= (8 - n) % 8
	value |= d0 >> n
	return value, pos + n


def read_dyn_bytes(tail, ptr_offset):
	"""Reads a dynamic (string/byte array) tail field whose offset is stored at ptr_offset."""
	ptr, = struct.unpack_from('<Q', tail, ptr_offset)
	length, pos = read_varint(tail, ptr)
	return bytes(tail[pos:pos + length])


def read_ostrace_events(path, stats, wanted_prefix='uprof.'):
	"""Yields (name, ts, attrs) for each event whose name starts with wanted_prefix."""
	with open(path, 'rb') as f:
		data = memoryview(f.read())

	offset = 0
	while offset + FRAME_HEAD.size <= len(data):
		msg, _, _, _, size, _, _, _ = FRAME_HEAD.unpack_from(data, offset)
		if msg != MSG_FRAME or offset + FRAME_HEAD.size + size > len(data):
			stats['broken ostrace frame'] += 1
			break
		page = data[offset + FRAME_HEAD.size:offset + FRAME_HEAD.size + size]
		offset += FRAME_HEAD.size + size

		# Pages are self-contained: definitions are local to the page.
		terms = {}
		event = None
		pos = 0
		while pos + 8 <= len(page):
			mid, tail_size = struct.unpack_from('<II', page, pos)
			if not mid or pos + 8 + tail_size > len(page):
				break
			tail = page[pos + 8:pos + 8 + tail_size]
			pos += 8 + tail_size

			if mid == MSG_DEFINITION:
				tid, = struct.unpack_from('<Q', tail, 0)
				terms[tid] = read_dyn_bytes(tail, 8).decode('utf-8', 'replace')
			elif mid == MSG_EVENT:
				eid, ts = struct.unpack_from('<QQ', tail, 0)
				event = (terms.get(eid, f'#{eid}'), ts, {})
			elif mid == MSG_UINT_ATTRIBUTE and event:
				aid, v = struct.unpack_from('<QQ', tail, 0)
				event[2][terms.get(aid, f'#{aid}')] = v
			elif mid == MSG_BUFFER_ATTRIBUTE and event:
				aid, = struct.unpack_from('<Q', tail, 0)
				event[2][terms.get(aid, f'#{aid}')] = read_dyn_bytes(tail, 8)
			elif mid == MSG_END_OF_RECORD:
				if event and event[0].startswith(wanted_prefix):
					yield event
				event = None


# ---------------------------------------------------------------------------------------
# Processes and mappings.
# ---------------------------------------------------------------------------------------

class Thread:
	"""A thread as described by posix (pid/tid/comm/vm) and/or the kernel (name/space)."""

	def __init__(self):
		self.pid = None
		self.tid = None
		self.vm = None
		self.comm = None
		self.kernel_name = None
		self.kernel_space = None

	def is_posix(self):
		return self.pid is not None

	def label(self):
		if self.is_posix():
			if self.pid == self.tid:
				return f'{self.comm} [{self.pid}]'
			return f'{self.comm} [{self.pid}/{self.tid}]'
		return self.kernel_name or 'unknown'

	def names(self):
		return {n for n in (self.comm, self.kernel_name) if n}


class Mapping:
	def __init__(self, start, end, offset, path):
		self.start = start
		self.end = end
		self.offset = offset
		self.path = path


class AddressSpace:
	"""File mappings of one address space at the current point in time."""

	def __init__(self):
		self.starts = []
		self.maps = []

	def remove(self, start, end):
		out = []
		for m in self.maps:
			if m.end <= start or m.start >= end:
				out.append(m)
				continue
			# Keep the parts outside of [start, end).
			if m.start < start:
				out.append(Mapping(m.start, start, m.offset, m.path))
			if m.end > end:
				out.append(Mapping(end, m.end, m.offset + (end - m.start), m.path))
		self.maps = out
		self.starts = [m.start for m in out]

	def add(self, mapping):
		# A new mapping replaces whatever was mapped there before.
		self.remove(mapping.start, mapping.end)
		i = bisect.bisect_left(self.starts, mapping.start)
		self.starts.insert(i, mapping.start)
		self.maps.insert(i, mapping)

	def find(self, address):
		i = bisect.bisect_right(self.starts, address) - 1
		if i >= 0 and address < self.maps[i].end:
			return self.maps[i]
		return None


class Profile:
	def __init__(self, args):
		self.stats = collections.Counter()
		self.samples, kernel_events = read_user_profile(args.profile, self.stats)
		self.samples.sort(key=lambda s: s.timestamp)
		self.threads = collections.defaultdict(Thread)

		events = list(kernel_events)
		if args.ostrace and os.path.isfile(args.ostrace):
			events += read_ostrace_events(args.ostrace, self.stats)
		elif args.ostrace:
			print(f'warning: {args.ostrace} does not exist; cannot attribute samples to processes',
					file=sys.stderr)
		events.sort(key=lambda e: e[1])

		# Credentials identify threads uniquely (exec() creates a new thread), so the thread
		# table does not need to be time-dependent.
		for name, _, attrs in events:
			if name == 'uprof.thread':
				t = self.threads[attrs.get('credentials', b'').hex()]
				t.pid = attrs.get('pid', 0)
				t.tid = attrs.get('tid', 0)
				t.vm = attrs.get('vm', 0)
				t.comm = attrs.get('comm', b'?').decode('utf-8', 'replace').strip()
			elif name == 'kernel.thread':
				t = self.threads[attrs['credentials'].hex()]
				t.kernel_name = attrs['name']
				t.kernel_space = attrs['space']
		self.threads = dict(self.threads)

		# Process names: the comm of each process's main thread (tid == pid).
		self.process_names = {t.pid: t.comm for t in self.threads.values()
				if t.is_posix() and t.pid == t.tid}

		# Replay the mapping events in timestamp order and resolve each sample against the
		# mappings that existed when it was taken. posix and the kernel use separate
		# address space IDs, so their mappings are kept apart.
		spaces = collections.defaultdict(AddressSpace)
		ei = 0
		for s in self.samples:
			while ei < len(events) and events[ei][1] <= s.timestamp:
				self.apply_event(spaces, events[ei])
				ei += 1
			if s.flags & FLAG_NO_THREAD:
				continue
			thread = self.threads.get(s.credentials)
			if not thread:
				self.stats['samples of unknown threads'] += 1
				continue
			posix_space = spaces.get(('posix', thread.vm)) if thread.vm is not None else None
			kernel_space = (spaces.get(('kernel', thread.kernel_space))
					if thread.kernel_space is not None else None)
			maps = []
			for ip in s.user_ips:
				m = posix_space.find(ip) if posix_space else None
				if m is None and kernel_space:
					m = kernel_space.find(ip)
				maps.append(m)
			s.user_maps = maps

	def apply_event(self, spaces, event):
		name, _, attrs = event
		if name == 'uprof.mmap':
			start = attrs['address']
			path = attrs.get('path', b'').decode('utf-8', 'replace')
			spaces[('posix', attrs['vm'])].add(
					Mapping(start, start + attrs['size'], attrs['offset'], path))
		elif name == 'uprof.munmap':
			start = attrs['address']
			spaces[('posix', attrs['vm'])].remove(start, start + attrs['size'])
		elif name == 'kernel.mmap':
			start = attrs['address']
			spaces[('kernel', attrs['space'])].add(
					Mapping(start, start + attrs['size'], attrs['offset'], attrs['path']))
		elif name == 'kernel.munmap':
			start = attrs['address']
			spaces[('kernel', attrs['space'])].remove(start, start + attrs['size'])

	def thread_label(self, sample):
		if sample.flags & FLAG_NO_THREAD:
			return '[idle]' if sample.flags & FLAG_IDLE else '[kernel]'
		thread = self.threads.get(sample.credentials)
		return thread.label() if thread else f'creds:{sample.credentials[:8]}'

	def process_label(self, sample):
		"""Groups threads into processes: posix processes by pid, servers by name."""
		if sample.flags & FLAG_NO_THREAD:
			return '[idle]' if sample.flags & FLAG_IDLE else '[kernel]'
		thread = self.threads.get(sample.credentials)
		if not thread:
			return 'unknown'
		if thread.is_posix():
			return f'{self.process_names.get(thread.pid, thread.comm)} [{thread.pid}]'
		return thread.label()

	def names(self, sample):
		if sample.flags & FLAG_NO_THREAD:
			return {'[idle]' if sample.flags & FLAG_IDLE else '[kernel]'}
		thread = self.threads.get(sample.credentials)
		return thread.names() if thread else set()


# ---------------------------------------------------------------------------------------
# Symbolization.
# ---------------------------------------------------------------------------------------

class Elf:
	"""Just enough ELF parsing to map file offsets to virtual addresses."""

	def __init__(self, path):
		with open(path, 'rb') as f:
			hdr = f.read(64)
			if hdr[:4] != b'\x7fELF' or hdr[4] != 2:
				raise RuntimeError(f'{path}: not a 64-bit ELF file')
			phoff, = struct.unpack_from('<Q', hdr, 0x20)
			phentsize, phnum = struct.unpack_from('<HH', hdr, 0x36)
			f.seek(phoff)
			phdrs = f.read(phentsize * phnum)
		self.loads = []
		for i in range(phnum):
			p_type, _, p_offset, p_vaddr, _, p_filesz, p_memsz, _ = struct.unpack_from(
					'<IIQQQQQQ', phdrs, i * phentsize)
			if p_type == 1:  # PT_LOAD
				self.loads.append((p_offset, p_vaddr, p_filesz, p_memsz))
		if not self.loads:
			raise RuntimeError(f'{path}: no PT_LOAD segments')
		# __ehdr_start is the vaddr of the segment that maps file offset 0.
		self.ehdr_vaddr = min(v - o for o, v, _, _ in self.loads)
		self.end_vaddr = max(v + m for _, v, _, m in self.loads)

	def vaddr_of_offset(self, offset):
		for p_offset, p_vaddr, p_filesz, p_memsz in self.loads:
			if p_offset <= offset < p_offset + max(p_filesz, p_memsz):
				return p_vaddr + (offset - p_offset)
		return None


class Symbolizer:
	def __init__(self, path):
		if not os.path.isfile(path):
			raise RuntimeError(f'{path} does not exist')
		tool = shutil.which('llvm-addr2line') or shutil.which('addr2line')
		if not tool:
			raise RuntimeError('neither llvm-addr2line nor addr2line found')
		self.proc = subprocess.Popen([tool, '-f', '-C', '-e', path],
				encoding='utf-8', stdin=subprocess.PIPE, stdout=subprocess.PIPE)
		self.cache = {}

	def resolve(self, addr, with_line=True):
		key = (addr, with_line)
		if key in self.cache:
			return self.cache[key]
		self.proc.stdin.write(f'{addr:#x}\n')
		self.proc.stdin.flush()
		func = self.proc.stdout.readline().strip()
		loc = self.proc.stdout.readline().strip()
		if func == '??':
			result = None
		elif with_line and loc and not loc.startswith('??'):
			result = f'{func} ({loc.rsplit("/", 1)[-1]})'
		else:
			result = func
		self.cache[key] = result
		return result


class Resolver:
	def __init__(self, args, with_line=True):
		self.with_line = with_line
		self.sysroot = args.sysroot
		self.strip_prefix = args.strip_prefix.rstrip('/')
		self.files = {}  # path -> (Elf, Symbolizer) or None
		self.kernel = None
		if args.kernel:
			try:
				self.kernel = Symbolizer(args.kernel)
			except (OSError, RuntimeError) as e:
				print(f'warning: cannot symbolize kernel: {e}', file=sys.stderr)
		self.exe = None
		if args.exe:
			if args.exe_base is None:
				sys.exit('error: --exe requires --exe-base')
			self.exe = (Elf(args.exe), Symbolizer(args.exe))
			self.exe_base = args.exe_base

	def file(self, path):
		if path not in self.files:
			# posix reports paths relative to its global root; init chroot()s into the disk.
			guest_path = path
			if self.strip_prefix and (path == self.strip_prefix
					or path.startswith(self.strip_prefix + '/')):
				guest_path = path[len(self.strip_prefix):]
			host_path = os.path.join(self.sysroot, guest_path.lstrip('/'))
			try:
				self.files[path] = (Elf(host_path), Symbolizer(host_path))
			except (OSError, RuntimeError) as e:
				print(f'warning: cannot symbolize {path}: {e}', file=sys.stderr)
				self.files[path] = None
		return self.files[path]

	def kernel_frame(self, ip, innermost):
		if self.kernel:
			# Return addresses point after the call; look up the call instruction instead.
			sym = self.kernel.resolve(ip if innermost else ip - 1, self.with_line)
			if sym:
				return f'[k] {sym}'
		return f'[k] {ip:#x}'

	def user_frame(self, ip, mapping, innermost):
		lookup = ip if innermost else ip - 1
		if mapping and mapping.path:
			entry = self.file(mapping.path)
			name = os.path.basename(mapping.path)
			if entry:
				elf, sym = entry
				vaddr = elf.vaddr_of_offset(mapping.offset + (lookup - mapping.start))
				if vaddr is not None:
					func = sym.resolve(vaddr, self.with_line)
					if func:
						return func
			return f'{name}+{mapping.offset + (ip - mapping.start):#x}'
		if self.exe:
			elf, sym = self.exe
			addr = lookup - self.exe_base + elf.ehdr_vaddr
			if elf.ehdr_vaddr <= addr < elf.end_vaddr:
				func = sym.resolve(addr, self.with_line)
				if func:
					return func
		return f'{ip:#x}'

	def frames(self, sample):
		"""Returns the frames of a sample, innermost first."""
		out = [self.kernel_frame(ip, i == 0) for i, ip in enumerate(sample.kernel_ips)]
		maps = sample.user_maps or [None] * len(sample.user_ips)
		# In kernel samples, the first user IP is the return address of the kernel entry.
		out += [self.user_frame(ip, m, i == 0 and not sample.kernel_ips)
				for i, (ip, m) in enumerate(zip(sample.user_ips, maps))]
		return out


# ---------------------------------------------------------------------------------------
# Commands.
# ---------------------------------------------------------------------------------------

def flag_string(flags):
	names = [name for bit, name in FLAG_NAMES if flags & bit]
	return ','.join(names) if names else 'user'


def filter_samples(profile, args):
	samples = profile.samples
	if args.pid is not None:
		samples = [s for s in samples
				if (t := profile.threads.get(s.credentials)) and t.pid == args.pid]
	if args.comm is not None:
		samples = [s for s in samples if args.comm in profile.names(s)]
	if args.process is not None:
		samples = [s for s in samples if args.process in profile.process_label(s)]
	if args.exclude_idle:
		samples = [s for s in samples if not (s.flags & FLAG_IDLE)]
	return samples


def print_stats(stats):
	for key, count in stats.items():
		print(f'note: {count} x {key}', file=sys.stderr)


def cmd_dump(args):
	profile = Profile(args)
	resolver = Resolver(args)
	samples = filter_samples(profile, args)
	t0 = samples[0].timestamp if samples else 0
	for n, s in enumerate(samples):
		if args.limit is not None and n >= args.limit:
			break
		print(f'#{n} t=+{(s.timestamp - t0) / 1e6:.3f}ms cpu={s.cpu} {profile.thread_label(s)}'
				f' [{flag_string(s.flags)}]')
		for frame in resolver.frames(s):
			print(f'    {frame}')
	print_stats(profile.stats)


def cmd_summary(args):
	profile = Profile(args)
	resolver = Resolver(args)
	samples = filter_samples(profile, args)
	if not samples:
		print('no samples')
		print_stats(profile.stats)
		return

	n = len(samples)
	span = (samples[-1].timestamp - samples[0].timestamp) / 1e9
	print(f'{n} samples over {span:.3f}s')

	by_flags = collections.Counter(flag_string(s.flags) for s in samples)
	by_cpu = collections.Counter(s.cpu for s in samples)
	by_thread = collections.Counter(profile.thread_label(s) for s in samples)
	by_process = collections.Counter(profile.process_label(s) for s in samples)
	kernel_by_process = collections.Counter(profile.process_label(s) for s in samples
			if s.kernel_ips)
	depth = collections.Counter(len(s.user_ips) for s in samples)
	print('by mode:     ' + ', '.join(f'{k}={v}' for k, v in by_flags.most_common()))
	print('by cpu:      ' + ', '.join(f'{k}={v}' for k, v in sorted(by_cpu.items())))
	print('user depth:  ' + ', '.join(f'{k}={v}' for k, v in sorted(depth.items())))
	cpus = n / span / args.samples_per_cpu_second if span > 0 else 0
	print(f'busy CPUs:   ~{cpus:.2f} (assuming {args.samples_per_cpu_second} samples per busy'
			' CPU-second)')
	print('by process:')
	print(f'  {"share":>7}  {"samples":>7}  {"kernel":>7}  process')
	for label, count in by_process.most_common(args.top):
		print(f'  {100 * count / n:6.2f}%  {count:7}  {100 * kernel_by_process[label] / count:6.1f}%'
				f'  {label}')
	print('by thread:')
	for label, count in by_thread.most_common(args.top):
		print(f'  {100 * count / n:6.2f}%  {count:6}  {label}')

	frames = [resolver.frames(s) for s in samples]

	# Self time: each sample counts for its innermost frame.
	self_counts = collections.Counter(f[0] for f in frames if f)
	# Total time: each sample counts once for every distinct frame on its stack.
	total_counts = collections.Counter()
	for f in frames:
		total_counts.update(set(f))

	print(f'\ntop {args.top} functions by self samples:')
	print(f'  {"self":>7}  {"total":>7}  function')
	for frame, count in self_counts.most_common(args.top):
		print(f'  {100 * count / n:6.2f}%  {100 * total_counts[frame] / n:6.2f}%  {frame}')

	print(f'\ntop {args.top} functions by total samples:')
	print(f'  {"total":>7}  {"self":>7}  function')
	for frame, count in total_counts.most_common(args.top):
		print(f'  {100 * count / n:6.2f}%  {100 * self_counts[frame] / n:6.2f}%  {frame}')

	print_stats(profile.stats)


def cmd_folded(args):
	"""Prints folded stacks (outermost first) for flamegraph.pl / inferno."""
	profile = Profile(args)
	resolver = Resolver(args, with_line=args.line)
	stacks = collections.Counter()
	for s in filter_samples(profile, args):
		frames = list(reversed(resolver.frames(s)))
		if not args.no_comm:
			frames.insert(0, profile.process_label(s))
		stacks[';'.join(f.replace(';', ':') for f in frames)] += 1
	for stack, count in sorted(stacks.items()):
		print(f'{stack} {count}')
	print_stats(profile.stats)


def main():
	parser = argparse.ArgumentParser(description='Analyze uprof profiles')
	sub = parser.add_subparsers(dest='cmd', required=True)
	for name, fn in [('dump', cmd_dump), ('summary', cmd_summary), ('folded', cmd_folded)]:
		p = sub.add_parser(name)
		p.set_defaults(fn=fn)
		p.add_argument('profile', nargs='?', default='user-profile.bin')
		p.add_argument('--ostrace', default='ostrace.bin',
				help='ostrace stream with the posix uprof events (default: %(default)s)')
		p.add_argument('--sysroot', default='system-root',
				help='directory that contains the guest files (default: %(default)s)')
		p.add_argument('--strip-prefix', default='/realfs',
				help='prefix of guest paths that corresponds to --sysroot (default: %(default)s)')
		p.add_argument('--kernel', default='pkg-builds/managarm-kernel/kernel/thor/thor',
				help='thor ELF with symbols (default: %(default)s)')
		p.add_argument('--pid', type=int, help='only consider samples of this process')
		p.add_argument('--comm', help='only consider samples of threads with this name'
				' (posix comm, kernel hierarchy name, [kernel] or [idle])')
		p.add_argument('--process', help='only consider samples whose process label contains this')
		p.add_argument('--exclude-idle', action='store_true', help='drop samples of idle CPUs')
		p.add_argument('--exe', help='fallback: executable to symbolize unattributed user IPs')
		p.add_argument('--exe-base', type=lambda x: int(x, 0),
				help='runtime address of the ELF header of --exe')
		if name == 'dump':
			p.add_argument('--limit', type=int, help='only print the first N samples')
		elif name == 'summary':
			p.add_argument('--top', type=int, default=20)
			p.add_argument('--samples-per-cpu-second', type=float, default=730,
					help='calibration for the busy-CPU estimate (default: %(default)s)')
		else:
			p.add_argument('--line', action='store_true', help='include file:line in frames')
			p.add_argument('--no-comm', action='store_true',
					help='do not prefix stacks with the process label')
	args = parser.parse_args()
	args.fn(args)


if __name__ == '__main__':
	main()
