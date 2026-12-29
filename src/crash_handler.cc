#include "crash_handler.h"

#if !defined(__linux__)

void crash_handler::install() {}
void crash_handler::init_thread() {}

#else

#include "coroutine.h"
#include <atomic>
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

// Everything below runs inside a signal handler after memory may already be corrupt, so it sticks
// to async-signal-safe calls (write, sigaction, raise, prctl, syscall), static buffers instead of
// the heap, and no locks. The exceptions are backtrace(), backtrace_symbols_fd() and dladdr(),
// which glibc implements without malloc but which take the loader lock; an alarm makes sure a crash
// inside the loader cannot leave the process hung.

namespace {

const int kSignals[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP };
const size_t kSignalCount = sizeof(kSignals) / sizeof(kSignals[0]);
struct sigaction old_actions[kSignalCount];

// Big enough for backtrace(), dladdr() and our own frames; the report buffer itself is static.
const size_t kAltStackSize = 64 * 1024;
const int kMaxFrames = 64;
const unsigned kReportTimeoutSeconds = 10;

pthread_key_t alt_stack_key;
bool installed = false;

// v8::TryHandleWebAssemblyTrapPosix. Node exports it but does not ship its header
// (v8-wasm-trap-handler-posix.h), and linking it directly would make fibers fail to load on a
// build that lacks it, so it is looked up at install time. Without it the handler stays off,
// since it could not tell a WebAssembly bounds trap from a crash.
typedef bool (*wasm_trap_handler_t)(int, siginfo_t*, void*);
wasm_trap_handler_t try_handle_wasm_trap = NULL;

// Thread id of the thread writing a report, 0 if none.
std::atomic<pid_t> reporter(0);

// libuv makes stdio pipes non-blocking. If one is full, write() would fail with EAGAIN and drop the
// report, so wait for the reader instead; the alarm bounds the wait.
void make_blocking(int fd) {
	int flags = fcntl(fd, F_GETFL);
	if (flags != -1 && (flags & O_NONBLOCK)) {
		fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
	}
}

pid_t current_tid() {
	return static_cast<pid_t>(syscall(SYS_gettid));
}

// Fixed-size line buffer. Only one thread reports at a time (see `reporter`), so a single static
// instance is enough and keeps the work off the small alternate stack.
class Writer {
	public:
		void reset() { len = 0; }

		void str(const char* s) {
			while (*s && len < sizeof(buf)) {
				buf[len++] = *s++;
			}
		}

		void dec(long long value) {
			char tmp[24];
			int n = 0;
			bool negative = value < 0;
			unsigned long long v = negative ? -static_cast<unsigned long long>(value) : value;
			do {
				tmp[n++] = static_cast<char>('0' + v % 10);
				v /= 10;
			} while (v && n < static_cast<int>(sizeof(tmp)));
			if (negative) {
				str("-");
			}
			while (n && len < sizeof(buf)) {
				buf[len++] = tmp[--n];
			}
		}

		void hex(uintptr_t value) {
			char tmp[2 + sizeof(uintptr_t) * 2];
			int n = 0;
			do {
				tmp[n++] = "0123456789abcdef"[value & 0xf];
				value >>= 4;
			} while (value);
			str("0x");
			while (n && len < sizeof(buf)) {
				buf[len++] = tmp[--n];
			}
		}

		// Appends `s` as the inside of a JSON string.
		void json(const char* s) {
			for (; *s && len < sizeof(buf); ++s) {
				unsigned char c = static_cast<unsigned char>(*s);
				if (c == '"' || c == '\\') {
					char esc[3] = { '\\', static_cast<char>(c), 0 };
					str(esc);
				} else if (c < 0x20) {
					str("\\u00");
					char h[3] = { "0123456789abcdef"[c >> 4], "0123456789abcdef"[c & 0xf], 0 };
					str(h);
				} else {
					buf[len++] = static_cast<char>(c);
				}
			}
		}

