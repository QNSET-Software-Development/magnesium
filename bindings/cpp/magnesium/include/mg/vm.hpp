#pragma once

#include <mg/value.hpp>
#include <mg/error.hpp>
#include <mg/native.hpp>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace mg {

class GcRoot;
class Vm;

// The version of the runtime this program runs with, such as "1.3.1", the
// same as major * 10000 + minor * 100 + patch, and the bytecode format it
// reads and writes. A .mgc file loads only in a runtime with the same format.
inline std::string version() { return mg_version(); }
inline int version_number() { return mg_version_number(); }
inline uint32_t bytecode_format() { return mg_bytecode_format(); }

// Where a script is when the VM calls its hook (see Vm::set_hook).
struct HookInfo {
    uint64_t ticks;        // one tick per call and per loop iteration
    std::string function;  // named as in error traces
    std::string file;
    int line;
    int depth;             // frames on the call stack
};

// Returns the canonical name and source of a module, or nullopt to let the
// VM search files as usual (see Vm::set_module_resolver).
using ModuleResolver = std::function<std::optional<std::pair<std::string, std::string>>(
    const std::string& importer, const std::string& path)>;
// Returns false to stop the script (see Vm::set_hook).
using Hook = std::function<bool(const HookInfo& info, Vm& vm)>;

namespace detail {
// The VM a CancelHandle reaches; the Vm clears it before freeing the VM.
struct CancelTarget {
    std::mutex lock;
    ::VM* vm;
};

struct HookWrap {
    std::shared_ptr<VmControl> vm_control;
    Hook fn;
};
} // namespace detail

// Stops a VM's running script from another thread, for example a Stop
// button. Get one with Vm::cancel_handle(); copies can be used from any
// thread, and do nothing once the Vm is destroyed.
class CancelHandle {
public:
    // Asks the script to stop with a CancelledError at its next check
    // (every 1,024 calls and loop iterations, and in vm.join); its vm.spawn
    // children are cancelled too. The request stays until
    // Vm::clear_cancel(). Returns false when the VM no longer exists.
    bool cancel() const {
        std::lock_guard<std::mutex> guard(target_->lock);
        if (!target_->vm) return false;
        vm_request_cancel(target_->vm);
        return true;
    }

private:
    friend class Vm;
    explicit CancelHandle(std::shared_ptr<detail::CancelTarget> target)
        : target_(std::move(target)) {}
    std::shared_ptr<detail::CancelTarget> target_;
};

class Vm {
public:
    Vm()
        : raw_(vm_new()) {
        if (!raw_) throw std::runtime_error("failed to allocate VM");
        try {
            control_ = std::make_shared<VmControl>(VmControl{this, raw_});
            cancel_ = std::make_shared<detail::CancelTarget>();
            cancel_->vm = raw_;
        } catch (...) {
            vm_delete(raw_);
            raw_ = nullptr;
            throw;
        }
    }

    ~Vm() { release(); }

    Vm(const Vm&) = delete;
    Vm& operator=(const Vm&) = delete;
    Vm(Vm&& other) noexcept
        : raw_(other.raw_), control_(std::move(other.control_)),
          cancel_(std::move(other.cancel_)), resolver_(std::move(other.resolver_)),
          hook_(std::move(other.hook_)) {
        other.raw_ = nullptr;
        if (control_) {
            control_->owner = this;
            control_->raw = raw_;
        }
    }
    Vm& operator=(Vm&& other) noexcept {
        if (this != &other) {
            release();
            raw_ = other.raw_;
            other.raw_ = nullptr;
            control_ = std::move(other.control_);
            cancel_ = std::move(other.cancel_);
            resolver_ = std::move(other.resolver_);
            hook_ = std::move(other.hook_);
            if (control_) {
                control_->owner = this;
                control_->raw = raw_;
            }
        }
        return *this;
    }

    ::VM* raw_mut() { return raw_; }
    const ::VM* raw() const { return raw_; }

    InterpretResult interpret(const std::string& source) {
        auto cs = cstr(source);
        if (!cs) return InterpretResult::host_error(HostError::interior_nul("source"));
        auto r = vm_interpret(raw_, cs->c_str());
        return InterpretResult::from_raw_with_vm(r, raw_);
    }

