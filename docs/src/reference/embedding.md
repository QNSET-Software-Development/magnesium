# Embedding and FFI

Magnesium is designed to be embedded by a host application. The recommended integration path is:

1. The host creates and owns the VM.
2. The host registers native functions, native handles, and global constants.
3. Script files declare those host-provided names with `extern` when they want static diagnostics and LSP support.
4. Runtime behavior still comes from the host registration. `extern` does not emit bytecode and does not create a value by itself.

This keeps script code dynamic by default while allowing production hosts to document their API surface precisely.

## Script Declarations

Use `extern` to tell the checker and LSP about host-provided symbols:

```mg
!strict

extern fn read_score(player: string): number
extern fn save_score(player: string, score: number): null
extern const MAX_SCORE: number

let score: number = read_score("Ada")
save_score("Ada", score)
```

Rules:

- `extern fn` declares a callable symbol and its parameter/return types.
- `extern const` declares a read-only host-provided value.
- `extern` declarations are accepted in every mode.
- `!strict` reports type errors against extern signatures.
- `!nocheck` suppresses type diagnostics even when the host or LSP requests checking.
- The host must still register or provide the symbol before runtime use.

## C Host API

The C API is the low-level embedding boundary. It is intentionally explicit and should be treated as unsafe by host code.

When a native C or C++ host links `libmagnesium.dll`, define
`MG_USE_SHARED` before including `magnesium.h`. The library build defines
`MG_BUILD_SHARED` itself so `MG_API` exports the supported embedding ABI.
Neither definition is needed for static builds or on Unix-like platforms.

### Running Scripts

```c
VM *vm = vm_new();
InterpretResult result = vm_interpret_named(vm, source, "game.mg");
if (result == INTERPRET_COMPILE_ERROR) {
    /* the compiler printed its diagnostics */
} else if (result == INTERPRET_RUNTIME_ERROR) {
    fprintf(stderr, "%s: %s\n", vm_last_error_kind(vm), vm_last_error(vm));
}
vm_delete(vm);
```

The name passed to `vm_interpret_named` appears in errors and traces, and relative imports in the script are found next to it. `vm_compile_named` and `vm_run_function` split compiling from running, and `vm_save_bytecode` and `vm_load_bytecode` write and read `.mgc` files.

After a runtime error, these describe it: `vm_last_error` (the message), `vm_last_error_kind` (such as `RuntimeError`, `DeadlineError` or `MemoryError`), `vm_last_error_trace`, `vm_last_error_file`, `vm_last_error_line` and `vm_last_error_function`. Each run clears the previous error; `vm_clear_error` clears it by hand. Runtime errors are also printed to stderr unless the host sets `vm->suppress_error_output`.

Scripts read and print numbers with `.` as the decimal separator even when the host has switched the C locale (for example with `setlocale(LC_ALL, "")` for a user whose locale writes `3,14`): number literals, `print`, `tostring` and `tonumber` do not depend on it.

### Native Functions

Native functions use this shape:

```c
typedef Value (*NativeFn)(VM *vm, int arg_count, Value *args);
```

Register a native function with:

```c
void vm_register_native(
    VM *vm,
    const char *name,
    NativeFn function,
    int arity,
    void *userdata,
    void (*userdata_finalizer)(void *)
);
```

Pass `NULL, NULL` when the callback has no userdata. Native functions receive
raw VM values. They are responsible for checking argument count and value kinds
before reading arguments. The `args` array remains stable and GC-rooted for the
duration of the callback, including across `vm_push()` calls and collections.
Do not retain the pointer or its unrooted object values after the callback
returns; use `vm_root_value()` for values the host must keep.

A native function can fail in two ways:

