#pragma once

#include <mg/value.hpp>
#include <mg/error.hpp>
#include <mg/native.hpp>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace mg {

class GcRoot;
class Vm;

namespace detail {
// The VM a CancelHandle reaches; the Vm clears it before freeing the VM.
struct CancelTarget {
    std::mutex lock;
    ::VM* vm;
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
          cancel_(std::move(other.cancel_)) {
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
    void clear_error() { if (raw_) vm_clear_error(raw_); }

    int32_t frame_count() const { return vm_frame_count(raw_); }
    int32_t stack_top() const { return vm_stack_top(raw_); }
    size_t bytes_allocated() const { return vm_bytes_allocated(raw_); }

private:
    friend class GcRoot;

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