    InterpretResult interpret_named(const std::string& source, const std::string& name) {
        auto cs = cstr(source);
        if (!cs) return InterpretResult::host_error(HostError::interior_nul("source"));
        auto cn = cstr(name);
        if (!cn) return InterpretResult::host_error(HostError::interior_nul("name"));
        auto r = vm_interpret_named(raw_, cs->c_str(), cn->c_str());
        return InterpretResult::from_raw_with_vm(r, raw_);
    }

    std::optional<::ObjFunction*> compile(const std::string& source) {
        auto cs = cstr(source);
        if (!cs) return std::nullopt;
        auto* fn = vm_compile(raw_, cs->c_str());
        return fn ? std::optional<::ObjFunction*>(fn) : std::nullopt;
    }

    std::optional<::ObjFunction*> compile_named(const std::string& source, const std::string& name) {
        auto cs = cstr(source);
        if (!cs) return std::nullopt;
        auto cn = cstr(name);
        if (!cn) return std::nullopt;
        auto* fn = vm_compile_named(raw_, cs->c_str(), cn->c_str());
        return fn ? std::optional<::ObjFunction*>(fn) : std::nullopt;
    }

    InterpretResult run_function(::ObjFunction* fn) {
        auto r = vm_run_function(raw_, fn);
        return InterpretResult::from_raw_with_vm(r, raw_);
    }

    bool save_bytecode(::ObjFunction* fn, const std::string& path) {
        auto cp = cstr(path);
        if (!cp) return false;
        return vm_save_bytecode(raw_, fn, cp->c_str());
    }

    std::optional<::ObjFunction*> load_bytecode(const std::string& path) {
        auto cp = cstr(path);
        if (!cp) return std::nullopt;
        auto* fn = vm_load_bytecode(raw_, cp->c_str());
        return fn ? std::optional<::ObjFunction*>(fn) : std::nullopt;
    }

    bool add_module_path(const std::string& directory) {
        auto cd = cstr(directory);
        if (!cd) return false;
        return vm_add_module_path(raw_, cd->c_str());
    }

    void clear_module_paths() { vm_clear_module_paths(raw_); }

    void set_deadline(std::chrono::milliseconds timeout) {
        auto ms = timeout.count();
        if (ms < 0) ms = 0;
        if (ms > static_cast<long long>(UINT32_MAX)) ms = UINT32_MAX;
        vm_set_deadline(raw_, static_cast<uint32_t>(ms));
    }

    void clear_deadline() { vm_clear_deadline(raw_); }

    // Runs scripts the host does not trust: C header imports, __ffi_bind,
    // file access, environment variables, the working directory and
    // vm.spawn return a PermissionError, and imports are found only in the
    // module paths. Off by default.
    void set_sandbox(bool enabled) { vm_set_sandbox(raw_, enabled); }
    bool is_sandboxed() const { return vm_is_sandboxed(raw_); }

    // Stops a script with a MemoryError when the memory the VM tracks for
    // its values would pass max_bytes even after collecting garbage. Child
    // VMs started by vm.spawn get the same limit. 0 removes it.
    void set_memory_limit(std::size_t max_bytes) { vm_set_memory_limit(raw_, max_bytes); }
    void clear_memory_limit() { vm_clear_memory_limit(raw_); }

    // A handle that stops this VM's running script from another thread.
    CancelHandle cancel_handle() const { return CancelHandle(cancel_); }
    // Asks the running script to stop, as CancelHandle::cancel() does from
    // another thread. The request stays until clear_cancel().
    void request_cancel() { vm_request_cancel(raw_); }
    void clear_cancel() { vm_clear_cancel(raw_); }
    bool cancel_requested() const { return vm_cancel_requested(raw_); }

    void push(Value v) { vm_push(raw_, v.to_raw()); }
    Value pop() { return Value::from_raw(vm_pop(raw_)); }

    void set_global(const std::string& name, Value v) {
        auto cn = cstr(name);
        if (!cn) return;
        vm_set_global_value(raw_, cn->c_str(), v.to_raw());
    }

    std::optional<Value> get_global(const std::string& name) {
        auto cn = cstr(name);
        if (!cn) return std::nullopt;
        ::Value out;
        if (vm_get_global_value(raw_, cn->c_str(), &out))
            return Value::from_raw(out);
        return std::nullopt;
    }

    void set_global_number(const std::string& name, double v) { set_global(name, Value::auto_val(v)); }
    void set_global_bool(const std::string& name, bool v) { set_global(name, Value::bool_val(v)); }

