#include "coroutine.h"
#include "crash_handler.h"
#include "v8-version.h"
#include <assert.h>
#include <node.h>
#include <node_version.h>

#include <vector>
#include <iostream>

// Prototype (Qualia): patched node exposes v8::SetMicrotaskDispatchCallback so the code after an
// `await` (or a `.then` callback) registered inside a fiber also runs inside a fiber.
//
// The API is declared here rather than taken from the patched node's v8-microtask-dispatch.h:
// node-gyp builds against the stock headers it downloads for the running version, and `make
// install` doesn't ship that header, so gating on it compiled the feature out of every npm
// install. Nothing here needs the header: the entry points are unmangled and looked up with
// dlsym at load time, so the same binary runs with the feature on under the patched node and off
// under a stock one. These declarations must match deps/v8/include/v8-microtask-dispatch.h in
// qualialabs/node.
//
// qualialabs/node patches Node 18 (V8 10.2) and Node 26 (V8 14). Node 20 and 22 (V8 11/12) are not
// patched and keep the CPED slot where the helpers below don't look, so they build without the
// feature. Node 24 (V8 13) was patched too and still builds with it.
#if !defined(WINDOWS) && (NODE_MAJOR_VERSION == 18 || V8_AT_LEAST(13, 0))
#include <dlfcn.h>
#define FIBERS_AWAIT_DISPATCH 1
namespace v8 {
	// Opaque handle to one promise reaction job taken out of the microtask queue.
	struct DispatchedMicrotask;
	// Return true to take ownership of |task| (and later call RunDispatchedMicrotask exactly
	// once); false to have V8 run it inline.
	using MicrotaskDispatchCallback = bool (*)(Isolate* isolate, DispatchedMicrotask* task, void* data);
}
#endif

#ifdef FIBERS_AWAIT_DISPATCH
// Looked up at load time so this binary still works (with the feature off) on unpatched node.
typedef void (*SetMicrotaskDispatchCallbackFn)(v8::Isolate*, v8::MicrotaskDispatchCallback, void*);
typedef void (*RunDispatchedMicrotaskFn)(v8::Isolate*, v8::DispatchedMicrotask*);
typedef bool (*RunNextDispatchableMicrotaskFn)(v8::Isolate*);
static SetMicrotaskDispatchCallbackFn set_microtask_dispatch_callback = NULL;
static RunDispatchedMicrotaskFn run_dispatched_microtask = NULL;
static RunNextDispatchableMicrotaskFn run_next_dispatchable_microtask = NULL;

// V8 keeps the continuation-preserved embedder data (CPED) slot per context up to V8 12, per
// isolate from V8 13 (node 24). V8 14 (node 26) deprecates the Value-typed accessors in favour
// of the V2 ones, which take and return v8::Data.
static v8::Local<v8::Value> GetCped(v8::Isolate* isolate, v8::Local<v8::Context> context) {
#if V8_AT_LEAST(14, 0)
	v8::Local<v8::Data> data = isolate->GetContinuationPreservedEmbedderDataV2();
	if (data.IsEmpty() || !data->IsValue()) return v8::Undefined(isolate);
	return data.As<v8::Value>();
#elif V8_AT_LEAST(13, 0)
	return isolate->GetContinuationPreservedEmbedderData();
#else
	return context->GetContinuationPreservedEmbedderData();
#endif
}

static void SetCped(v8::Isolate* isolate, v8::Local<v8::Context> context, v8::Local<v8::Value> value) {
#if V8_AT_LEAST(14, 0)
	isolate->SetContinuationPreservedEmbedderDataV2(value);
#elif V8_AT_LEAST(13, 0)
	isolate->SetContinuationPreservedEmbedderData(value);
#else
	context->SetContinuationPreservedEmbedderData(value);
#endif
}
#endif

#define THROW(x, m) return uni::Return(uni::ThrowException(Isolate::GetCurrent(), x(uni::NewLatin1String(Isolate::GetCurrent(), m))), args)

using namespace std;
using namespace v8;

// Handle legacy V8 API
namespace uni {
#if V8_AT_LEAST(10, 4)
	// I have no idea if 10.4 is correct, I only know that from version 20 of node, this code needs to be triggered, and doing this makes it so
	template <void (*F)(void*), class P>
	void WeakCallbackShim(const WeakCallbackInfo<P>& data) {
		F(data.GetParameter());
	}

	template <void (*F)(void*), class T, typename P>
	void MakeWeak(Isolate* isolate, Persistent<T>& handle, P* val) {
		handle.SetWeak(val, WeakCallbackShim<F, P>, WeakCallbackType::kParameter);
	}
#elif V8_AT_LEAST(5, 3)
	// Actually 5.2.244
	// ..or maybe actually 5.2.49
	template <void (*F)(void*), class P>
	void WeakCallbackShim(const WeakCallbackInfo<P>& data) {
		F(data.GetParameter());
	}

	template <void (*F)(void*), class T, typename P>
	void MakeWeak(Isolate* isolate, Persistent<T>& handle, P* val) {
		handle.SetWeak(val, WeakCallbackShim<F, P>, WeakCallbackType::kFinalizer);
	}
#elif V8_AT_LEAST(3, 26)
	template <void (*F)(void*), class T, typename P>
	void WeakCallbackShim(const v8::WeakCallbackData<T, P>& data) {
		F(data.GetParameter());
	}

	template <void (*F)(void*), class T, typename P>
	void MakeWeak(Isolate* isolate, Persistent<T>& handle, P* val) {
		handle.SetWeak(val, WeakCallbackShim<F>);
	}
#else
	template <void (*F)(void*)>
	void WeakCallbackShim(Persistent<Value> value, void* data) {
		F(data);
	}
	template <void (*F)(void*), class T, typename P>
	void MakeWeak(Isolate* isolate, Persistent<T>& handle, P* val) {
		handle.MakeWeak(val, WeakCallbackShim<F>);
	}
#endif

#if V8_AT_LEAST(3, 28)
	class TryCatch : public v8::TryCatch {
		public: TryCatch(Isolate* isolate) : v8::TryCatch(isolate) {}
	};
#else
	class TryCatch : public v8::TryCatch {
		public: TryCatch(Isolate* isolate) : v8::TryCatch() {}
	};
#endif

#if V8_AT_LEAST(4, 4)
	Local<String> NewLatin1String(Isolate* isolate, const char* string) {
		return String::NewFromOneByte(isolate, (const uint8_t*)string, NewStringType::kNormal).ToLocalChecked();
	}

