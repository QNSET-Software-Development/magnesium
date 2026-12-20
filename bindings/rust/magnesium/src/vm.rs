use magnesium_sys as sys;
use std::ffi::{CStr, CString};
use std::marker::PhantomData;
use std::ptr::NonNull;
use std::rc::{Rc, Weak};
use std::sync::{Arc, Mutex};

use crate::error::{CompileError, HostError, InterpretResult, RelatedPlace};
use crate::value::Value;

static FATAL_ERROR_HANDLER: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);

unsafe extern "C" fn call_fatal_error_handler(message: *const libc::c_char) {
    let raw = FATAL_ERROR_HANDLER.load(std::sync::atomic::Ordering::Acquire);
    if raw == 0 {
        return;
    }
    let handler: fn(&str) = std::mem::transmute::<usize, fn(&str)>(raw);
    let text = if message.is_null() {
        std::borrow::Cow::Borrowed("")
    } else {
        CStr::from_ptr(message).to_string_lossy()
    };
    // A panic must not unwind into C; the process exits next anyway.
    let _ = std::panic::catch_unwind(|| handler(&text));
}

/// Sets a function the runtime calls with the message when it cannot
/// continue, such as when the system runs out of memory. The runtime then
/// prints the message and exits the process, so the handler can only log
/// or save state, or exit itself. `None` removes it. A VM's own memory
/// limit (`Vm::set_memory_limit`) is not fatal.
pub fn set_fatal_error_handler(handler: Option<fn(&str)>) {
    match handler {
        Some(handler) => {
            FATAL_ERROR_HANDLER.store(handler as usize, std::sync::atomic::Ordering::Release);
            unsafe { sys::mg_set_fatal_error_handler(Some(call_fatal_error_handler)) }
        }
        None => {
            unsafe { sys::mg_set_fatal_error_handler(None) }
            FATAL_ERROR_HANDLER.store(0, std::sync::atomic::Ordering::Release);
        }
    }
}

pub type Ffi1 = extern "C" fn(f64) -> f64;
pub type Ffi2 = extern "C" fn(f64, f64) -> f64;

pub(crate) fn cstring(field: &'static str, value: &str) -> Result<CString, HostError> {
    CString::new(value).map_err(|_| HostError::InteriorNul { field })
}

pub(crate) fn byte_len(field: &'static str, value: &str) -> Result<libc::c_int, HostError> {
    libc::c_int::try_from(value.len()).map_err(|_| HostError::InputTooLong { field })
}

pub(crate) fn validate_arity(arity: libc::c_int) -> Result<(), HostError> {
    if (-1..=u8::MAX as libc::c_int).contains(&arity) {
        Ok(())
    } else {
        Err(HostError::InvalidArity { arity })
    }
}

fn validate_native(arity: libc::c_int, function: sys::NativeFn) -> Result<(), HostError> {
    validate_arity(arity)?;
    if function.is_none() {
        Err(HostError::MissingCallback)
    } else {
        Ok(())
    }
}

fn c_string(ptr: *const libc::c_char) -> String {
    if ptr.is_null() {
        String::new()
    } else {
        unsafe { CStr::from_ptr(ptr).to_string_lossy().into_owned() }
    }
}

#[derive(Clone)]
pub struct FunctionHandle {
    raw: NonNull<sys::ObjFunction>,
    root: Rc<RootHandle>,
}

impl FunctionHandle {
    pub fn as_raw(&self) -> *mut sys::ObjFunction {
        self.raw.as_ptr()
    }

    /// Roots a function the VM just compiled or loaded. `raw` is not null.
    pub(crate) fn from_loaded(owner: Rc<VmInner>, raw: *mut sys::ObjFunction) -> Self {
        let raw = NonNull::new(raw).expect("loaded function is null");
        let value = sys::SIGN_BIT | sys::QNAN | raw.as_ptr() as u64;
        FunctionHandle {
            raw,
            root: RootHandle::new(owner, value),
        }
    }
}

impl std::fmt::Debug for FunctionHandle {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        formatter
            .debug_struct("FunctionHandle")
            .field("raw", &self.raw)
            .finish_non_exhaustive()
    }
}