		void flush(int fd) {
			size_t off = 0;
			while (off < len) {
				ssize_t n = write(fd, buf + off, len - off);
				if (n <= 0) {
					break;
				}
				off += static_cast<size_t>(n);
			}
			len = 0;
		}

	private:
		char buf[16 * 1024];
		size_t len = 0;
};

Writer out;
void* frames[kMaxFrames];

const char* signal_name(int sig) {
	switch (sig) {
		case SIGSEGV: return "SIGSEGV";
		case SIGBUS: return "SIGBUS";
		case SIGILL: return "SIGILL";
		case SIGFPE: return "SIGFPE";
		case SIGTRAP: return "SIGTRAP";
		default: return "unknown";
	}
}

const char* code_name(int sig, int code) {
	switch (code) {
		case SI_USER: return "SI_USER";
		case SI_TKILL: return "SI_TKILL";
		case SI_KERNEL: return "SI_KERNEL";
	}
	if (sig == SIGSEGV) {
		switch (code) {
			case SEGV_MAPERR: return "SEGV_MAPERR";
			case SEGV_ACCERR: return "SEGV_ACCERR";
		}
	} else if (sig == SIGBUS) {
		switch (code) {
			case BUS_ADRALN: return "BUS_ADRALN";
			case BUS_ADRERR: return "BUS_ADRERR";
			case BUS_OBJERR: return "BUS_OBJERR";
		}
	} else if (sig == SIGILL) {
		switch (code) {
			case ILL_ILLOPC: return "ILL_ILLOPC";
			case ILL_ILLOPN: return "ILL_ILLOPN";
			case ILL_PRVOPC: return "ILL_PRVOPC";
		}
	} else if (sig == SIGFPE) {
		switch (code) {
			case FPE_INTDIV: return "FPE_INTDIV";
			case FPE_INTOVF: return "FPE_INTOVF";
		}
	} else if (sig == SIGTRAP) {
		switch (code) {
			case TRAP_BRKPT: return "TRAP_BRKPT";
			case TRAP_TRACE: return "TRAP_TRACE";
		}
	}
	return "other";
}

struct ThreadInfo {
	pid_t tid;
	char name[17];
	const char* kind;  // "main", "fiber" or "other"
	bool has_stack;
	char* stack_low;
	char* stack_high;
	size_t guard;
	bool stack_overflow;
};

void describe_thread(siginfo_t* info, ThreadInfo* t) {
	t->tid = current_tid();
	memset(t->name, 0, sizeof(t->name));
	prctl(PR_GET_NAME, t->name, 0, 0, 0);
	t->has_stack = false;
	t->stack_overflow = false;
	Coroutine* coro = Coroutine::current_if_exists();
	if (coro && coro->stack_bounds(&t->stack_low, &t->stack_high, &t->guard)) {
		t->kind = "fiber";
		t->has_stack = true;
		char* addr = static_cast<char*>(info->si_addr);
		t->stack_overflow = addr < t->stack_low && addr >= t->stack_low - t->guard;
	} else if (t->tid == getpid()) {
		t->kind = "main";
	} else {
		t->kind = "other";
	}
}

void write_text_report(int sig, siginfo_t* info, const ThreadInfo& t, int frame_count) {
	out.reset();
	out.str("\n==== fibers crash handler: fatal signal ");
	out.str(signal_name(sig));
	out.str(" (");
	out.dec(sig);
	out.str("), code ");
	out.str(code_name(sig, info->si_code));
	out.str(" (");
	out.dec(info->si_code);
	out.str("), fault address ");
	out.hex(reinterpret_cast<uintptr_t>(info->si_addr));
	out.str("\npid ");
	out.dec(getpid());
	out.str(", thread ");
	out.dec(t.tid);
	out.str(" \"");
	out.str(t.name);
	out.str("\" (");
	out.str(t.kind);
	out.str(" thread)\n");
	if (t.has_stack) {
		out.str("fiber stack ");
		out.hex(reinterpret_cast<uintptr_t>(t.stack_low));
		out.str("-");
		out.hex(reinterpret_cast<uintptr_t>(t.stack_high));
		out.str(", guard ");
		out.dec(static_cast<long long>(t.guard));
		out.str(" bytes below it\n");
		if (t.stack_overflow) {
			out.str("the fault address is in this fiber's guard pages: fiber stack overflow\n");
		}
	}
	out.str("native backtrace (");
	out.dec(frame_count);
	out.str(" frames):\n");
	out.flush(STDERR_FILENO);
	backtrace_symbols_fd(frames, frame_count, STDERR_FILENO);
	out.str("==== end of fibers crash report\n");
	out.flush(STDERR_FILENO);
}

void write_json_report(int sig, siginfo_t* info, const ThreadInfo& t, int frame_count) {
	out.reset();
	out.str("{\"level\":\"fatal\",\"sourceID\":\"fibers::crash-handler\",\"message\":\"Fatal signal ");
	out.str(signal_name(sig));
	out.str(" on ");
	out.str(t.kind);
	out.str(" thread");
	if (t.stack_overflow) {
		out.str(" (fiber stack overflow)");
	}
	out.str("\",\"details\":{\"signal\":\"");
	out.str(signal_name(sig));
	out.str("\",\"signo\":");
	out.dec(sig);
	out.str(",\"code\":\"");
	out.str(code_name(sig, info->si_code));
	out.str("\",\"faultAddress\":\"");
	out.hex(reinterpret_cast<uintptr_t>(info->si_addr));
	out.str("\",\"pid\":");
	out.dec(getpid());
	out.str(",\"tid\":");
	out.dec(t.tid);
	out.str(",\"threadName\":\"");
	out.json(t.name);
	out.str("\",\"thread\":\"");
	out.str(t.kind);
	out.str("\",\"stackOverflow\":");
	out.str(t.stack_overflow ? "true" : "false");
	if (t.has_stack) {
		out.str(",\"fiberStack\":{\"low\":\"");
		out.hex(reinterpret_cast<uintptr_t>(t.stack_low));
		out.str("\",\"high\":\"");
		out.hex(reinterpret_cast<uintptr_t>(t.stack_high));
		out.str("\",\"guardBytes\":");
		out.dec(static_cast<long long>(t.guard));
		out.str("}");
	}
	out.str(",\"frames\":[");
	for (int ii = 0; ii < frame_count; ++ii) {
		uintptr_t pc = reinterpret_cast<uintptr_t>(frames[ii]);
		Dl_info dl;
		out.str(ii ? ",\"" : "\"");
		if (dladdr(frames[ii], &dl) && dl.dli_fname) {
			const char* base = strrchr(dl.dli_fname, '/');
			out.json(base ? base + 1 : dl.dli_fname);
			if (dl.dli_sname && dl.dli_saddr) {
				out.str("(");
				out.json(dl.dli_sname);
				out.str("+");
				out.hex(pc - reinterpret_cast<uintptr_t>(dl.dli_saddr));
				out.str(")");
			} else {
				out.str("+");
				out.hex(pc - reinterpret_cast<uintptr_t>(dl.dli_fbase));
			}
			out.str(" ");
		}
		out.str("[");
		out.hex(pc);
		out.str("]\"");
	}
	out.str("]}}\n");
	out.flush(STDOUT_FILENO);
}

// Puts back whatever handled `sig` before us. A SIG_IGN there would make a kernel fault loop
// forever, so it becomes SIG_DFL.
void restore_previous(int sig) {
	for (size_t ii = 0; ii < kSignalCount; ++ii) {
		if (kSignals[ii] == sig) {
			struct sigaction action = old_actions[ii];
			if (!(action.sa_flags & SA_SIGINFO) && action.sa_handler == SIG_IGN) {
				action.sa_handler = SIG_DFL;
			}
			sigaction(sig, &action, NULL);
			return;
		}
	}
	signal(sig, SIG_DFL);
}

// Delivers `sig` again under the previous disposition. A fault raised by the kernel repeats as
// soon as the handler returns, which keeps the faulting frame on top in the core dump. A signal
// sent with kill() or raise() does not, so send it again; it stays blocked until we return. Nor does
// a trap on x64, where int3 leaves the pc after the instruction and returning would run past it.
void redeliver(int sig, siginfo_t* info) {
	restore_previous(sig);
	if (info->si_code <= 0 || sig == SIGTRAP) {
		raise(sig);
	}
}

void handle_fatal_signal(int sig, siginfo_t* info, void* context) {
	if ((sig == SIGSEGV || sig == SIGBUS) && try_handle_wasm_trap(sig, info, context)) {
		// An out-of-bounds access in WebAssembly code. V8 turned it into a JS exception.
		return;
	}

	pid_t self = current_tid();
	pid_t expected = 0;
	if (!reporter.compare_exchange_strong(expected, self)) {
		if (expected == self) {
			// The report itself crashed. Give up on it and die.
			redeliver(sig, info);
			return;
		}
		// Another thread is already reporting and will take the process down when it is done.
		for (;;) {
			pause();
		}
	}

	alarm(kReportTimeoutSeconds);
	make_blocking(STDERR_FILENO);
	make_blocking(STDOUT_FILENO);
	ThreadInfo thread;
	describe_thread(info, &thread);
	int frame_count = backtrace(frames, kMaxFrames);
	write_text_report(sig, info, thread, frame_count);
	write_json_report(sig, info, thread, frame_count);
	alarm(0);

	redeliver(sig, info);
}

void free_alt_stack(void* mem) {
	stack_t disable;
	memset(&disable, 0, sizeof(disable));
	disable.ss_flags = SS_DISABLE;
	sigaltstack(&disable, NULL);
	munmap(mem, kAltStackSize);
}

}  // namespace