	Local<String> NewLatin1Symbol(Isolate* isolate, const char* string) {
		return String::NewFromOneByte(isolate, (const uint8_t*)string, NewStringType::kNormal).ToLocalChecked();
	}
#elif V8_AT_LEAST(3, 26)
	Handle<String> NewLatin1String(Isolate* isolate, const char* string) {
		return String::NewFromOneByte(isolate, (const uint8_t*)string);
	}

	Handle<String> NewLatin1Symbol(Isolate* isolate, const char* string) {
		return String::NewFromOneByte(isolate, (const uint8_t*)string);
	}
#else
	Handle<String> NewLatin1String(Isolate* isolate, const char* string) {
		return String::New(string);
	}

	Handle<String> NewLatin1Symbol(Isolate* isolate, const char* string) {
		return String::NewSymbol(string);
	}
#endif

#if V8_AT_LEAST(4, 4)
	Local<Function> GetFunction(Local<FunctionTemplate> tmpl) {
		return tmpl->GetFunction(Isolate::GetCurrent()->GetCurrentContext()).ToLocalChecked();
	}

	Local<Value> Call(Local<Function> fn, Local<Object> recv, int argc, Local<Value> argv[]) {
		Local<Value> result;
		if (fn->Call(Isolate::GetCurrent()->GetCurrentContext(), recv, argc, argv).ToLocal(&result)) {
			return result;
		} else {
			return {};
		}
	}

	Local<Object> NewInstance(Isolate* isolate, Local<Function> fn, int argc, Local<Value> argv[]) {
		return fn->NewInstance(isolate->GetCurrentContext(), argc, argv).ToLocalChecked();
	}
#else
	Local<Function> GetFunction(Local<FunctionTemplate> tmpl) {
		return tmpl->GetFunction();
	}

	Local<Value> Call(Local<Function> fn, Local<Object> recv, int argc, Local<Value> argv[]) {
		return fn->Call(recv, argc, argv);
	}

	Handle<Object> NewInstance(Isolate* isolate, Local<Function> fn, int argc, Local<Value> argv[]) {
		return fn->NewInstance(argc, argv).ToLocalChecked();
	}
#endif

#if V8_AT_LEAST(4, 4)
	Local<Number> ToNumber(Local<Value> value) {
		return value->ToNumber(Isolate::GetCurrent()->GetCurrentContext()).ToLocalChecked();
	}
#else
	Handle<Number> ToNumber(Local<Value> value) {
		return value->ToNumber();
	}
#endif

#if V8_AT_LEAST(6, 1)
	Local<Value> GetStackTrace(TryCatch* try_catch, Local<Context> context) {
		return try_catch->StackTrace(context).ToLocalChecked();
	}
#else
	Local<Value> GetStackTrace(TryCatch* try_catch, Handle<Context> context) {
		return try_catch->StackTrace();
	}
#endif

// Workaround for v8 issue #1180
// http://code.google.com/p/v8/issues/detail?id=1180
// NOTE: it's not clear if this is still necessary (perhaps Isolate::SetStackLimit could be used?)
#if V8_AT_LEAST(6, 1)
	void fixStackLimit(Isolate* isolate, Local<Context> context) {
		Script::Compile(context, uni::NewLatin1String(isolate, "void 0;")).ToLocalChecked();
	}
#else
	void fixStackLimit(Isolate* isolate, Handle<Context> context) {
		Script::Compile(uni::NewLatin1String(isolate, "void 0;"));
	}
#endif

#if V8_AT_LEAST(3, 26)
	// Node v0.11.13+
	typedef PropertyCallbackInfo<Value> GetterCallbackInfo;
	typedef PropertyCallbackInfo<void> SetterCallbackInfo;
	typedef void FunctionType;
	typedef FunctionCallbackInfo<v8::Value> Arguments;

	class HandleScope {
		v8::HandleScope scope;
		public: HandleScope(Isolate* isolate) : scope(isolate) {}
	};

	template <class T>
	void Reset(Isolate* isolate, Persistent<T>& persistent, Local<T> handle) {
		persistent.Reset(isolate, handle);
	}
	template <class T>
	void Dispose(Isolate* isolate, Persistent<T>& handle) {
		handle.Reset();
	}
	template <class T>
	void ClearWeak(Isolate* isolate, Persistent<T>& handle) {
		handle.ClearWeak(isolate);
	}

	template <class T>
	void SetInternalPointer(Local<T> handle, int index, void* val) {
#if V8_AT_LEAST(14, 0)
		handle->SetAlignedPointerInInternalField(index, val, v8::kEmbedderDataTypeTagDefault);
#else
		handle->SetAlignedPointerInInternalField(index, val);
#endif
	}
	template <class T>
	void* GetInternalPointer(Local<T> handle, int index) {
#if V8_AT_LEAST(14, 0)
		return handle->GetAlignedPointerFromInternalField(index, v8::kEmbedderDataTypeTagDefault);
#else
		return handle->GetAlignedPointerFromInternalField(index);
#endif
	}

	template <class T>
	Local<T> Deref(Isolate* isolate, Persistent<T>& handle) {
		return Local<T>::New(isolate, handle);
	}

	template <class T>
	void Return(Local<T> handle, const Arguments& args) {
		args.GetReturnValue().Set(handle);
	}
	template <class T>
	// PropertyCallbackInfo must be taken by reference: since V8 13 it holds the argument slots inline,
	// so GetReturnValue().Set() on a by-value copy is silently lost.
	void Return(Local<T> handle, const GetterCallbackInfo& info) {
		info.GetReturnValue().Set(handle);
	}
	template <class T>
	void Return(Persistent<T>& handle, const GetterCallbackInfo& info) {
		info.GetReturnValue().Set(Local<T>::New(Isolate::GetCurrent(), handle));
	}

	Local<Value> ThrowException(Isolate* isolate, Local<Value> exception) {
		return isolate->ThrowException(exception);
	}

	Local<Context> GetCurrentContext(Isolate* isolate) {
		return isolate->GetCurrentContext();
	}

	Local<Primitive> Undefined(Isolate* isolate) {
		return v8::Undefined(isolate);
	}