pub struct Vm {
    pub(crate) inner: Rc<VmInner>,
    resources: Vec<Weak<dyn crate::native::VmResourceLifecycle>>,
}

pub struct BorrowedVm<'vm> {
    raw: NonNull<sys::VM>,
    pub(crate) owner: Option<Rc<VmInner>>,
    _lifetime: PhantomData<&'vm mut sys::VM>,
    _not_send_sync: PhantomData<Rc<()>>,
}

impl<'vm> BorrowedVm<'vm> {
    pub(crate) unsafe fn from_raw(raw: *mut sys::VM, owner: Option<Rc<VmInner>>) -> Option<Self> {
        Some(Self {
            raw: NonNull::new(raw)?,
            owner,
            _lifetime: PhantomData,
            _not_send_sync: PhantomData,
        })
    }

    pub fn frame_count(&self) -> libc::c_int {
        unsafe { sys::vm_frame_count(self.raw.as_ptr()) }
    }

    pub fn bytes_allocated(&self) -> usize {
        unsafe { sys::vm_bytes_allocated(self.raw.as_ptr()) }
    }

    pub fn last_error_message(&self) -> String {
        c_string(unsafe { sys::vm_last_error(self.raw.as_ptr()) })
    }

    pub unsafe fn raw_mut(&mut self) -> *mut sys::VM {
        self.raw.as_ptr()
    }

    pub(crate) fn raw_ptr(&self) -> *mut sys::VM {
        self.raw.as_ptr()
    }
}

pub(crate) struct VmInner {
    raw: NonNull<sys::VM>,
    cancel: Arc<CancelTarget>,
    /// The module resolver and hook the C side calls back into. They are
    /// dropped after the VM is deleted, so the VM never calls a freed one.
    pub(crate) resolver: std::cell::RefCell<Option<Box<crate::host::ResolverFn>>>,
    pub(crate) hook: std::cell::RefCell<Option<Box<crate::host::HookFn>>>,
    _not_send_sync: PhantomData<Rc<()>>,
}

impl VmInner {
    pub(crate) fn raw(&self) -> *mut sys::VM {
        self.raw.as_ptr()
    }
}

impl Drop for VmInner {
    fn drop(&mut self) {
        // Cancel handles stop reaching the VM before it is freed.
        *self.cancel.vm.lock().unwrap_or_else(|e| e.into_inner()) = std::ptr::null_mut();
        unsafe { sys::vm_delete(self.raw()) };
    }
}

/// The VM a [`CancelHandle`] reaches, or null once the VM is freed.
struct CancelTarget {
    vm: Mutex<*mut sys::VM>,
}

// SAFETY: the pointer is only used for vm_request_cancel, which the C API
// allows from any thread, and only while holding the lock, which the VM's
// drop takes to clear the pointer before freeing it.
unsafe impl Send for CancelTarget {}
unsafe impl Sync for CancelTarget {}

/// Stops a VM's running script from another thread, for example a Stop
/// button. Get one with [`Vm::cancel_handle`]; it can be cloned and sent to
/// any thread, and does nothing once the VM is dropped.
#[derive(Clone)]
pub struct CancelHandle {
    target: Arc<CancelTarget>,
}

impl CancelHandle {
    /// Asks the script to stop with a `CancelledError` at its next check
    /// (every 1,024 calls and loop iterations, and in `vm.join`); its
    /// `vm.spawn` children are cancelled too. The request stays until
    /// [`Vm::clear_cancel`]. Returns false when the VM no longer exists.
    pub fn cancel(&self) -> bool {
        let vm = self.target.vm.lock().unwrap_or_else(|e| e.into_inner());
        if vm.is_null() {
            return false;
        }
        unsafe { sys::vm_request_cancel(*vm) };
        true
    }
}

pub(crate) struct RootHandle {
    raw: NonNull<sys::VMRoot>,
    owner: Rc<VmInner>,
}

impl RootHandle {
    pub(crate) fn new(owner: Rc<VmInner>, value: sys::Value) -> Rc<Self> {
        let raw = unsafe { sys::vm_root_value(owner.raw(), value) };
        Rc::new(Self {
            raw: NonNull::new(raw).expect("vm_root_value returned null"),
            owner,
        })
    }