- **Recoverable:** return an error value made with `mg_error_value(vm, kind, message, hint)` (the hint may be `NULL`). The script sees the call fail like a Magnesium function returning `null, err`: one binding gets `null`, two get `null` and the error, and `?` and `try` work as usual. The error records the script's file, line and function, like the built-ins' errors. (`new_error` builds one from `ObjString` values, rooted by the caller.)
- **Stop the script:** call `vm_runtime_error(vm, "...")` and return `NULL_VAL`. The script stops with a runtime error.

```c
static Value host_load(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1 || !IS_STRING(args[0])) {
        vm_runtime_error(vm, "load expected a file name.");
        return NULL_VAL;
    }
    return mg_error_value(vm, "NotFound", "No such level", "Check the level name.");
}
```

The bindings return the same kind of error from a native callback with `ctx.error(kind, message, hint)`: the hint is an `Option<&str>` in Rust and an optional argument in C++ and C# (`ctx.Error`). A panic or exception in the callback stops the script instead.

Native handles attach host-owned data to script-visible values:

```c
ObjNativeHandle *vm_new_native_handle(
    VM *vm,
    const char *type_name,
    void *data,
    NativeHandleFinalizer finalizer
);

bool vm_native_handle_set_method(
    VM *vm,
    ObjNativeHandle *handle,
    const char *name,
    NativeFn function,
    int arity,
    void *userdata,
    void (*userdata_finalizer)(void *)
);
```

Use native handles for engine objects, resources, file handles, scene nodes, sockets, ECS handles, or any value whose lifetime is owned by the host. A method receives the handle as its first argument.

Raw numeric FFI exists for simple C function pointers:

```c
ObjFFI *vm_register_ffi(VM *vm, const char *name, void *c_func, int arity);
```

This is a narrow path for numeric C calls. Prefer registered native functions when you need validation, multiple value kinds, handles, structured errors, or stable host behavior.

## Limits for Untrusted Scripts

A script can loop forever, allocate until the machine runs out of memory, or read files. A host that runs scripts it does not control combines a deadline, a memory limit and the sandbox, and gives the script its modules through module paths:

```c
VM *vm = vm_new();
vm_set_sandbox(vm, true);
vm_add_module_path(vm, "mods/shared");
vm_set_memory_limit(vm, (size_t)64 * 1024 * 1024);
vm_set_deadline(vm, 2000);
InterpretResult result = vm_interpret_named(vm, source, "mods/user/main.mg");
```

| Setting | C API | Rust | C++ | C# |
| --- | --- | --- | --- | --- |
| Deadline | `vm_set_deadline`, `vm_clear_deadline` | `set_deadline`, `clear_deadline` | `set_deadline`, `clear_deadline` | `SetDeadline`, `ClearDeadline` |
| Cancellation | `vm_request_cancel`, `vm_clear_cancel`, `vm_cancel_requested` | `cancel_handle`, `request_cancel`, `clear_cancel`, `cancel_requested` | `cancel_handle`, `request_cancel`, `clear_cancel`, `cancel_requested` | `GetCancelHandle`, `RequestCancel`, `ClearCancel`, `CancelRequested` |
| Memory limit | `vm_set_memory_limit`, `vm_clear_memory_limit` | `set_memory_limit`, `clear_memory_limit` | `set_memory_limit`, `clear_memory_limit` | `SetMemoryLimit`, `ClearMemoryLimit` |
| Sandbox | `vm_set_sandbox`, `vm_is_sandboxed` | `set_sandbox`, `is_sandboxed` | `set_sandbox`, `is_sandboxed` | `Sandboxed` property |
| Module paths | `vm_add_module_path`, `vm_clear_module_paths` | `add_module_path`, `clear_module_paths` | `add_module_path`, `clear_module_paths` | `AddModulePath`, `ClearModulePaths` |

### Deadlines

`vm_set_deadline(vm, ms)` stops any run that is still going `ms` milliseconds from now with a `DeadlineError`. The VM checks the clock every 1,024 calls and loop iterations, and while a script waits in `vm.join` (the child it waits for is cancelled), so a deadline cannot interrupt a single long native call, such as a blocking read. An expired deadline stops every later run until `vm_clear_deadline` removes it. From the command line, `magnesium --timeout <ms> script.mg` does the same.