	Local<Boolean> NewBoolean(Isolate* isolate, bool value) {
		return Boolean::New(isolate, value);
	}

	Local<Number> NewNumber(Isolate* isolate, double value) {
		return Number::New(isolate, value);
	}

	Local<FunctionTemplate> NewFunctionTemplate(
		Isolate* isolate,
		FunctionCallback callback,
		Local<Value> data = Local<Value>(),
		Local<Signature> signature = Local<Signature>(),
		int length = 0
	) {
		return FunctionTemplate::New(isolate, callback, data, signature, length);
	}

	Local<Signature> NewSignature(
		Isolate* isolate,
		Local<FunctionTemplate> receiver = Local<FunctionTemplate>()
	) {
		return Signature::New(isolate, receiver);
	}

	class ReverseIsolateScope {
		Isolate* isolate;
		public:
			explicit inline ReverseIsolateScope(Isolate* isolate) : isolate(isolate) {
				isolate->Exit();
			}
			inline ~ReverseIsolateScope() {
				isolate->Enter();
			}
	};

	void AdjustAmountOfExternalAllocatedMemory(Isolate* isolate, int64_t change_in_bytes) {
		isolate->AdjustAmountOfExternalAllocatedMemory(change_in_bytes);
	}
#else
	// Node v0.10.x and lower
	typedef AccessorInfo GetterCallbackInfo;
	typedef AccessorInfo SetterCallbackInfo;
	typedef Handle<Value> FunctionType;
	typedef Arguments Arguments;

	class HandleScope {
		v8::HandleScope scope;
		public: HandleScope(Isolate* isolate) {}
	};

	template <class T>
	void Reset(Isolate* isolate, Persistent<T>& persistent, Handle<T> handle) {
		persistent = Persistent<T>::New(handle);
	}
	template <class T>
	void Dispose(Isolate* isolate, Persistent<T>& handle) {
		handle.Dispose();
	}

	template <class T>
	void ClearWeak(Isolate* isolate, Persistent<T>& handle) {
		handle.ClearWeak();
	}

	template <class T>
	void SetInternalPointer(Handle<T> handle, int index, void* val) {
		handle->SetPointerInInternalField(index, val);
	}
	template <class T>
	void* GetInternalPointer(Handle<T> handle, int index) {
		return handle->GetPointerFromInternalField(index);
	}

	template <class T>
	Handle<T> Deref(Isolate* isolate, Persistent<T>& handle) {
		return Local<T>::New(handle);
	}

	Handle<Value> Return(Handle<Value> handle, GetterCallbackInfo info) {
		return handle;
	}

	Handle<Value> Return(Handle<Value> handle, const Arguments& args) {
		return handle;
	}

	Handle<Value> ThrowException(Isolate* isolate, Handle<Value> exception) {
		return ThrowException(exception);
	}

	Handle<Context> GetCurrentContext(Isolate* isolate) {
		return Context::GetCurrent();
	}

	Handle<Primitive> Undefined(Isolate* isolate) {
		return v8::Undefined();
	}

	Handle<Boolean> NewBoolean(Isolate* isolate, bool value) {
		return Boolean::New(value);
	}

	Handle<Number> NewNumber(Isolate* isolate, double value) {
		return Number::New(value);
	}

	Handle<FunctionTemplate> NewFunctionTemplate(
		Isolate* isolate,
		InvocationCallback callback,
		Handle<Value> data = Handle<Value>(),
		Handle<Signature> signature = Handle<Signature>(),
		int length = 0
	) {
		return FunctionTemplate::New(callback, data, signature);
	}

	Handle<Signature> NewSignature(
		Isolate* isolate,
		Handle<FunctionTemplate> receiver = Handle<FunctionTemplate>(),
		int argc = 0,
		Handle<FunctionTemplate> argv[] = 0
	) {
		return Signature::New(receiver, argc, argv);
	}

	class ReverseIsolateScope {
		public: explicit inline ReverseIsolateScope(Isolate* isolate) {}
	};

	void AdjustAmountOfExternalAllocatedMemory(Isolate* isolate, int64_t change_in_bytes) {
		V8::AdjustAmountOfExternalAllocatedMemory(change_in_bytes);
	}
#endif

#if V8_AT_LEAST(13, 0)
	// FunctionCallbackInfo::Holder() was removed in V8 13; This() is the documented replacement.
	inline Local<Object> Holder(const FunctionCallbackInfo<Value>& args) { return args.This(); }
#else
	inline Local<Object> Holder(const FunctionCallbackInfo<Value>& args) { return args.Holder(); }
#endif

#if V8_AT_LEAST(13, 0)
	// ObjectTemplate::SetAccessor / Object::SetAccessor were removed in V8 13; SetNativeDataProperty is the replacement.
	void SetAccessor(
		Isolate* isolate, Local<Object> object, Local<String> name,
		FunctionType (*getter)(Local<String>, const GetterCallbackInfo&),
		void (*setter)(Local<String> property, Local<Value> value, const SetterCallbackInfo&) = 0
	) {
		object->SetNativeDataProperty(isolate->GetCurrentContext(), name, (AccessorNameGetterCallback)getter, (AccessorNameSetterCallback)setter).ToChecked();
	}
#elif V8_AT_LEAST(6, 1)
	void SetAccessor(
		Isolate* isolate, Local<Object> object, Local<String> name,
		FunctionType (*getter)(Local<String>, const GetterCallbackInfo&),
		void (*setter)(Local<String> property, Local<Value> value, const SetterCallbackInfo&) = 0
	) {
		object->SetAccessor(isolate->GetCurrentContext(), name, (AccessorNameGetterCallback)getter, (AccessorNameSetterCallback)setter).ToChecked();
	}
#elif V8_AT_LEAST(4, 4)
	void SetAccessor(
		Isolate* isolate, Local<Object> object, Local<String> name,
		FunctionType (*getter)(Local<String>, const GetterCallbackInfo&),
		void (*setter)(Local<String> property, Local<Value> value, const SetterCallbackInfo&) = 0
	) {
		object->SetAccessor(isolate->GetCurrentContext(), name, (AccessorNameGetterCallback)getter, (AccessorNameSetterCallback)setter);
	}
#else
	void SetAccessor(
		Isolate* isolate, Local<Object> object, Local<String> name,
		FunctionType (*getter)(Local<String>, const GetterCallbackInfo&),
		void (*setter)(Local<String> property, Local<Value> value, const SetterCallbackInfo&) = 0
	) {
		object->SetAccessor(name, (AccessorNameGetterCallback)getter, (AccessorNameSetterCallback)setter);
	}
#endif

#if V8_AT_LEAST(3, 29)
	// This was actually added in 3.29.67
	void SetStackGuard(Isolate* isolate, void* guard) {
		isolate->SetStackLimit(reinterpret_cast<uintptr_t>(guard));
	}
#elif V8_AT_LEAST(3, 26)
	void SetStackGuard(Isolate* isolate, void* guard) {
		ResourceConstraints constraints;
		constraints.set_stack_limit(reinterpret_cast<uint32_t*>(guard));
		v8::SetResourceConstraints(isolate, &constraints);
	}
#else
	// Extra padding for old versions of v8. Shit's fucked.
	void SetStackGuard(Isolate* isolate, void* guard) {
		ResourceConstraints constraints;
		constraints.set_stack_limit(
			reinterpret_cast<uint32_t*>(guard) + 18 * 1024
		);
		v8::SetResourceConstraints(&constraints);
	}
#endif
}