    pub(crate) fn owner(&self) -> &Rc<VmInner> {
        &self.owner
    }
}

impl Drop for RootHandle {
    fn drop(&mut self) {
        unsafe { sys::vm_unroot_value(self.owner.raw(), self.raw.as_ptr()) };
    }
}

impl Vm {
    pub fn new() -> Self {
        let raw = unsafe { sys::vm_new() };
        Self {
            inner: Rc::new(VmInner {
                raw: NonNull::new(raw).expect("vm_new returned null"),
                cancel: Arc::new(CancelTarget {
                    vm: Mutex::new(raw),
                }),
                resolver: std::cell::RefCell::new(None),
                hook: std::cell::RefCell::new(None),
                _not_send_sync: PhantomData,
            }),
            resources: Vec::new(),
        }
    }

    pub(crate) fn track_resource<T>(&mut self, resource: &Rc<T>)
    where
        T: crate::native::VmResourceLifecycle + 'static,
    {
        self.resources
            .retain(|existing| existing.strong_count() != 0);
        let resource: Rc<dyn crate::native::VmResourceLifecycle> = Rc::clone(resource) as Rc<_>;
        self.resources.push(Rc::downgrade(&resource));
    }

    pub fn try_interpret(&mut self, source: &str) -> Result<InterpretResult, HostError> {
        let c_source = cstring("source", source)?;
        let result = unsafe { sys::vm_interpret(self.raw_mut(), c_source.as_ptr()) };
        Ok(unsafe { InterpretResult::from_raw_with_vm(result, self.raw_mut()) })
    }

    pub fn interpret(&mut self, source: &str) -> InterpretResult {
        match self.try_interpret(source) {
            Ok(result) => result,
            Err(error) => InterpretResult::host_error(error),
        }
    }

    pub fn try_interpret_named(
        &mut self,
        source: &str,
        name: &str,
    ) -> Result<InterpretResult, HostError> {
        let c_source = cstring("source", source)?;
        let c_name = cstring("name", name)?;
        let result =
            unsafe { sys::vm_interpret_named(self.raw_mut(), c_source.as_ptr(), c_name.as_ptr()) };
        Ok(unsafe { InterpretResult::from_raw_with_vm(result, self.raw_mut()) })
    }

    pub fn interpret_named(&mut self, source: &str, name: &str) -> InterpretResult {
        match self.try_interpret_named(source, name) {
            Ok(result) => result,
            Err(error) => InterpretResult::host_error(error),
        }
    }

    pub fn try_compile(&mut self, source: &str) -> Result<Option<FunctionHandle>, HostError> {
        self.try_compile_handle(source)
    }

    pub fn compile(&mut self, source: &str) -> Option<FunctionHandle> {
        self.try_compile(source).ok().flatten()
    }

    pub fn try_compile_handle(
        &mut self,
        source: &str,
    ) -> Result<Option<FunctionHandle>, HostError> {
        let c_source = cstring("source", source)?;
        let func = unsafe { sys::vm_compile(self.raw_mut(), c_source.as_ptr()) };
        Ok(NonNull::new(func).map(|raw| {
            let value = sys::SIGN_BIT | sys::QNAN | raw.as_ptr() as u64;
            FunctionHandle {
                raw,
                root: RootHandle::new(Rc::clone(&self.inner), value),
            }
        }))
    }

    pub fn compile_handle(&mut self, source: &str) -> Option<FunctionHandle> {
        self.try_compile_handle(source).ok().flatten()
    }

    pub fn try_compile_named(
        &mut self,
        source: &str,
        name: &str,
    ) -> Result<Option<FunctionHandle>, HostError> {
        self.try_compile_named_handle(source, name)
    }

    pub fn compile_named(&mut self, source: &str, name: &str) -> Option<FunctionHandle> {
        self.try_compile_named(source, name).ok().flatten()
    }

