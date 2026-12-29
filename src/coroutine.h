#include <node.h>
#include <stdlib.h>
#include <vector>
#include "libcoro/coro.h"

class Coroutine {
	public:
		typedef void(entry_t)(void*);

	private:
#ifdef CORO_FIBER
		void* stack_base;
#endif
		coro_context context;
		coro_stack stack;
		std::vector<void*> fls_data;
		entry_t* entry;
		void* arg;

		~Coroutine();

		/**
		 * Constructor for currently running "fiber". This is really just original thread, but we
		 * need a way to get back into the main thread after yielding to a fiber. Basically this
		 * shouldn't be called from anywhere.
		 */
		Coroutine();

		/**
		 * This constructor will actually create a new fiber context. Execution does not begin
		 * until you call run() for the first time.
		 */
		Coroutine(entry_t& entry, void* arg);

		/**
		 * Resets the context of this coroutine from the start. Used to recyle old coroutines.
		 */
		void reset(entry_t* entry, void* arg);

		static void trampoline(void* that);
		void transfer(Coroutine& next);

	public:
		static size_t pool_size;

		/**
		 * Returns the currently-running fiber.
		 */
		static Coroutine& current();

		/**
		 * Create a new fiber.
		 */
		static Coroutine* create_fiber(entry_t* entry, void* arg = NULL);

		/**
		 * Initialize the library.
		 */
		static void init(v8::Isolate* isolate);

		/**
		 * Set the size of coroutines created by this library. Since coroutines are pooled the stack
		 * size is global instead of per-coroutine. Stack is measured in sizeof(void*), so
		 * set_stack_size(128) -> 512 bytes or 1kb
		 */
		static void set_stack_size(unsigned int size);

		/**
		 * Get the number of coroutines that have been created.
		 */
		static size_t coroutines_created();

		/**
		 * Start or resume execution in this fiber. Note there is no explicit yield() function,
		 * you must manually run another fiber.
		 */
		void run();

		/**
		 * Finish this coroutine.. This will halt execution of this coroutine and resume execution
		 * of `next`. If you do not call this function, and instead just return from `entry` the
		 * application will exit. This function may or may not actually return.
		 */
		void finish(Coroutine& next, v8::Isolate* isolate);

		/**
		 * Returns address of the lowest usable byte in this Coroutine's stack.
		 */
		void* bottom() const;

		/**
		 * Returns the size this Coroutine takes up in the heap.
		 */
		size_t size() const;

		/**
		 * Returns the coroutine running on the calling thread, or NULL if none has been created for
		 * it yet. Unlike current() it never allocates, so the crash handler can call it.
		 */
		static Coroutine* current_if_exists();

		/**
		 * Fills in this fiber's usable stack range [low, high) and the size of the inaccessible guard
		 * region directly below `low`. Returns false for the original thread, which has no fiber
		 * stack of its own.
		 */
		bool stack_bounds(char** low, char** high, size_t* guard) const;
};