class Fiber {

	private:
		static Locker* global_locker; // Node does not use locks or threads, so we need a global lock
		static Persistent<FunctionTemplate> tmpl;
		static Persistent<Function> fiber_object;
		static Fiber* current;
		static vector<Fiber*> orphaned_fibers;
		static Persistent<Value> fatal_stack;
#ifdef FIBERS_AWAIT_DISPATCH
		static Persistent<Function> microtask_dispatcher;
		static Persistent<Function> run_dispatched;
		static Persistent<ObjectTemplate> token_template;
		static double microtasks_dispatched;
#endif

		Isolate* isolate;
		Persistent<Object> handle;
		Persistent<Function> cb;
		Persistent<Context> v8_context;
		Persistent<Value> zombie_exception;
		Persistent<Value> yielded;
		bool yielded_exception;
		Coroutine* entry_fiber;
		Coroutine* this_fiber;
		bool started;
		bool yielding;
		bool zombie;
		bool resetting;

		static Fiber& Unwrap(Local<Object> handle) {
			assert(!handle.IsEmpty());
			assert(handle->InternalFieldCount() == 1);
			return *static_cast<Fiber*>(uni::GetInternalPointer(handle, 0));
		}

		Fiber(Local<Object> handle, Local<Function> cb, Local<Context> v8_context) :
			isolate(Isolate::GetCurrent()),
			started(false),
			yielding(false),
			zombie(false),
			resetting(false) {
			uni::Reset(isolate, this->handle, handle);
			uni::Reset(isolate, this->cb, cb);
			uni::Reset(isolate, this->v8_context, v8_context);

			MakeWeak();
			uni::SetInternalPointer(handle, 0, this);
		}

		virtual ~Fiber() {
			assert(!this->started);
			uni::Dispose(isolate, handle);
			uni::Dispose(isolate, cb);
			uni::Dispose(isolate, v8_context);
		}

		/**
		 * Call MakeWeak if it's ok for v8 to garbage collect this Fiber.
		 * i.e. After fiber completes, while yielded, or before started
		 */
		void MakeWeak() {
			if (handle.IsEmpty()) return; // garbage-collected fiber being unwound as a zombie
			uni::MakeWeak<WeakCallback>(isolate, handle, (void*)this);
		}

		/**
		 * And call ClearWeak if it's not ok for v8 to garbage collect this Fiber.
		 * i.e. While running.
		 */
		void ClearWeak() {
			if (handle.IsEmpty()) return; // see MakeWeak()
			handle.ClearWeak();
		}

		/**
		 * Called when there are no more references to this object in Javascript. If this happens and
		 * the fiber is currently suspended we'll unwind the fiber's stack by throwing exceptions in
		 * order to clear all references.
		 */
		static void WeakCallback(void* data) {
			Fiber& that = *static_cast<Fiber*>(data);
#if !V8_AT_LEAST(7, 4)
			// Deprecated in 0781f42b6
			assert(that.handle.IsNearDeath());
#endif
			assert(current != &that);

			// We'll unwind running fibers later... doing it from the garbage collector is bad news.
			if (that.started) {
				assert(that.yielding);
				orphaned_fibers.push_back(&that);
#if V8_AT_LEAST(10, 4)
				// kParameter is a phantom callback: V8 has already reclaimed the JS object and CHECKs that
				// the handle was reset before this callback returns ("Handle not reset in first callback").
				// The fiber is unwound and deleted by DestroyOrphans; there is no JS object to hand back.
				uni::Dispose(that.isolate, that.handle);
#else
				that.ClearWeak();
#endif
				return;
			}

			delete &that;
		}

		/**
		 * When the v8 garbage collector notifies us about dying fibers instead of unwindng their
		 * stack as soon as possible we put them aside to unwind later. Unwinding from the garbage
		 * collector leads to exponential time garbage collections if there are many orphaned Fibers,
		 * there's also the possibility of running out of stack space. It's generally bad news.
		 *
		 * So instead we have this function to clean up all the fibers after the garbage collection
		 * has finished.
		 */
		static void DestroyOrphans() {
			if (orphaned_fibers.empty()) {
				return;
			}
			vector<Fiber*> orphans(orphaned_fibers);
			orphaned_fibers.clear();

			for (vector<Fiber*>::iterator ii = orphans.begin(); ii != orphans.end(); ++ii) {
				Fiber& that = **ii;
				that.UnwindStack();

				if (that.yielded_exception) {
					// If you throw an exception from a fiber that's being garbage collected there's no way
					// to bubble that exception up to the application.
					auto stack(uni::Deref(that.isolate, fatal_stack));
					cerr <<
						"An exception was thrown from a Fiber which was being garbage collected. This error "
						"can not be gracefully recovered from. The only acceptable behavior is to terminate "
						"this application. The exception appears below:\n\n"
						<<*stack <<"\n";
					exit(1);
				} else {
					uni::Dispose(that.isolate, fatal_stack);
				}

				uni::Dispose(that.isolate, that.yielded);
#if V8_AT_LEAST(10, 4)
				// The JS object is gone (see WeakCallback); nothing can reference this fiber again.
				delete &that;
#else
				that.MakeWeak();
#endif
			}
		}