    pub fn try_compile_named_handle(
        &mut self,
        source: &str,
        name: &str,
    ) -> Result<Option<FunctionHandle>, HostError> {
        let c_source = cstring("source", source)?;
        let c_name = cstring("name", name)?;
        let func =
            unsafe { sys::vm_compile_named(self.raw_mut(), c_source.as_ptr(), c_name.as_ptr()) };
        Ok(NonNull::new(func).map(|raw| {
            let value = sys::SIGN_BIT | sys::QNAN | raw.as_ptr() as u64;
            FunctionHandle {
                raw,
                root: RootHandle::new(Rc::clone(&self.inner), value),
            }
        }))
    }

    pub fn compile_named_handle(&mut self, source: &str, name: &str) -> Option<FunctionHandle> {
        self.try_compile_named_handle(source, name).ok().flatten()
    }

    pub fn try_type_check(&mut self, source: &str, force_check: bool) -> Result<bool, HostError> {
        let c_source = cstring("source", source)?;
        let mut had_error = false;
        let ast = unsafe { sys::parse(c_source.as_ptr(), &mut had_error) };
        if ast.is_null() {
            return Ok(false);
        }
        if had_error {
            unsafe { sys::ast_free(ast) };
            return Ok(false);
        }
        let ok = unsafe { sys::mg_typecheck_ast(ast, force_check) };
        unsafe { sys::ast_free(ast) };
        Ok(ok)
    }

    pub fn type_check(&mut self, source: &str, force_check: bool) -> bool {
        self.try_type_check(source, force_check).unwrap_or(false)
    }

    pub fn try_run_compiled(
        &mut self,
        function: &FunctionHandle,
    ) -> Result<InterpretResult, HostError> {
        if !Rc::ptr_eq(function.root.owner(), &self.inner) {
            return Err(HostError::InvalidFunctionHandle);
        }
        let result = unsafe { sys::vm_run_function(self.raw_mut(), function.raw.as_ptr()) };
        Ok(unsafe { InterpretResult::from_raw_with_vm(result, self.raw_mut()) })
    }

    pub fn run_compiled(&mut self, function: &FunctionHandle) -> InterpretResult {
        match self.try_run_compiled(function) {
            Ok(result) => result,
            Err(error) => InterpretResult::host_error(error),
        }
    }

    pub unsafe fn run_function(&mut self, function: *mut sys::ObjFunction) -> InterpretResult {
        let result = sys::vm_run_function(self.raw_mut(), function);
        InterpretResult::from_raw_with_vm(result, self.raw_mut())
    }

    pub fn try_save_bytecode(
        &mut self,
        function: &FunctionHandle,
        path: &str,
    ) -> Result<bool, HostError> {
        if !Rc::ptr_eq(function.root.owner(), &self.inner) {
            return Err(HostError::InvalidFunctionHandle);
        }
        let c_path = cstring("path", path)?;
        Ok(
            unsafe {
                sys::vm_save_bytecode(self.raw_mut(), function.raw.as_ptr(), c_path.as_ptr())
            },
        )
    }

    pub fn save_bytecode(&mut self, function: &FunctionHandle, path: &str) -> bool {
        self.try_save_bytecode(function, path).unwrap_or(false)
    }

    pub fn try_load_bytecode(&mut self, path: &str) -> Result<Option<FunctionHandle>, HostError> {
        let c_path = cstring("path", path)?;
        let func = unsafe { sys::vm_load_bytecode(self.raw_mut(), c_path.as_ptr()) };
        Ok(NonNull::new(func).map(|raw| {
            let value = sys::SIGN_BIT | sys::QNAN | raw.as_ptr() as u64;
            FunctionHandle {
                raw,
                root: RootHandle::new(Rc::clone(&self.inner), value),
            }
        }))
    }

    pub fn load_bytecode(&mut self, path: &str) -> Option<FunctionHandle> {
        self.try_load_bytecode(path).ok().flatten()
    }

    pub fn try_add_module_path(&mut self, directory: &str) -> Result<bool, HostError> {
        let c_directory = cstring("directory", directory)?;
        Ok(unsafe { sys::vm_add_module_path(self.raw_mut(), c_directory.as_ptr()) })
    }

    pub fn add_module_path(&mut self, directory: &str) -> bool {
        self.try_add_module_path(directory).unwrap_or(false)
    }