Scripts can give a `vm.spawn` child its own deadline with `vm.spawn(path, timeout_ms)`.

### Cancellation

A host can stop a running script at any moment, for example from a Stop button on another thread, with `vm_request_cancel(vm)`. The script stops with a `CancelledError` at the same checks a deadline uses, and its `vm.spawn` children are cancelled too. Like an expired deadline, the request stays: later runs stop at their first check until `vm_clear_cancel(vm)` clears it, and `vm_cancel_requested(vm)` tells whether one is pending. `vm_request_cancel` is the one call that is safe from another thread; the VM must still exist when it is made.

The bindings give that other thread a cancel handle that does nothing once the VM is gone:

```rust
let handle = vm.cancel_handle(); // Send + Sync, and Clone
std::thread::spawn(move || {
    std::thread::sleep(std::time::Duration::from_secs(2));
    handle.cancel(); // false once the Vm is dropped
});
```

In C++ `vm.cancel_handle()` returns an `mg::CancelHandle`, and in C# `vm.GetCancelHandle()` returns a `CancelHandle`, each with the same `cancel()` / `Cancel()`.

### Memory Limit

`vm_set_memory_limit(vm, bytes)` caps the memory the VM tracks for script values: objects, strings, arrays, dicts and stacks. When the next allocation would pass the limit, the VM first collects garbage; if that is not enough, the script stops with a `MemoryError` runtime error. Garbage never counts against the limit, so a script can allocate many times the limit in temporary values. `0` or `vm_clear_memory_limit` removes the limit. From the command line, use `magnesium --memory-limit <MB> script.mg`.

Keep these in mind when choosing a limit:

- The check runs as memory grows, so a single allocation can pass the limit before the script stops. Growth whose size the script chooses (`string.repeat`, `string.replace`, `array.extend`, assigning far past the end of an array, doubling a string) is checked before it happens. An array that grows one item at a time is caught within 1,024 calls or loop iterations.
- Allocator overhead and the VM's own tables are not counted, so the process uses somewhat more than the limit.
- Each `vm.spawn` child gets the same limit for its own memory.
- A coroutine that passes the limit fails with the `MemoryError`; the script can recover if that memory is then freed.

### Sandbox

`vm_set_sandbox(vm, true)` runs scripts the host does not trust. In a sandboxed VM:

- the `fs` module, the `io` file functions, `os.getenv`, `process.getenv`, `process.cwd`, `vm.spawn` and `__ffi_bind` return a `PermissionError` instead of running;
- C header imports are a compile error;
- imports are found only in the host's module paths, and an import path may not be absolute or contain `..`.

Printing, reading stdin, clocks, `process.platform`, coroutines and `task.run` stay available. The sandbox does not limit time or memory, so pair it with a deadline and a memory limit.

### Module Paths

An import is found by trying, in order:

1. the importing file's directory (for the main script, the directory in the name given to `vm_interpret_named`);
2. each directory added with `vm_add_module_path`, in the order added;
3. the working directory.

In each place the path is tried as written, then with `.mg` added. An absolute path is used as is. `vm.spawn(path)` finds its script the same way, starting from the calling script's directory. In a sandbox only step 2 applies.

## Fatal Errors

Some failures end the process instead of a script: the system running out of memory, or a broken internal invariant. A VM's own memory limit is not one of them; it only stops the script.

Before exiting, the runtime calls a handler the host sets with `mg_set_fatal_error_handler`:

```c
static void on_fatal(const char *message) {
    write_crash_log(message);
}

mg_set_fatal_error_handler(on_fatal);
```