		/**
		 * Instantiate a new Fiber object. When a fiber is created it only grabs a handle to the
		 * callback; it doesn't create any new contexts until run() is called.
		 */
		static uni::FunctionType New(const uni::Arguments& args) {
			if (args.Length() != 1) {
				THROW(Exception::TypeError, "Fiber expects 1 argument");
			} else if (!args[0]->IsFunction()) {
				THROW(Exception::TypeError, "Fiber expects a function");
			} else if (!args.IsConstructCall()) {
				Local<Value> argv[1] = { args[0] };
				return uni::Return(uni::NewInstance(Isolate::GetCurrent(), uni::GetFunction(uni::Deref(Isolate::GetCurrent(), tmpl)), 1, argv), args);
			}

			Local<Function> fn = Local<Function>::Cast(args[0]);
			new Fiber(args.This(), fn, uni::GetCurrentContext(Isolate::GetCurrent()));
			return uni::Return(args.This(), args);
		}

		/**
		 * Begin or resume the current fiber. If the fiber is not currently running a new context will
		 * be created and the callback will start. Otherwise we switch back into the exist context.
		 */
		static uni::FunctionType Run(const uni::Arguments& args) {
			Fiber& that = Unwrap(uni::Holder(args));

			// There seems to be no better place to put this check..
			DestroyOrphans();

			if (that.started && !that.yielding) {
				THROW(Exception::Error, "This Fiber is already running");
			} else if (args.Length() > 1) {
				THROW(Exception::TypeError, "run() excepts 1 or no arguments");
			}

			if (!that.started) {
				// Create a new context with entry point `Fiber::RunFiber()`.
				void** data = new void*[2];
				data[0] = (void*)&args;
				data[1] = &that;
				that.this_fiber = Coroutine::create_fiber((void (*)(void*))RunFiber, data);
				if (!that.this_fiber) {
					delete[] data;
					THROW(Exception::RangeError, "Out of memory");
				}
				that.started = true;
			} else {
				// If the fiber is currently running put the first parameter to `run()` on `yielded`, then
				// the pending call to `yield()` will return that value. `yielded` in this case is just a
				// misnomer, we're just reusing the same handle.
				that.yielded_exception = false;
				if (args.Length()) {
					uni::Reset(that.isolate, that.yielded, args[0]);
				} else {
					uni::Reset<Value>(that.isolate, that.yielded, uni::Undefined(that.isolate));
				}
			}
			that.SwapContext();
			return uni::Return(that.ReturnYielded(), args);
		}

		/**
		 * Throw an exception into a currently yielding fiber.
		 */
		static uni::FunctionType ThrowInto(const uni::Arguments& args) {
			Fiber& that = Unwrap(uni::Holder(args));

			if (!that.yielding) {
				THROW(Exception::Error, "This Fiber is not yielding");
			} else if (args.Length() == 0) {
				uni::Reset<Value>(that.isolate, that.yielded, uni::Undefined(that.isolate));
			} else if (args.Length() == 1) {
				uni::Reset(that.isolate, that.yielded, args[0]);
			} else {
				THROW(Exception::TypeError, "throwInto() expects 1 or no arguments");
			}
			that.yielded_exception = true;
			that.SwapContext();
			return uni::Return(that.ReturnYielded(), args);
		}

		/**
		 * Unwinds a currently running fiber. If the fiber is not running then this function has no
		 * effect.
		 */
		static uni::FunctionType Reset(const uni::Arguments& args) {
			Fiber& that = Unwrap(uni::Holder(args));

			if (!that.started) {
				return uni::Return(uni::Undefined(that.isolate), args);
			} else if (!that.yielding) {
				THROW(Exception::Error, "This Fiber is not yielding");
			} else if (args.Length()) {
				THROW(Exception::TypeError, "reset() expects no arguments");
			}

			that.resetting = true;
			that.UnwindStack();
			that.resetting = false;
			that.MakeWeak();

			Local<Value> val = uni::Deref(that.isolate, that.yielded);
			uni::Dispose(that.isolate, that.yielded);
			if (that.yielded_exception) {
				return uni::Return(uni::ThrowException(that.isolate, val), args);
			} else {
				return uni::Return(val, args);
			}
		}

		/**
		 * Turns the fiber into a zombie and unwinds its whole stack.
		 *
		 * After calling this function you must either destroy this fiber or call MakeWeak() or it will
		 * be leaked.
		 */
		void UnwindStack() {
			assert(!zombie);
			assert(started);
			assert(yielding);
			zombie = true;

			// Setup an exception which will be thrown and rethrown from Fiber::Yield()
			Local<Value> zombie_exception = Exception::Error(uni::NewLatin1String(isolate, "This Fiber is a zombie"));
			uni::Reset(isolate, this->zombie_exception, zombie_exception);
			uni::Reset(isolate, yielded, zombie_exception);
			yielded_exception = true;

			// Swap context back to Fiber::Yield() which will throw an exception to unwind the stack.
			// Futher calls to yield from this fiber will rethrow the same exception.
			SwapContext();
			assert(!started);
			zombie = false;

			// Make sure this is the exception we threw
			if (yielded_exception && yielded == zombie_exception) {
				yielded_exception = false;
				uni::Dispose(isolate, yielded);
				uni::Reset<Value>(isolate, yielded, uni::Undefined(isolate));
			}
			uni::Dispose(isolate, this->zombie_exception);
		}

		/**
		 * Common logic between Run(), ThrowInto(), and UnwindStack(). This is essentially just a
		 * wrapper around this->fiber->() which also handles all the bookkeeping needed.
		 */
		void SwapContext() {

			entry_fiber = &Coroutine::current();
			Fiber* last_fiber = current;
			current = this;

#ifdef FIBERS_AWAIT_DISPATCH
			// While this fiber runs, the context's continuation-preserved embedder data (CPED) is the
			// marker. V8 copies CPED into every promise reaction registered meanwhile, and offers
			// those reactions to DispatchMicrotask() instead of running them on whatever stack is
			// draining the microtask queue.
			bool tag_reactions = !microtask_dispatcher.IsEmpty();
			Local<Context> cped_context;
			Local<Value> previous_cped;
			if (tag_reactions) {
				cped_context = Local<Context>::New(isolate, v8_context);
				previous_cped = GetCped(isolate, cped_context);
				// The marker is `true`: it lives in V8's read-only space and never moves. On V8 13 the
				// slot is a GC root visited once per archived thread (one per fiber), and visiting a
				// young object more than once in a scavenge corrupts the heap.
				SetCped(isolate, cped_context, v8::True(isolate));
			}
#endif

			// This will jump into either `RunFiber()` or `Yield()`, depending on if the fiber was
			// already running.
			{
				Unlocker unlocker(isolate);
				uni::ReverseIsolateScope isolate_scope(isolate);
				this_fiber->run();
			}

#ifdef FIBERS_AWAIT_DISPATCH
			if (tag_reactions) {
				SetCped(isolate, cped_context, previous_cped);
			}
#endif

			// At this point the fiber either returned or called `yield()`.
			current = last_fiber;
		}