    pub fn clear_module_paths(&mut self) {
        unsafe { sys::vm_clear_module_paths(self.raw_mut()) }
    }

    pub fn set_deadline(&mut self, timeout: std::time::Duration) {
        let ms = u32::try_from(timeout.as_millis()).unwrap_or(u32::MAX);
        unsafe { sys::vm_set_deadline(self.raw_mut(), ms) }
    }

    pub fn clear_deadline(&mut self) {
        unsafe { sys::vm_clear_deadline(self.raw_mut()) }
    }

    /// Runs scripts the host does not trust: C header imports, `__ffi_bind`,
    /// file access, environment variables, the working directory and
    /// `vm.spawn` return a `PermissionError`, and imports are found only in
    /// the module paths. Off by default.
    pub fn set_sandbox(&mut self, enabled: bool) {
        unsafe { sys::vm_set_sandbox(self.raw_mut(), enabled) }
    }

    pub fn is_sandboxed(&self) -> bool {
        unsafe { sys::vm_is_sandboxed(self.inner.raw()) }
    }

    /// Stops a script with a `MemoryError` when the memory the VM tracks
    /// for its values would pass `max_bytes` even after collecting garbage.
    /// Child VMs started by `vm.spawn` get the same limit. 0 removes it.
    pub fn set_memory_limit(&mut self, max_bytes: usize) {
        unsafe { sys::vm_set_memory_limit(self.raw_mut(), max_bytes) }
    }

    pub fn clear_memory_limit(&mut self) {
        unsafe { sys::vm_clear_memory_limit(self.raw_mut()) }
    }

    /// A handle that stops this VM's running script from another thread.
    pub fn cancel_handle(&self) -> CancelHandle {
        CancelHandle {
            target: Arc::clone(&self.inner.cancel),
        }
    }

    /// Asks the running script to stop with a `CancelledError`, as
    /// [`CancelHandle::cancel`] does from another thread.
    pub fn request_cancel(&self) {
        unsafe { sys::vm_request_cancel(self.inner.raw()) }
    }

    /// Clears a cancel request, so later runs are no longer stopped.
    pub fn clear_cancel(&mut self) {
        unsafe { sys::vm_clear_cancel(self.raw_mut()) }
    }

    pub fn cancel_requested(&self) -> bool {
        unsafe { sys::vm_cancel_requested(self.inner.raw()) }
    }

    pub fn push(&mut self, value: Value) {
        if value.belongs_to(&self.inner) {
            unsafe { sys::vm_push(self.raw_mut(), value.raw_ref()) }
        }
    }

    pub fn pop(&mut self) -> Value {
        Value::from_vm_raw(
            unsafe { sys::vm_pop(self.raw_mut()) },
            Rc::clone(&self.inner),
        )
    }

    pub fn try_set_global(&mut self, name: &str, value: Value) -> Result<(), HostError> {
        if !value.belongs_to(&self.inner) {
            return Err(HostError::ForeignValue);
        }
        let c_name = cstring("name", name)?;
        if unsafe { sys::vm_set_global_value(self.raw_mut(), c_name.as_ptr(), value.raw_ref()) } {
            Ok(())
        } else {
            Err(HostError::AllocationFailed {
                operation: "set global",
            })
        }
    }

    pub fn set_global(&mut self, name: &str, value: Value) {
        let _ = self.try_set_global(name, value);
    }

    pub fn try_set_global_number(&mut self, name: &str, value: f64) -> Result<(), HostError> {
        self.try_set_global(name, Value::auto_val(value))
    }

    pub fn set_global_number(&mut self, name: &str, value: f64) {
        let _ = self.try_set_global_number(name, value);
    }

    pub fn try_set_global_bool(&mut self, name: &str, value: bool) -> Result<(), HostError> {
        self.try_set_global(name, Value::bool_val(value))
    }

    pub fn set_global_bool(&mut self, name: &str, value: bool) {
        let _ = self.try_set_global_bool(name, value);
    }