    void set_global_string(const std::string& name, const std::string& v) {
        auto cn = cstr(name);
        if (!cn) return;
        auto* s = copy_string(raw_, v.c_str(), static_cast<int>(v.size()));
        if (!s) return;
        vm_set_global_value(raw_, cn->c_str(), Value::obj_val(s).to_raw());
    }

    void register_native(const std::string& name, ::NativeFn func, int32_t arity) {
        auto cn = cstr(name);
        if (!cn) return;
        vm_register_native(raw_, cn->c_str(), func, arity, nullptr, nullptr);
    }

    void register_native_fn(const std::string& name, int32_t arity, NativeClosure f) {
        auto cn = cstr(name);
        if (!cn) return;

        auto* wrap = new NativeClosureWrap{control_, std::move(f)};
        vm_register_native(raw_, cn->c_str(), native_trampoline, arity,
                           static_cast<void*>(wrap), native_closure_finalizer);
    }

    Value new_native_handle(const std::string& type_name, void* data, void (*finalizer)(void*)) {
        auto cn = cstr(type_name);
        if (!cn) return Value::null();
        auto* handle = vm_new_native_handle(raw_, cn->c_str(), data, finalizer);
        if (!handle) return Value::null();
        return Value::from_raw(vm_native_handle_value(handle));
    }

    template<typename T>
    Value new_native_handle_t(const std::string& type_name, std::unique_ptr<T> data) {
        auto cn = cstr(type_name);
        if (!cn) return Value::null();
        auto* ptr = data.release();
        auto* handle = vm_new_native_handle(raw_, cn->c_str(), ptr,
            [](void* d) { delete static_cast<T*>(d); });
        if (!handle) { delete ptr; return Value::null(); }
        return Value::from_raw(vm_native_handle_value(handle));
    }

    void set_native_handle_method(Value handle, const std::string& name,
                                   ::NativeFn func, int32_t arity) {
        if (!handle.is_native_handle()) return;
        auto cn = cstr(name);
        if (!cn) return;
        vm_native_handle_set_method(raw_, handle.as_native_handle(), cn->c_str(),
                                     func, arity, nullptr, nullptr);
    }

    template<typename T>
    void set_native_handle_method_fn(Value handle, const std::string& type_name,
                                       const std::string& method_name, int32_t arity,
                                       std::function<Value(T&, NativeContext&)> f) {
        if (!handle.is_native_handle()) return;
        auto cm = cstr(method_name);
        if (!cm) return;

        auto* mc = new MethodClosure<T>{control_, type_name, std::move(f)};
        vm_native_handle_set_method(raw_, handle.as_native_handle(), cm->c_str(),
                                     method_trampoline<T>, arity,
                                     static_cast<void*>(mc), method_finalizer<T>);
    }

    template<typename T>
    T* native_handle_data(Value value, const std::string& type_name) {
        if (!value.is_native_handle()) return nullptr;
        auto cn = cstr(type_name);
        if (!cn) return nullptr;
        void* data = vm_native_handle_data(value.to_raw(), cn->c_str());
        return static_cast<T*>(data);
    }

    Value new_array_value() {
        auto* arr = new_array(raw_);
        return arr ? Value::obj_val(arr) : Value::null();
    }

    Value new_dict_value() {
        auto* d = new_dict(raw_);
        return d ? Value::obj_val(d) : Value::null();
    }

    std::string last_error_message() const {
        const char* message = vm_last_error(raw_);
        return message ? std::string(message) : "";
    }
    std::string last_error_trace() const {
        const char* trace = vm_last_error_trace(raw_);
        return trace ? std::string(trace) : "";
    }
    int32_t last_error_line() const { return vm_last_error_line(raw_); }
    // The 1-based byte column of the last error, or 0 when unknown.
    int32_t last_error_column() const { return vm_last_error_column(raw_); }
    // How to fix the last error, or "" when there is no hint.
    std::string last_error_hint() const {
        const char* hint = vm_last_error_hint(raw_);
        return hint ? std::string(hint) : "";
    }

    // One error of a failed compile. Lines and columns are 1-based, columns
    // and lengths count bytes, and 0 means unknown; related_line is 0 when
    // there is no second place, such as where an unclosed bracket opened.
    struct CompileError {
        std::string file;
        int32_t line = 0;
        int32_t column = 0;
        int32_t length = 0;
        std::string message;
        std::string label;
        std::string hint;
        std::string related_file;
        int32_t related_line = 0;
        int32_t related_column = 0;
        int32_t related_length = 0;
        std::string related_label;
    };

