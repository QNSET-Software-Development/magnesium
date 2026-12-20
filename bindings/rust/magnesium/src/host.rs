//! Host-side control of a VM: calling script functions and resuming
//! coroutines from Rust, resolving imports, hooks and tick counts, loading
//! bytecode from memory, peak memory, and the runtime's version.

// Calls and resumes fail with the crate's InterpretError, which carries the
// script error's text; boxing it here would make these the odd ones out.
#![allow(clippy::result_large_err)]

use std::ffi::{CStr, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::rc::Rc;

use magnesium_sys as sys;

use crate::error::{HostError, InterpretError, MgError};
use crate::native::NativeContext;
use crate::value::Value;
use crate::vm::{FunctionHandle, Vm, VmInner};

/// The version of the runtime this program runs with, such as "1.3.0".
pub fn version() -> &'static str {
    unsafe { CStr::from_ptr(sys::mg_version()) }
        .to_str()
        .unwrap_or("")
}

/// The runtime's version as major * 10000 + minor * 100 + patch.
pub fn version_number() -> i32 {
    unsafe { sys::mg_version_number() }
}

/// The bytecode format this runtime reads and writes. A `.mgc` file loads
/// only in a runtime with the same format.
pub fn bytecode_format() -> u32 {
    unsafe { sys::mg_bytecode_format() }
}

/// What resuming a coroutine produced.
#[derive(Debug)]
pub enum Resumed {
    /// The coroutine yielded these values and can be resumed again.
    Yielded(Vec<Value>),
    /// The coroutine finished and returned these values.
    Returned(Vec<Value>),
}

/// Where a script is when the VM calls its hook.
#[derive(Debug, Clone)]
pub struct HookInfo {
    /// The VM's tick count: one tick per call and per loop iteration.
    pub ticks: u64,
    /// The running function, named as in error traces.
    pub function: String,
    /// Its source name, or "".
    pub file: String,
    pub line: i32,
    /// Frames on the call stack.
    pub depth: i32,
}

/// What a hook tells the VM to do next.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum HookResult {
    Continue,
    /// Stop the script with this error, such as a "BudgetError".
    Stop {
        kind: String,
        message: String,
    },
}

pub(crate) type ResolverFn = Box<dyn FnMut(&str, &str) -> Option<(String, String)>>;
pub(crate) type HookFn = Box<dyn FnMut(&HookInfo) -> HookResult>;

const MAX_RESULTS: usize = 256;

fn text(ptr: *const libc::c_char) -> String {
    if ptr.is_null() {
        String::new()
    } else {
        unsafe { CStr::from_ptr(ptr).to_string_lossy().into_owned() }
    }
}

fn to_value(raw: sys::Value, owner: Option<&Rc<VmInner>>) -> Value {
    match owner {
        Some(owner) => Value::from_vm_raw(raw, Rc::clone(owner)),
        None => unsafe { Value::from_raw(raw) },
    }
}

fn check_values(owner: Option<&Rc<VmInner>>, values: &[&Value]) -> Result<(), InterpretError> {
    if let Some(owner) = owner {
        if values.iter().any(|value| !value.belongs_to(owner)) {
            return Err(InterpretError::HostError(HostError::ForeignValue));
        }
    }
    Ok(())
}

/// vm_call for both the owning `Vm` and a native callback's context.
fn call_on(
    vm: *mut sys::VM,
    owner: Option<&Rc<VmInner>>,
    callable: &Value,
    args: &[Value],
) -> Result<Vec<Value>, InterpretError> {
    check_values(owner, &[callable])?;
    check_values(owner, &args.iter().collect::<Vec<_>>())?;
    if args.len() >= sys::MAX_REGISTERS as usize {
        return Err(InterpretError::HostError(HostError::InputTooLong {
            field: "args",
        }));
    }
    let raw_args: Vec<sys::Value> = args.iter().map(Value::raw_ref).collect();
    let mut results = [0 as sys::Value; MAX_RESULTS];
    let mut count: libc::c_int = 0;
    let status = unsafe {
        sys::vm_call(
            vm,
            callable.raw_ref(),
            raw_args.len() as libc::c_int,
            raw_args.as_ptr(),
            results.as_mut_ptr(),
            MAX_RESULTS as libc::c_int,
            &mut count,
        )
    };
    match status {
        sys::InterpretResult::Ok => {
            let kept = (count.max(0) as usize).min(MAX_RESULTS);
            Ok(results[..kept]
                .iter()
                .map(|raw| to_value(*raw, owner))
                .collect())
        }
        sys::InterpretResult::RuntimeError => Err(InterpretError::RuntimeError(unsafe {
            MgError::from_vm(vm)
        })),
        sys::InterpretResult::CompileError => Err(InterpretError::CompileError),
        sys::InterpretResult::Yield => Err(InterpretError::Yield),
    }
}