void crash_handler::init_thread() {
	if (!installed) {
		return;
	}
	// MAP_NORESERVE and never touched until a signal arrives, so idle threads cost address space
	// only. No guard page: mprotect would split the mapping and count against vm.max_map_count.
	void* mem = mmap(NULL, kAltStackSize, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (mem == MAP_FAILED) {
		return;
	}
	stack_t stack;
	memset(&stack, 0, sizeof(stack));
	stack.ss_sp = mem;
	stack.ss_size = kAltStackSize;
	if (sigaltstack(&stack, NULL) != 0) {
		munmap(mem, kAltStackSize);
		return;
	}
	// Runs when the thread exits or is cancelled (coro_destroy cancels pthread fibers).
	pthread_setspecific(alt_stack_key, mem);
}

void crash_handler::install() {
	if (installed) {
		return;
	}
	const char* setting = getenv("FIBERS_CRASH_HANDLER");
	if (setting && strcmp(setting, "0") == 0) {
		return;
	}
	try_handle_wasm_trap = reinterpret_cast<wasm_trap_handler_t>(
		dlsym(RTLD_DEFAULT, "_ZN2v829TryHandleWebAssemblyTrapPosixEiP9siginfo_tPv"));
	if (!try_handle_wasm_trap) {
		return;
	}
	if (pthread_key_create(&alt_stack_key, free_alt_stack) != 0) {
		return;
	}
	// The first backtrace() loads libgcc_s with dlopen, which must not happen inside the handler.
	backtrace(frames, kMaxFrames);

	installed = true;
	init_thread();

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = handle_fatal_signal;
	action.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigemptyset(&action.sa_mask);
	for (size_t ii = 0; ii < kSignalCount; ++ii) {
		sigaction(kSignals[ii], &action, &old_actions[ii]);
	}
}

#endif