    // Every error of the last compile that failed; empty after one that worked.
    std::vector<CompileError> compile_errors() const {
        std::vector<CompileError> errors;
        int32_t count = vm_compile_error_count(raw_);
        for (int32_t i = 0; i < count; i++) {
            MgCompileError raw_error;
            if (!vm_compile_error(raw_, i, &raw_error)) continue;
            CompileError error;
            error.file = raw_error.file;
            error.line = raw_error.line;
            error.column = raw_error.column;
            error.length = raw_error.length;
            error.message = raw_error.message;
            error.label = raw_error.label;
            error.hint = raw_error.hint;
            error.related_file = raw_error.related_file;
            error.related_line = raw_error.related_line;
            error.related_column = raw_error.related_column;
            error.related_length = raw_error.related_length;
            error.related_label = raw_error.related_label;
            errors.push_back(std::move(error));
        }
        return errors;
    }
    void clear_error() { if (raw_) vm_clear_error(raw_); }

    int32_t frame_count() const { return vm_frame_count(raw_); }
    int32_t stack_top() const { return vm_stack_top(raw_); }
    size_t bytes_allocated() const { return vm_bytes_allocated(raw_); }

    // The most memory the VM has had allocated at once since it was created
    // or the peak was last reset.
    size_t peak_bytes_allocated() const { return vm_peak_bytes_allocated(raw_); }
    void reset_peak_bytes_allocated() { vm_reset_peak_bytes_allocated(raw_); }

    // Calls a Magnesium function, or a native function, with `args`, under
    // the VM's deadline, cancellation and memory limit; the values it
    // returned go to `results` when it is not null. It also works from inside
    // a native function while a script runs: then a failure is returned and
    // cleared from the VM, so the callback decides what happens next (return
    // ctx.error(...) for a recoverable error, or throw to stop the script).
    // The results are not rooted; use GcRoot to keep any across allocation.
    InterpretResult call(Value callable, const std::vector<Value>& args,
                         std::vector<Value>* results = nullptr) {
        std::vector<::Value> raw_args;
        raw_args.reserve(args.size());
        for (const auto& arg : args) raw_args.push_back(arg.to_raw());
        ::Value raw_results[256];
        int count = 0;
        bool nested = vm_frame_count(raw_) > 0;
        auto status = vm_call(raw_, callable.to_raw(), static_cast<int>(raw_args.size()),
                              raw_args.data(), raw_results, 256, &count);
        return finish_host_call(status, raw_results, count, results, nested);
    }

    // Resumes a coroutine (made with coroutine.create) until it yields,
    // returns or fails. On success the yielded or returned values go to
    // `results`, and *finished (when not null) says whether it returned.
    // Errors are handled as in call().
    InterpretResult resume(Value coroutine, std::vector<Value>* results = nullptr,
                           bool* finished = nullptr) {
        ::Value raw_results[256];
        int count = 0;
        bool nested = vm_frame_count(raw_) > 0;
        auto status = vm_resume(raw_, coroutine.to_raw(), raw_results, 256, &count);
        if (finished) *finished = status == ::InterpretResult::INTERPRET_OK;
        if (status == ::InterpretResult::INTERPRET_YIELD) status = ::InterpretResult::INTERPRET_OK;
        return finish_host_call(status, raw_results, count, results, nested);
    }

    // Loads a .mgc image from memory, with the same checks as
    // load_bytecode(); on failure last_error_message() says why.
    std::optional<::ObjFunction*> load_bytecode_from_memory(const void* data, size_t size) {
        auto* fn = vm_load_bytecode_from_memory(raw_, data, size);
        return fn ? std::optional<::ObjFunction*>(fn) : std::nullopt;
    }

    // Asks `resolver` first for every import compiled from now on, in sandbox
    // mode too. The canonical name it returns is the module's key in the
    // module cache; a scheme of its own, such as "plugin:tools/brush", keeps
    // it apart from file paths. A resolver that throws fails the import.
    void set_module_resolver(ModuleResolver resolver) {
        auto next = std::make_unique<ModuleResolver>(std::move(resolver));
        vm_set_module_resolver(raw_, resolver_trampoline, next.get());
        resolver_ = std::move(next);
    }
    void clear_module_resolver() {
        vm_set_module_resolver(raw_, nullptr, nullptr);
        resolver_.reset();
    }

    // Drops a module (or every module) from the cache, so the next import of
    // it runs the module again. Returns false if it was not cached.
    bool forget_module(const std::string& canonical_name) {
        auto cn = cstr(canonical_name);
        return cn && vm_forget_module(raw_, cn->c_str());
    }
    bool forget_all_modules() { return vm_forget_module(raw_, nullptr); }