/// vm_resume for both the owning `Vm` and a native callback's context.
fn resume_on(
    vm: *mut sys::VM,
    owner: Option<&Rc<VmInner>>,
    coroutine: &Value,
) -> Result<Resumed, InterpretError> {
    check_values(owner, &[coroutine])?;
    let mut results = [0 as sys::Value; MAX_RESULTS];
    let mut count: libc::c_int = 0;
    let status = unsafe {
        sys::vm_resume(
            vm,
            coroutine.raw_ref(),
            results.as_mut_ptr(),
            MAX_RESULTS as libc::c_int,
            &mut count,
        )
    };
    let kept = (count.max(0) as usize).min(MAX_RESULTS);
    let values = || {
        results[..kept]
            .iter()
            .map(|raw| to_value(*raw, owner))
            .collect()
    };
    match status {
        sys::InterpretResult::Yield => Ok(Resumed::Yielded(values())),
        sys::InterpretResult::Ok => Ok(Resumed::Returned(values())),
        sys::InterpretResult::RuntimeError => Err(InterpretError::RuntimeError(unsafe {
            MgError::from_vm(vm)
        })),
        sys::InterpretResult::CompileError => Err(InterpretError::CompileError),
    }
}

unsafe extern "C" fn resolver_trampoline(
    vm: *mut sys::VM,
    importer: *const libc::c_char,
    path: *const libc::c_char,
    userdata: *mut libc::c_void,
) -> bool {
    let resolver = &mut *(userdata as *mut ResolverFn);
    let importer = text(importer);
    let path = text(path);
    match catch_unwind(AssertUnwindSafe(|| resolver(&importer, &path))) {
        Ok(Some((name, source))) => {
            let Ok(name) = CString::new(name) else {
                // Claiming the module without providing it fails the import
                // with a compile error instead of searching files.
                return true;
            };
            sys::vm_provide_module(vm, name.as_ptr(), source.as_ptr().cast(), source.len());
            true
        }
        Ok(None) => false,
        Err(_) => true,
    }
}

unsafe extern "C" fn hook_trampoline(
    vm: *mut sys::VM,
    info: *const sys::MgHookInfo,
    userdata: *mut libc::c_void,
) -> bool {
    let hook = &mut *(userdata as *mut HookFn);
    let info = &*info;
    let info = HookInfo {
        ticks: info.ticks,
        function: text(info.function),
        file: text(info.file),
        line: info.line,
        depth: info.depth,
    };
    let (kind, message) = match catch_unwind(AssertUnwindSafe(|| hook(&info))) {
        Ok(HookResult::Continue) => return true,
        Ok(HookResult::Stop { kind, message }) => (kind, message),
        Err(_) => (
            "HookError".to_string(),
            "The host's hook panicked.".to_string(),
        ),
    };
    let kind = CString::new(kind.replace('\0', "")).unwrap_or_default();
    let message = CString::new(message.replace('\0', "")).unwrap_or_default();
    sys::vm_raise_error(vm, kind.as_ptr(), message.as_ptr());
    false
}

impl Vm {
    /// Calls a Magnesium function, or a native function, with `args` and
    /// returns every value it returned, under the VM's deadline,
    /// cancellation and memory limit. A runtime error in the call is
    /// returned as `InterpretError::RuntimeError`.
    pub fn call(&mut self, callable: &Value, args: &[Value]) -> Result<Vec<Value>, InterpretError> {
        let owner = Rc::clone(&self.inner);
        call_on(self.raw_mut(), Some(&owner), callable, args)
    }

    /// Resumes a coroutine (made with `coroutine.create`) until it yields,
    /// returns or fails, so a host can drive it a step at a time.
    pub fn resume(&mut self, coroutine: &Value) -> Result<Resumed, InterpretError> {
        let owner = Rc::clone(&self.inner);
        resume_on(self.raw_mut(), Some(&owner), coroutine)
    }

    /// Loads a `.mgc` image from memory, with the same checks as
    /// `load_bytecode`. The error says why an image was rejected.
    pub fn load_bytecode_from_memory(&mut self, bytes: &[u8]) -> Result<FunctionHandle, MgError> {
        let raw = unsafe {
            sys::vm_load_bytecode_from_memory(self.raw_mut(), bytes.as_ptr().cast(), bytes.len())
        };
        if raw.is_null() {
            return Err(unsafe { MgError::from_vm(self.raw_mut()) });
        }
        Ok(FunctionHandle::from_loaded(Rc::clone(&self.inner), raw))
    }