		/**
		 * Grabs and resets this fiber's yielded value.
		 */
		Local<Value> ReturnYielded() {
			Local<Value> val = uni::Deref(isolate, yielded);
			uni::Dispose(isolate, yielded);
			if (yielded_exception) {
				return uni::ThrowException(isolate, val);
			} else {
				return val;
			}
		}

		/**
		 * This is the entry point for a new fiber, from `run()`.
		 */
		static void RunFiber(void** data) {
			const uni::Arguments* args = (const uni::Arguments*)data[0];
			Fiber& that = *(Fiber*)data[1];
			delete[] data;

			// New C scope so that the stack-allocated objects will be destroyed before calling
			// Coroutine::finish, because that function may not return, in which case the destructors in
			// this function won't be called.
			{
				Locker locker(that.isolate);
				Isolate::Scope isolate_scope(that.isolate);
				uni::HandleScope scope(that.isolate);

				// Set the stack guard for this "thread". V8's limit only bounds JS frames, so the
				// space below it is all the native code called from JS at the limit gets. Single
				// unprobed Node frames are already 16.5 KB (`StreamBase::WriteString`), so leave
				// 192 KiB, the same reserve Node keeps for Worker threads (PSEC-2901).
				uni::SetStackGuard(that.isolate, reinterpret_cast<char*>(that.this_fiber->bottom()) + 1024 * 192);

				uni::TryCatch try_catch(that.isolate);
				that.ClearWeak();
				Local<Context> v8_context = uni::Deref(that.isolate, that.v8_context);
				v8_context->Enter();

				uni::fixStackLimit(that.isolate, v8_context);

				Local<Value> yielded;
				if (args->Length()) {
					Local<Value> argv[1] = { (*args)[0] };
					yielded = uni::Call(uni::Deref(that.isolate, that.cb), v8_context->Global(), 1, argv);
				} else {
					yielded = uni::Call(uni::Deref(that.isolate, that.cb), v8_context->Global(), 0, NULL);
				}

				if (try_catch.HasCaught()) {
					uni::Reset(that.isolate, that.yielded, try_catch.Exception());
					that.yielded_exception = true;
					if (that.zombie && !that.resetting && !uni::Deref(that.isolate, that.yielded)->StrictEquals(uni::Deref(that.isolate, that.zombie_exception))) {
						// Throwing an exception from a garbage sweep
						uni::Reset(that.isolate, fatal_stack, uni::GetStackTrace(&try_catch, v8_context));
					}
				} else {
					uni::Reset(that.isolate, that.yielded, yielded);
					that.yielded_exception = false;
				}

				// Don't make weak until after notifying the garbage collector. Otherwise it may try and
				// free this very fiber!
				if (!that.zombie) {
					that.MakeWeak();
				}

				// Now safe to leave the context, this stack is done with JS.
				v8_context->Exit();
			}

			// The function returned (instead of yielding).
			that.started = false;
			that.this_fiber->finish(*that.entry_fiber, that.isolate);
		}

		/**
		 * Yield control back to the function that called `run()`. The first parameter to this function
		 * is returned from `run()`. The context is saved, to be later resumed from `run()`.
		 * note: sigh, there is a #define Yield() in WinBase.h on Windows
		 */
		static uni::FunctionType Yield_(const uni::Arguments& args) {
			if (current == NULL) {
				THROW(Exception::Error, "yield() called with no fiber running");
			}

			Fiber& that = *current;

			if (that.zombie) {
				return uni::Return(uni::ThrowException(that.isolate, uni::Deref(that.isolate, that.zombie_exception)), args);
			} else if (args.Length() == 0) {
				uni::Reset<Value>(that.isolate, that.yielded, Undefined(that.isolate));
			} else if (args.Length() == 1) {
				uni::Reset(that.isolate, that.yielded, args[0]);
			} else {
				THROW(Exception::TypeError, "yield() expects 1 or no arguments");
			}
			that.yielded_exception = false;

			// While not running this can be garbage collected if no one has a handle.
			that.MakeWeak();

			// Return control back to `Fiber::run()`. While control is outside this function we mark it as
			// ok to garbage collect. If no one ever has a handle to resume the function it's harmful to
			// keep the handle around.
			{
				Unlocker unlocker(that.isolate);
				uni::ReverseIsolateScope isolate_scope(that.isolate);
				that.yielding = true;
				that.entry_fiber->run();
				that.yielding = false;
			}
			// Now `run()` has been called again.

			// Don't garbage collect anymore!
			that.ClearWeak();

			// Return the yielded value
			return uni::Return(that.ReturnYielded(), args);
		}

		/**
		 * Getters for `started`, and `current`.
		 */
#if V8_AT_LEAST(14, 0)
		// V8 14 removed PropertyCallbackInfo::This(), and HolderV2() of a native data property is
		// the prototype, not the fiber. `started` is a plain accessor property there instead.
		static void GetStartedFn(const FunctionCallbackInfo<Value>& args) {
			Local<Object> self = args.This();
			if (self.IsEmpty() || self->InternalFieldCount() != 1) {
				args.GetReturnValue().SetUndefined();
				return;
			}
			Fiber& that = Unwrap(self);
			args.GetReturnValue().Set(uni::NewBoolean(that.isolate, that.started));
		}
#else
		static uni::FunctionType GetStarted(Local<String> property, const uni::GetterCallbackInfo& info) {
			if (info.This().IsEmpty() || info.This()->InternalFieldCount() != 1) {
				return uni::Return(uni::Undefined(Isolate::GetCurrent()), info);
			}
			Fiber& that = Unwrap(info.This());
			return uni::Return(uni::NewBoolean(that.isolate, that.started), info);
		}
#endif