    // Calls `hook` every `interval` ticks (one tick per call and per loop
    // iteration), at calls and loop iterations rather than on every line.
    // Ticks depend only on the script and its input, so a tick budget stops a
    // script at the same point on every machine. The hook returns false to
    // stop the script, with the error it raised with raise_error() or else a
    // HookError; a hook that throws stops it with a HookError.
    void set_hook(uint32_t interval, Hook hook) {
        auto next = std::make_unique<detail::HookWrap>(detail::HookWrap{control_, std::move(hook)});
        vm_set_hook(raw_, hook_trampoline, interval, next.get());
        hook_ = std::move(next);
    }
    void clear_hook() {
        vm_set_hook(raw_, nullptr, 0, nullptr);
        hook_.reset();
    }
    uint64_t ticks() const { return vm_ticks(raw_); }

    // Raises a runtime error with an error kind; the running script stops
    // when control returns to it.
    void raise_error(const std::string& kind, const std::string& message) {
        vm_raise_error(raw_, kind.c_str(), message.c_str());
    }

private:
    friend class GcRoot;

    InterpretResult finish_host_call(::InterpretResult status, const ::Value* raw_results,
                                     int count, std::vector<Value>* results, bool nested) {
        if (status != ::InterpretResult::INTERPRET_OK) {
            auto result = InterpretResult::from_raw_with_vm(status, raw_);
            if (nested) vm_clear_error(raw_);
            return result;
        }
        if (results) {
            results->clear();
            int kept = count < 256 ? count : 256;
            for (int i = 0; i < kept; i++) results->push_back(Value::from_raw(raw_results[i]));
        }
        return InterpretResult::ok();
    }

    static bool resolver_trampoline(::VM* vm, const char* importer, const char* path,
                                    void* userdata) {
        auto* resolver = static_cast<ModuleResolver*>(userdata);
        try {
            auto module = (*resolver)(importer ? importer : "", path ? path : "");
            if (!module) return false;
            vm_provide_module(vm, module->first.c_str(), module->second.data(),
                              module->second.size());
            return true;
        } catch (...) {
            return true;  // claimed without providing: the import fails
        }
    }

    static bool hook_trampoline(::VM* vm, const ::MgHookInfo* info, void* userdata) {
        auto* wrap = static_cast<detail::HookWrap*>(userdata);
        if (!wrap->vm_control || !wrap->vm_control->owner) return true;
        HookInfo copy{info->ticks, info->function ? info->function : "",
                      info->file ? info->file : "", info->line, info->depth};
        try {
            return wrap->fn(copy, *wrap->vm_control->owner);
        } catch (...) {
            vm_raise_error(vm, "HookError", "The host's hook threw an exception.");
            return false;
        }
    }

    std::optional<std::string> cstr(const std::string& s) {
        if (s.find('\0') != std::string::npos) return std::nullopt;
        return s;
    }

    void release() noexcept {
        if (control_) {
            control_->owner = nullptr;
            control_->raw = nullptr;
        }
        if (cancel_) {
            std::lock_guard<std::mutex> guard(cancel_->lock);
            cancel_->vm = nullptr;
        }
        if (raw_) {
            vm_delete(raw_);
            raw_ = nullptr;
        }
    }

    ::VM* raw_;
    std::shared_ptr<VmControl> control_;
    std::shared_ptr<detail::CancelTarget> cancel_;
    // Destroyed after release() deletes the VM, so it never calls a freed one.
    std::unique_ptr<ModuleResolver> resolver_;
    std::unique_ptr<detail::HookWrap> hook_;
};

// Sets a function the runtime calls with the message when it cannot
// continue, such as when the system runs out of memory. The runtime then
// prints the message and exits the process, so the handler can only log or
// save state, or exit itself. nullptr removes it. A VM's own memory limit
// (Vm::set_memory_limit) is not fatal.
inline void set_fatal_error_handler(MgFatalErrorHandler handler) {
    mg_set_fatal_error_handler(handler);
}

inline Value NativeContext::error(const std::string& kind, const std::string& message,
                                  const std::optional<std::string>& hint) {
    return Value::from_raw(mg_error_value(vm_->raw_mut(), kind.c_str(), message.c_str(),
                                          hint ? hint->c_str() : nullptr));
}

} // namespace mg