The handler runs on whichever thread hit the error. It may log, save state or end the process itself. When it returns, the runtime prints the message to stderr and exits with status 1. Jumping out of the handler with `longjmp` or an exception leaves the runtime's state unknown, so no VM may be used afterwards. Pass `NULL` to remove the handler. The bindings expose it as `magnesium::set_fatal_error_handler` (Rust), `mg::set_fatal_error_handler` (C++) and `Vm.SetFatalErrorHandler` (C#).

## Rust Bindings

The Rust bindings are split into two crates:

- `magnesium-sys`: raw `repr(C)` bindings to the C API.
- `magnesium`: safer wrappers for VM lifecycle, interpretation, compilation, globals, native functions, numeric FFI, native handles, arrays, dicts, strings, errors, and static checking.

Use the safe wrapper by default:

```rust
use magnesium::Vm;

let mut vm = Vm::new();
vm.try_set_global_number("MAX_SCORE", 100.0)?;
vm.try_interpret_named(r#"
!strict
extern const MAX_SCORE: number
print(MAX_SCORE)
"#, "game.mg")?;
```

The safe wrapper exposes checked operations for common host values:

```rust
vm.try_set_global_number("MAX_SCORE", 100.0)?;
vm.try_set_global_bool("debug", true)?;
vm.try_set_global_string("title", "Magnesium")?;
let arr = vm.new_array_value()?;
let dict = vm.new_dict_value()?;
```

Static checking can be run directly by the host:

```rust
let ok = vm.try_type_check(source, true)?;
```

Use the safe closure API for native functions:

```rust
use magnesium::Value;

vm.register_native_fn("host_add", 2, |ctx| {
    Value::auto_val(ctx.expect_numeric(0) + ctx.expect_numeric(1))
})?;
```

A closure that panics, for example when an `expect_*` helper gets the wrong kind of value, stops the script with a runtime error ("Rust native callback panicked"); the panic never crosses into C.

The raw `try_register_native` and `register_native` methods are `unsafe`: the caller must provide a callback with the exact C ABI and uphold the raw value and lifetime contracts.

Use numeric FFI only for simple numeric functions:

```rust
extern "C" fn square(x: f64) -> f64 {
    x * x
}

vm.register_ffi1("square", square)?;
```

`register_ffi_raw_unchecked` is unsafe because Rust cannot verify the function pointer ABI, arity, or value contract.

## C++ Bindings

The C++ bindings are header-only and require C++17. They live at `bindings/cpp/` and build with CMake.

Structure:

- `magnesium-sys/`: compiles the C sources into a static library target named `magnesium-sys`.
- `magnesium/include/mg/`: header-only wrapper with `mg::Value`, `mg::Vm`, `mg::NativeContext`, collection types, and error types.

Use the wrapper:

```cpp
#include <mg/magnesium.hpp>

int main() {
    mg::Vm vm;
    vm.set_global_number("MAX_SCORE", 100.0);
    auto result = vm.interpret(R"mg(
!strict
extern const MAX_SCORE: number
print(MAX_SCORE)
)mg");
    if (result.is_err()) {
        std::cerr << result.error().to_string() << "\n";
        return 1;
    }
}
```

`mg::Value` is a NaN-boxed value class. Construct values with `mg::Value::null()`, `mg::Value::bool_val()`, `mg::Value::int_val()`, `mg::Value::number_val()`, `mg::Value::obj_val()`, and `mg::Value::auto_val()`.

Register native functions with closures:

```cpp
vm.register_native_fn("double", 1, [](mg::NativeContext& ctx) {
    return mg::Value::auto_val(ctx.expect_numeric(0) * 2.0);
});
```

A closure that throws stops the script with a runtime error ("native callback failed: ...").

Native handles wrap host-owned data:

```cpp
struct Entity { double x, y; };
auto handle = vm.new_native_handle_t<Entity>(
    "Entity", std::make_unique<Entity>(Entity{10.0, 20.0}));
vm.set_native_handle_method_fn<Entity>(
    handle, "Entity", "get_x", 1,
    [](Entity& entity, mg::NativeContext&) {
        return mg::Value::number_val(entity.x);
    });
```