    pub fn try_set_global_string(&mut self, name: &str, value: &str) -> Result<(), HostError> {
        let value_len = byte_len("value", value)?;
        let string = unsafe { sys::copy_string(self.raw_mut(), value.as_ptr().cast(), value_len) };
        if string.is_null() {
            return Err(HostError::AllocationFailed {
                operation: "copy string",
            });
        }
        self.try_set_global(
            name,
            Value::from_vm_raw(
                sys::SIGN_BIT | sys::QNAN | string as u64,
                Rc::clone(&self.inner),
            ),
        )
    }

    pub fn set_global_string(&mut self, name: &str, value: &str) {
        let _ = self.try_set_global_string(name, value);
    }

    pub fn new_array_value(&mut self) -> Result<Value, HostError> {
        let array = unsafe { sys::new_array(self.raw_mut()) };
        if array.is_null() {
            Err(HostError::AllocationFailed {
                operation: "new array",
            })
        } else {
            Ok(Value::from_vm_raw(
                sys::SIGN_BIT | sys::QNAN | array as u64,
                Rc::clone(&self.inner),
            ))
        }
    }

    pub fn new_dict_value(&mut self) -> Result<Value, HostError> {
        let dict = unsafe { sys::new_dict(self.raw_mut()) };
        if dict.is_null() {
            Err(HostError::AllocationFailed {
                operation: "new dict",
            })
        } else {
            Ok(Value::from_vm_raw(
                sys::SIGN_BIT | sys::QNAN | dict as u64,
                Rc::clone(&self.inner),
            ))
        }
    }

    pub fn try_get_global(&mut self, name: &str) -> Result<Option<Value>, HostError> {
        let c_name = cstring("name", name)?;
        let mut value: sys::Value = 0;
        let found =
            unsafe { sys::vm_get_global_value(self.raw_mut(), c_name.as_ptr(), &mut value) };
        Ok(if found {
            Some(Value::from_vm_raw(value, Rc::clone(&self.inner)))
        } else {
            None
        })
    }

    pub fn get_global(&mut self, name: &str) -> Option<Value> {
        self.try_get_global(name).ok().flatten()
    }

    pub unsafe fn try_register_native(
        &mut self,
        name: &str,
        func: sys::NativeFn,
        arity: libc::c_int,
    ) -> Result<(), HostError> {
        validate_native(arity, func)?;
        let c_name = cstring("name", name)?;
        unsafe {
            sys::vm_register_native(
                self.raw_mut(),
                c_name.as_ptr(),
                func,
                arity,
                std::ptr::null_mut(),
                None,
            )
        };
        Ok(())
    }

    pub unsafe fn register_native(&mut self, name: &str, func: sys::NativeFn, arity: libc::c_int) {
        let _ = self.try_register_native(name, func, arity);
    }

    pub fn register_ffi1(&mut self, name: &str, func: Ffi1) -> Result<(), HostError> {
        unsafe { self.register_ffi_raw_unchecked(name, func as *const () as *mut libc::c_void, 1) }
    }

    pub fn register_ffi2(&mut self, name: &str, func: Ffi2) -> Result<(), HostError> {
        unsafe { self.register_ffi_raw_unchecked(name, func as *const () as *mut libc::c_void, 2) }
    }

    pub unsafe fn register_ffi_raw_unchecked(
        &mut self,
        name: &str,
        func: *mut libc::c_void,
        arity: libc::c_int,
    ) -> Result<(), HostError> {
        let c_name = cstring("name", name)?;
        let ffi = sys::vm_register_ffi(self.raw_mut(), c_name.as_ptr(), func, arity);
        if ffi.is_null() {
            Err(HostError::AllocationFailed {
                operation: "register ffi",
            })
        } else {
            Ok(())
        }
    }