    /// Asks `resolver` first for every import compiled from now on, in
    /// sandbox mode too. It gets the importing file's name and the import
    /// path, and returns the module's canonical name and source, or `None`
    /// to let the VM search files as usual. The canonical name is the
    /// module's key in the module cache; a scheme of its own, such as
    /// "plugin:tools/brush", keeps it apart from file paths.
    pub fn set_module_resolver<F>(&mut self, resolver: F)
    where
        F: FnMut(&str, &str) -> Option<(String, String)> + 'static,
    {
        let mut boxed: Box<ResolverFn> = Box::new(Box::new(resolver));
        let userdata = &mut *boxed as *mut ResolverFn as *mut libc::c_void;
        unsafe { sys::vm_set_module_resolver(self.raw_mut(), Some(resolver_trampoline), userdata) };
        *self.inner.resolver.borrow_mut() = Some(boxed);
    }

    pub fn clear_module_resolver(&mut self) {
        unsafe { sys::vm_set_module_resolver(self.raw_mut(), None, std::ptr::null_mut()) };
        *self.inner.resolver.borrow_mut() = None;
    }

    /// Drops a module from the cache, so the next import of it runs the
    /// module again. Returns false if it was not cached.
    pub fn forget_module(&mut self, canonical_name: &str) -> bool {
        match CString::new(canonical_name) {
            Ok(name) => unsafe { sys::vm_forget_module(self.raw_mut(), name.as_ptr()) },
            Err(_) => false,
        }
    }

    /// Drops every module from the cache. Returns false if none was cached.
    pub fn forget_all_modules(&mut self) -> bool {
        unsafe { sys::vm_forget_module(self.raw_mut(), std::ptr::null()) }
    }

    /// Calls `hook` every `interval` ticks (one tick per call and per loop
    /// iteration) with where the script is, at calls and loop iterations
    /// rather than on every line. Ticks depend only on the script and its
    /// input, so a tick budget stops a script at the same point on every
    /// machine. `HookResult::Stop` stops the script with that error.
    pub fn set_hook<F>(&mut self, interval: u32, hook: F)
    where
        F: FnMut(&HookInfo) -> HookResult + 'static,
    {
        let mut boxed: Box<HookFn> = Box::new(Box::new(hook));
        let userdata = &mut *boxed as *mut HookFn as *mut libc::c_void;
        unsafe { sys::vm_set_hook(self.raw_mut(), Some(hook_trampoline), interval, userdata) };
        *self.inner.hook.borrow_mut() = Some(boxed);
    }

    pub fn clear_hook(&mut self) {
        unsafe { sys::vm_set_hook(self.raw_mut(), None, 0, std::ptr::null_mut()) };
        *self.inner.hook.borrow_mut() = None;
    }

    /// The VM's tick count so far.
    pub fn ticks(&self) -> u64 {
        unsafe { sys::vm_ticks(self.inner.raw()) }
    }

    /// The most memory the VM has had allocated at once since it was created
    /// or the peak was last reset.
    pub fn peak_bytes_allocated(&self) -> usize {
        unsafe { sys::vm_peak_bytes_allocated(self.inner.raw()) }
    }

    pub fn reset_peak_bytes_allocated(&mut self) {
        unsafe { sys::vm_reset_peak_bytes_allocated(self.raw_mut()) }
    }
}

impl NativeContext<'_> {
    /// Calls a Magnesium function from inside this native function, while
    /// the script runs. On failure the error is returned and cleared from the
    /// VM, so the callback decides what happens next: return
    /// `ctx.error(...)` to hand the script a recoverable error, or panic to
    /// stop it.
    pub fn call(&mut self, callable: &Value, args: &[Value]) -> Result<Vec<Value>, InterpretError> {
        let vm = self.vm.raw_ptr();
        let result = call_on(vm, self.vm.owner.as_ref(), callable, args);
        if result.is_err() {
            unsafe { sys::vm_clear_error(vm) };
        }
        result
    }

    /// Resumes a coroutine from inside this native function. Errors are
    /// handled as in [`NativeContext::call`].
    pub fn resume(&mut self, coroutine: &Value) -> Result<Resumed, InterpretError> {
        let vm = self.vm.raw_ptr();
        let result = resume_on(vm, self.vm.owner.as_ref(), coroutine);
        if result.is_err() {
            unsafe { sys::vm_clear_error(vm) };
        }
        result
    }
}