		static uni::FunctionType GetCurrent(Local<String> property, const uni::GetterCallbackInfo& info) {
			if (current && !current->handle.IsEmpty()) {
				// The handle is empty while a garbage-collected fiber is being unwound as a zombie.
				return uni::Return(current->handle, info);
			} else {
				return uni::Return(uni::Undefined(Isolate::GetCurrent()), info);
			}
		}

		/**
		 * Allow access to coroutine pool size
		 */
		static uni::FunctionType GetPoolSize(Local<String> property, const uni::GetterCallbackInfo& info) {
			return uni::Return(uni::NewNumber(Isolate::GetCurrent(), Coroutine::pool_size), info);
		}

		static void SetPoolSize(Local<String> property, Local<Value> value, const uni::SetterCallbackInfo& info) {
			Coroutine::pool_size = uni::ToNumber(value)->Value();
		}

		/**
		 * Return number of fibers that have been created
		 */
		static uni::FunctionType GetFibersCreated(Local<String> property, const uni::GetterCallbackInfo& info) {
			return uni::Return(uni::NewNumber(Isolate::GetCurrent(), Coroutine::coroutines_created()), info);
		}

#ifdef FIBERS_AWAIT_DISPATCH
		/**
		 * Called by V8 for a promise reaction (e.g. the code after an `await`) that was registered
		 * while a fiber was running. Hands the job to the JS dispatcher, which runs it in a fiber.
		 * Returns false (V8 runs the job inline) if the dispatcher didn't start it.
		 */
		static bool DispatchMicrotask(Isolate* isolate, v8::DispatchedMicrotask* task, void* data) {
			if (microtask_dispatcher.IsEmpty()) {
				return false;
			}
			HandleScope scope(isolate);
			Local<Context> context = isolate->GetCurrentContext();
			Local<Object> token;
			if (!Local<ObjectTemplate>::New(isolate, token_template)->NewInstance(context).ToLocal(&token)) {
				return false;
			}
			uni::SetInternalPointer(token, 0, task);
			Local<Value> argv[2] = { Local<Function>::New(isolate, run_dispatched), token };
			{
				uni::TryCatch try_catch(isolate);
				Local<Value> ignored;
				if (!Local<Function>::New(isolate, microtask_dispatcher)->Call(context, Undefined(isolate), 2, argv).ToLocal(&ignored) && try_catch.HasCaught()) {
					String::Utf8Value message(isolate, try_catch.Exception());
					cerr << "fibers: microtask dispatcher threw: " << (*message ? *message : "<unknown>") << "\n";
				}
			}
			if (uni::GetInternalPointer(token, 0) != NULL) {
				// Never started: make the token inert and let V8 run the job inline.
				uni::SetInternalPointer(token, 0, NULL);
				return false;
			}
			++microtasks_dispatched;
			return true;
		}

		/**
		 * runDispatched(token): runs the job behind `token` on the current stack. Only the first call
		 * does anything.
		 */
		static uni::FunctionType RunDispatched(const uni::Arguments& args) {
			Isolate* isolate = args.GetIsolate();
			if (args.Length() != 1 || !args[0]->IsObject() || args[0].As<Object>()->InternalFieldCount() != 1) {
				THROW(Exception::TypeError, "runDispatched expects a dispatch token");
			}
			Local<Object> token = args[0].As<Object>();
			v8::DispatchedMicrotask* task = static_cast<v8::DispatchedMicrotask*>(uni::GetInternalPointer(token, 0));
			if (task != NULL) {
				uni::SetInternalPointer(token, 0, NULL);
				run_dispatched_microtask(isolate, task);
			}
			return uni::Return(uni::Undefined(isolate), args);
		}

		/**
		 * Fiber.__cpedInUse(): whether the CPED slot currently holds anything. Used to detect node 24's
		 * AsyncContextFrame, which keeps AsyncLocalStorage state in the same slot.
		 */
		static uni::FunctionType CpedInUse(const uni::Arguments& args) {
			Isolate* isolate = args.GetIsolate();
			Local<Value> cped = GetCped(isolate, isolate->GetCurrentContext());
			return uni::Return(uni::NewBoolean(isolate, !cped->IsUndefined()), args);
		}

		/**
		 * Fiber.__setMicrotaskDispatcher(fn): fn(runDispatched, token) must call
		 * runDispatched(token) synchronously, normally inside a new fiber.
		 */
		static uni::FunctionType SetMicrotaskDispatcher(const uni::Arguments& args) {
			Isolate* isolate = args.GetIsolate();
			if (args.Length() != 1 || !args[0]->IsFunction()) {
				THROW(Exception::TypeError, "__setMicrotaskDispatcher expects a function");
			}
			microtask_dispatcher.Reset(isolate, args[0].As<Function>());
			set_microtask_dispatch_callback(isolate, DispatchMicrotask, NULL);
			return uni::Return(uni::Undefined(isolate), args);
		}

		/**
		 * Fiber.__runNextDispatchable(): if the next queued microtask is also one that would be
		 * dispatched, run it on the current stack and return true. Lets the dispatch fiber run a
		 * run of such jobs without switching stacks for each one.
		 */
		static uni::FunctionType RunNextDispatchable(const uni::Arguments& args) {
			Isolate* isolate = args.GetIsolate();
			bool ran = run_next_dispatchable_microtask(isolate);
			return uni::Return(uni::NewBoolean(isolate, ran), args);
		}

		static uni::FunctionType GetMicrotasksDispatched(Local<String> property, const uni::GetterCallbackInfo& info) {
			return uni::Return(uni::NewNumber(Isolate::GetCurrent(), microtasks_dispatched), info);
		}
#endif