    pub fn try_new_native_handle<T: 'static>(
        &mut self,
        type_name: &str,
        data: T,
    ) -> Result<Value, HostError> {
        let c_type = cstring("type_name", type_name)?;
        let data = Rc::new(crate::native::NativeData::new(data));
        self.track_resource(&data);
        let data = Rc::into_raw(data).cast_mut().cast::<libc::c_void>();
        let raw = unsafe {
            sys::vm_new_native_handle(
                self.raw_mut(),
                c_type.as_ptr(),
                data,
                Some(crate::native::native_data_finalizer::<T>),
            )
        };
        if raw.is_null() {
            unsafe {
                drop(Rc::from_raw(data as *const crate::native::NativeData<T>));
            }
            Err(HostError::AllocationFailed {
                operation: "new native handle",
            })
        } else {
            Ok(Value::from_vm_raw(
                unsafe { sys::vm_native_handle_value(raw) },
                Rc::clone(&self.inner),
            ))
        }
    }

    pub fn new_native_handle<T: 'static>(&mut self, type_name: &str, data: T) -> Value {
        self.try_new_native_handle(type_name, data)
            .unwrap_or_else(|_| Value::null())
    }

    pub unsafe fn try_set_native_handle_method(
        &mut self,
        handle: &Value,
        name: &str,
        func: sys::NativeFn,
        arity: libc::c_int,
    ) -> Result<(), HostError> {
        validate_native(arity, func)?;
        if !handle.is_native_handle() || !handle.belongs_to(&self.inner) {
            return Err(HostError::InvalidNativeHandle);
        }
        let c_name = cstring("name", name)?;
        let ok = unsafe {
            sys::vm_native_handle_set_method(
                self.raw_mut(),
                handle.as_native_handle(),
                c_name.as_ptr(),
                func,
                arity,
                std::ptr::null_mut(),
                None,
            )
        };
        if ok {
            Ok(())
        } else {
            Err(HostError::AllocationFailed {
                operation: "set native handle method",
            })
        }
    }

    pub unsafe fn set_native_handle_method(
        &mut self,
        handle: &Value,
        name: &str,
        func: sys::NativeFn,
        arity: libc::c_int,
    ) {
        let _ = self.try_set_native_handle_method(handle, name, func, arity);
    }

    pub unsafe fn try_set_native_handle_method_fn<T: 'static>(
        &mut self,
        handle: &Value,
        type_name: &str,
        method_name: &str,
        arity: libc::c_int,
        f: impl FnMut(&mut T, crate::native::NativeContext) -> Value + 'static,
    ) -> Result<(), HostError> {
        validate_arity(arity)?;
        if !handle.is_native_handle() || !handle.belongs_to(&self.inner) {
            return Err(HostError::InvalidNativeHandle);
        }
        let c_method = cstring("method_name", method_name)?;

        let type_name_cstr = std::ffi::CString::new(type_name)
            .map_err(|_| HostError::InteriorNul { field: "type_name" })?;

        let closure = Rc::new(crate::native::MethodClosure::<T>::new(
            type_name_cstr,
            Rc::downgrade(&self.inner),
            f,
        ));
        self.track_resource(&closure);

        let userdata = Rc::into_raw(closure).cast_mut().cast::<libc::c_void>();

        let ok = unsafe {
            sys::vm_native_handle_set_method(
                self.raw_mut(),
                handle.as_native_handle(),
                c_method.as_ptr(),
                Some(crate::native::method_trampoline::<T>),
                arity,
                userdata,
                Some(crate::native::method_finalizer::<T>),
            )
        };
        if ok {
            Ok(())
        } else {
            unsafe {
                let _ = Rc::from_raw(userdata as *const crate::native::MethodClosure<T>);
            }
            Err(HostError::AllocationFailed {
                operation: "set native handle method fn",
            })
        }
    }

    pub unsafe fn set_native_handle_method_fn<T: 'static>(
        &mut self,
        handle: &Value,
        type_name: &str,
        method_name: &str,
        arity: libc::c_int,
        f: impl FnMut(&mut T, crate::native::NativeContext) -> Value + 'static,
    ) {
        let _ = self.try_set_native_handle_method_fn(handle, type_name, method_name, arity, f);
    }

    pub unsafe fn native_handle_data_ref<T>(
        &self,
        value: &Value,
        type_name: &str,
    ) -> Result<Option<&T>, HostError> {
        if !value.belongs_to(&self.inner) {
            return Err(HostError::ForeignValue);
        }
        let c_type = cstring("type_name", type_name)?;
        let data = sys::vm_native_handle_data(value.raw_ref(), c_type.as_ptr());
        Ok(if data.is_null() {
            None
        } else {
            Some(&*data.cast::<T>())
        })
    }

    pub unsafe fn native_handle_data_mut<T>(
        &mut self,
        value: &Value,
        type_name: &str,
    ) -> Result<Option<&mut T>, HostError> {
        if !value.belongs_to(&self.inner) {
            return Err(HostError::ForeignValue);
        }
        let c_type = cstring("type_name", type_name)?;
        let data = sys::vm_native_handle_data(value.raw_ref(), c_type.as_ptr());
        Ok(if data.is_null() {
            None
        } else {
            Some(&mut *data.cast::<T>())
        })
    }

    pub unsafe fn native_handle_data<T>(
        &self,
        value: &Value,
        type_name: &str,
    ) -> Result<Option<*mut T>, HostError> {
        let c_type = cstring("type_name", type_name)?;
        if !value.belongs_to(&self.inner) {
            return Err(HostError::ForeignValue);
        }
        let data = sys::vm_native_handle_data(value.raw_ref(), c_type.as_ptr());
        Ok(if data.is_null() {
            None
        } else {
            Some(data.cast::<T>())
        })
    }

    pub fn last_error_message(&self) -> String {
        c_string(unsafe { sys::vm_last_error(self.inner.raw()) })
    }

    pub fn last_error_trace(&self) -> String {
        c_string(unsafe { sys::vm_last_error_trace(self.inner.raw()) })
    }

    pub fn last_error_file(&self) -> String {
        c_string(unsafe { sys::vm_last_error_file(self.inner.raw()) })
    }

    pub fn last_error_function(&self) -> String {
        c_string(unsafe { sys::vm_last_error_function(self.inner.raw()) })
    }

    pub fn last_error_line(&self) -> libc::c_int {
        unsafe { sys::vm_last_error_line(self.inner.raw()) }
    }

    /// The 1-based byte column of the last error, or 0 when unknown.
    pub fn last_error_column(&self) -> libc::c_int {
        unsafe { sys::vm_last_error_column(self.inner.raw()) }
    }

    /// How to fix the last error, or "" when there is no hint.
    pub fn last_error_hint(&self) -> String {
        c_string(unsafe { sys::vm_last_error_hint(self.inner.raw()) })
    }

    /// Every error of the last compile that failed, in the order reported; empty
    /// after a compile that worked.
    pub fn compile_errors(&self) -> Vec<CompileError> {
        let raw = self.inner.raw();
        let count = unsafe { sys::vm_compile_error_count(raw) };
        let mut errors = Vec::with_capacity(count.max(0) as usize);
        for index in 0..count {
            let mut error = std::mem::MaybeUninit::<sys::MgCompileError>::uninit();
            if !unsafe { sys::vm_compile_error(raw, index, error.as_mut_ptr()) } {
                continue;
            }
            let error = unsafe { error.assume_init() };
            let related = if error.related_line > 0 {
                Some(RelatedPlace {
                    file: c_string(error.related_file),
                    line: error.related_line,
                    column: error.related_column,
                    length: error.related_length,
                    label: c_string(error.related_label),
                })
            } else {
                None
            };
            errors.push(CompileError {
                file: c_string(error.file),
                line: error.line,
                column: error.column,
                length: error.length,
                message: c_string(error.message),
                label: c_string(error.label),
                hint: c_string(error.hint),
                related,
            });
        }
        errors
    }

    pub fn clear_error(&mut self) {
        unsafe { sys::vm_clear_error(self.raw_mut()) };
    }

    pub fn raw_mut(&mut self) -> *mut sys::VM {
        self.inner.raw()
    }

    pub fn raw(&self) -> *const sys::VM {
        self.inner.raw()
    }

    pub fn frame_count(&self) -> libc::c_int {
        unsafe { sys::vm_frame_count(self.inner.raw()) }
    }

    pub fn bytes_allocated(&self) -> usize {
        unsafe { sys::vm_bytes_allocated(self.inner.raw()) }
    }
}

impl Drop for Vm {
    fn drop(&mut self) {
        for resource in self.resources.drain(..) {
            if let Some(resource) = resource.upgrade() {
                resource.clear();
            }
        }
    }
}

impl Default for Vm {
    fn default() -> Self {
        Self::new()
    }
}