Keep host-held object values alive across collections with `mg::GcRoot`:

```cpp
auto array = vm.new_array_value();
mg::GcRoot root(vm, array);
mg::gc_collect(vm);
assert(root.get().is_array());
```

Roots follow their VM through move construction or move assignment. If a root
outlives the VM, it becomes inert: `get()` returns null, `set()` returns false,
and destruction never calls into the released VM.

CMake integration:

```cmake
add_subdirectory("/path/to/magnesium/bindings/cpp" magnesium-bindings)
target_link_libraries(your_target PRIVATE magnesium)
```

## C# Bindings

The C# bindings target .NET 8 and use P/Invoke to call `libmagnesium`. They live at `bindings/csharp/`.

Structure:

- `Magnesium/`: the binding library (`Magnesium.csproj`).
- `Magnesium.Tests/`: integration tests.

Use the wrapper:

```csharp
using Magnesium;

using var vm = new Vm();
vm.SetGlobalNumber("MAX_SCORE", 100.0);
var result = vm.Interpret(@"
!strict
extern const MAX_SCORE: number
print(MAX_SCORE)
");
if (result.IsErr) {
    Console.WriteLine(result.Error.Message);
    return;
}
```

`Magnesium.Value` is a readonly struct with NaN-boxed representation. Construct with `Value.Null`, `Value.BoolVal()`, `Value.IntVal()`, `Value.NumberVal()`, `Value.ObjVal()`, `Value.AutoVal()`.

Register native functions:

```csharp
vm.RegisterNativeFn("double", 1, ctx => Value.AutoVal(ctx.ExpectNumeric(0) * 2.0));
```

A callback that throws stops the script with a runtime error carrying the exception's message.

Native handles use `GCHandle` to retain managed objects until the VM releases the handle:

```csharp
var obj = new CounterObj { Value = 42 };
var handle = vm.NewNativeHandle<CounterObj>("Counter", obj);
```

Project reference:

```bash
dotnet add reference /path/to/bindings/csharp/Magnesium/Magnesium.csproj
```

Ensure the directory containing `libmagnesium.so` (or `.dll` on Windows) is on your `LD_LIBRARY_PATH` (or `PATH` on Windows).

## Header Imports

`import "mathlib.h"` reads a C header and binds each prototype of the form `double name(double)` or `double name(double, double)` to a function of that name the process can already reach: any symbol `dlsym` finds on Linux and macOS, and on Windows the host executable's exports and the C runtime. It does not load other libraries, and other prototypes are skipped. A name it cannot find is a runtime error when the import runs. The import gives a dict of the bound functions:

```mg
import "c_math.h" as cmath
print(cmath.pow(2, 10))
```

where `c_math.h` contains:

```c
double pow(double x, double y);
double sqrt(double x);
```

Header imports are an experimental integration surface, not the preferred production embedding path. Production hosts should register APIs explicitly and pair them with `extern` declarations for tooling. A sandboxed VM refuses header imports.

## Runtime And Type Boundaries

Types are optional and tooling-facing. They do not change runtime semantics.

That means this:

```mg
let score = read_score("Ada")
```

and this:

```mg
let score: number = read_score("Ada")
```

must run the same way once compiled. In strict mode, the second form gives the checker more information. In dynamic mode, the annotation is accepted and ignored by default.

## Recommended Host API Style

Use small, explicit host APIs:

```mg
extern fn entity_position(id: number): &< x: number, y: number >
extern fn set_entity_position(id: number, x: number, y: number): null
extern fn log(message: string): null
```

Prefer data values over object-heavy host surfaces:

- arrays for ordered homogeneous or mixed sequences
- dicts for dynamic string-keyed data
- structs for Magnesium-owned fixed records
- native handles for host-owned resources

Do not expose a public `table` abstraction. The VM may use hash tables internally, but scripts should see arrays, dicts, structs, functions, errors, and native handles.
