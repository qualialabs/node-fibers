#pragma once

/**
 * Fatal signal reporter (Linux only; a no-op elsewhere).
 *
 * Node prints nothing when a native fault (SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP) kills the process, so
 * the logs only show the shell's "Segmentation fault". This handler writes what is known at the
 * moment of the crash before the process dies:
 *
 *   - stderr: a plain-text report with the signal, fault address, crashing thread (main, fiber or
 *     other, e.g. a libuv worker), the fiber's stack bounds and whether the fault hit its guard
 *     pages (a stack overflow), followed by a native backtrace.
 *   - stdout: the same facts as one JSON line, so log pipelines that only parse JSON pick it up.
 *
 * Then it restores the previous disposition and lets the signal kill the process as before, so
 * the exit status (139 for SIGSEGV) and core dump are unchanged. WebAssembly out-of-bounds traps
 * are handed to V8 first and never reported.
 *
 * Set FIBERS_CRASH_HANDLER=0 to disable it.
 */
namespace crash_handler {
	/**
	 * Installs the handlers and an alternate signal stack for the calling thread. Call once, from
	 * the main thread, after Coroutine::init.
	 */
	void install();

	/**
	 * Gives the calling thread its own alternate signal stack, so the handler can still run when a
	 * fault is caused by this thread overflowing its stack. Call at the start of every fiber thread.
	 */
	void init_thread();
}