	public:
		/**
		 * Initialize the Fiber library.
		 */
		static void Init(Local<Object> target) {
			// Use a locker which won't get destroyed when this library gets unloaded. This is a hack
			// to prevent v8 from trying to clean up this "thread" while the whole application is
			// shutting down. TODO: There's likely a better way to accomplish this, but since the
			// application is going down lost memory isn't the end of the world. But with a regular lock
			// there's seg faults when node shuts down.
			Isolate* isolate = Isolate::GetCurrent();
			Local<Context> context = isolate->GetCurrentContext();
			global_locker = new Locker(isolate);
			current = NULL;

			// Fiber constructor
			Local<FunctionTemplate> tmpl = uni::NewFunctionTemplate(isolate, New);
			uni::Reset(isolate, Fiber::tmpl, tmpl);
			tmpl->SetClassName(uni::NewLatin1Symbol(isolate, "Fiber"));

			// Guard which only allows these methods to be called on a fiber; prevents
			// `fiber.run.call({})` from seg faulting.
			Local<Signature> sig = uni::NewSignature(isolate, tmpl);
			tmpl->InstanceTemplate()->SetInternalFieldCount(1);

			// Fiber.prototype
			Local<ObjectTemplate> proto = tmpl->PrototypeTemplate();
			proto->Set(uni::NewLatin1Symbol(isolate, "reset"),
				uni::NewFunctionTemplate(isolate, Reset, Local<Value>(), sig));
			proto->Set(uni::NewLatin1Symbol(isolate, "run"),
				uni::NewFunctionTemplate(isolate, Run, Local<Value>(), sig));
			proto->Set(uni::NewLatin1Symbol(isolate, "throwInto"),
				uni::NewFunctionTemplate(isolate, ThrowInto, Local<Value>(), sig));
#if V8_AT_LEAST(14, 0)
			proto->SetAccessorProperty(uni::NewLatin1Symbol(isolate, "started"),
				uni::NewFunctionTemplate(isolate, GetStartedFn, Local<Value>(), sig));
#elif V8_AT_LEAST(13, 0)
			proto->SetNativeDataProperty(uni::NewLatin1Symbol(isolate, "started"), (AccessorNameGetterCallback)GetStarted);
#else
			proto->SetAccessor(uni::NewLatin1Symbol(isolate, "started"), GetStarted);
#endif

			// Global yield() function
			Local<Function> yield = uni::GetFunction(uni::NewFunctionTemplate(isolate, Yield_));
			Local<String> sym_yield = uni::NewLatin1Symbol(isolate, "yield");
			target->Set(context, sym_yield, yield).FromJust();

			// Fiber properties
			Local<Function> fn = uni::GetFunction(tmpl);
			fn->Set(context, sym_yield, yield).FromJust();
			uni::SetAccessor(isolate, fn, uni::NewLatin1Symbol(isolate, "current"), GetCurrent);
			uni::SetAccessor(isolate, fn, uni::NewLatin1Symbol(isolate, "poolSize"), GetPoolSize, SetPoolSize);
			uni::SetAccessor(isolate, fn, uni::NewLatin1Symbol(isolate, "fibersCreated"), GetFibersCreated);
#ifdef FIBERS_AWAIT_DISPATCH
			set_microtask_dispatch_callback = (SetMicrotaskDispatchCallbackFn)dlsym(RTLD_DEFAULT, "v8_qualia_SetMicrotaskDispatchCallback");
			run_dispatched_microtask = (RunDispatchedMicrotaskFn)dlsym(RTLD_DEFAULT, "v8_qualia_RunDispatchedMicrotask");
			if (set_microtask_dispatch_callback && run_dispatched_microtask) {
				Local<ObjectTemplate> token_tmpl = ObjectTemplate::New(isolate);
				token_tmpl->SetInternalFieldCount(1);
				token_template.Reset(isolate, token_tmpl);
				run_dispatched.Reset(isolate, uni::GetFunction(uni::NewFunctionTemplate(isolate, RunDispatched)));
				fn->Set(context, uni::NewLatin1Symbol(isolate, "__setMicrotaskDispatcher"),
					uni::GetFunction(uni::NewFunctionTemplate(isolate, SetMicrotaskDispatcher))).FromJust();
				fn->Set(context, uni::NewLatin1Symbol(isolate, "__cpedInUse"),
					uni::GetFunction(uni::NewFunctionTemplate(isolate, CpedInUse))).FromJust();
				uni::SetAccessor(isolate, fn, uni::NewLatin1Symbol(isolate, "microtasksDispatched"), GetMicrotasksDispatched);
				run_next_dispatchable_microtask = (RunNextDispatchableMicrotaskFn)dlsym(RTLD_DEFAULT, "v8_qualia_RunNextDispatchableMicrotask");
				if (run_next_dispatchable_microtask) {
					fn->Set(context, uni::NewLatin1Symbol(isolate, "__runNextDispatchable"),
						uni::GetFunction(uni::NewFunctionTemplate(isolate, RunNextDispatchable))).FromJust();
				}
			}
#endif

			// Global Fiber
			target->Set(context, uni::NewLatin1Symbol(isolate, "Fiber"), fn).FromJust();
			uni::Reset(isolate, fiber_object, fn);
		}
};

Persistent<FunctionTemplate> Fiber::tmpl;
Persistent<Function> Fiber::fiber_object;
Locker* Fiber::global_locker;
Fiber* Fiber::current = NULL;
vector<Fiber*> Fiber::orphaned_fibers;
Persistent<Value> Fiber::fatal_stack;
#ifdef FIBERS_AWAIT_DISPATCH
Persistent<Function> Fiber::microtask_dispatcher;
Persistent<Function> Fiber::run_dispatched;
Persistent<ObjectTemplate> Fiber::token_template;
double Fiber::microtasks_dispatched = 0;
#endif
bool did_init = false;

#if !NODE_VERSION_AT_LEAST(0,10,0)
extern "C"
#endif
void init(Local<Object> target) {
	Isolate* isolate = Isolate::GetCurrent();
	Local<Context> context = isolate->GetCurrentContext();
	if (did_init || !target->Get(context, uni::NewLatin1Symbol(isolate, "Fiber")).ToLocalChecked()->IsUndefined()) {
		// Oh god. Node will call init() twice even though the library was loaded only once. See Node
		// issue #2621 (no fix).
		return;
	}
	did_init = true;
	uni::HandleScope scope(isolate);
	Coroutine::init(isolate);
	crash_handler::install();
	Fiber::Init(target);
	// Stack size in pointer-sized words: 1.25 MiB on 64-bit. The extra 256 KiB over the old 1 MiB
	// pays for the 192 KiB native reserve below V8's limit, so JS recursion depth stays the same.
	Coroutine::set_stack_size(160 * 1024);
}

NODE_MODULE(fibers, init)
