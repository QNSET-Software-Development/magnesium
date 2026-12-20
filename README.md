# Magnesium

![Magnesium Header](docs/src/assets/images/MagnesiumMainHeader.png)

> [!NOTE]
> As of version 1.2.0, Magnesium is maintained under QNSET Software Development. This repository is the canonical public repository for future development and releases.

Magnesium is an embeddable scripting language implemented from scratch in C11: lexer, recursive-descent parser, register-bytecode compiler, type checker, generational garbage collector, computed-goto VM, bytecode serializer with a static verifier, language server, VS Code extension, and safe bindings for Rust, C++, and C#. It has no runtime dependencies beyond libc, libm, libdl, and pthreads.

It is at **v1.3.1**, and ships with an exact-output regression suite that runs every `tests/test_*.mg` plus command-line edge cases, a native C API test, malformed-bytecode tests for the loader, and a strict 16-benchmark cross-language gate (Magnesium vs. Lua 5.4 and CPython).

The design goal is **predictable performance without a JIT**: aggressive static bytecode specialization, typed inline caches, a generational collector, and a verifier that makes loading untrusted `.mgc` files safe. Lua is the embedding reference point, but Magnesium keeps arrays, dicts, and structs as distinct types instead of one public table (an enum is a read-only dict of named numbers).

---

## Implementation

| Component | File | Description |
| --- | --- | --- |
| VM | `src/vm.c` | Computed-goto dispatch loop, 118 opcodes, 4 inline caches, standard library, native/FFI calls, threads, coroutines, runtime errors with places and traces |
| Compiler | `src/compiler.c` | AST to bytecode, register allocator, peephole fusion, leaf-function inliner, control-flow lowering, imports |
| Parser | `src/parser.c` | Recursive descent + Pratt precedence, sub-scan for interpolated strings, escape decoding, panic-mode recovery |
| Objects | `src/object.c` | Strings (with ropes), arrays, dicts, functions, value formatting, allocation |
| Header | `src/magnesium.h` | NaN-boxing, opcode encoding, object model, GC layout, public C API |
| LSP server | `src/lsp.c`, `src/lsp.h` | Hand-written LSP base protocol, no JSON library |
| Type checker | `src/typecheck.c` | Opt-in checker, type aliases, structural shapes, forward references |
| GC | `src/gc.c` | Generational tri-color mark-and-sweep, write barriers, memory limit |
| Serializer | `src/serialize.c` | `.mgc` format and bytecode validator |
| Lexer | `src/lexer.c` | Table-free scanner with hand-coded keyword trie; the diagnostics collector and printer |
| FFI glue | `src/mg_ffi_glue.c` | Helpers the Rust, C++ and C# bindings call |
| CLI | `src/main.c` | The `magnesium` command |
| Toolchain | `src/mt.c` | `mt` package manager: core, bindings, VS Code extension |

### Notable implementation details

- **General-purpose bytecode specialization.** The compiler lowers language-level arithmetic, collection, field, call, and control-flow operations into register bytecode using semantic and type information. The same lowering rules apply to every source file; the benchmark gate does not enable benchmark-only opcodes or runtime paths. Only the compiler combines instructions; the VM does not look for patterns while it runs.

- **Four direct-mapped inline caches, each with its own hash.** Globals (128 slots), struct fields (128), method dispatch (128), and dict keys (256). For example, the field IC hashes `(klass ^ name>>4) & mask` and the method IC `(klass>>3 ^ name>>5) & mask`. The dict cache serves `dict.require` and `?` lookups with a computed key (`d[key]?`); every other dict read, including `d["key"]?` with a constant key, `d[key]`, `d.key` and `d.key?`, uses a small cache stored in each dict, which holds the last two text keys. Every collection clears the four caches, so no entry can match a new object that reuses a freed object's memory.

- **NaN-boxing with integer values.** All values fit in 64 bits. Number literals and folded constants are doubles; range-loop counters with whole-number bounds, array loop indexes and some natives produce values tagged `TAG_INT`, and `+`, `-` and `*` on two of them give an int, so the int+int fast path skips floating-point work entirely. `int_or_number` promotes to double only on overflow: a chain of `int + int + int` stays int-register-resident until something overflows, then the chain degrades to float. No silent truncation, no heap traffic.

- **Bytecode verifier.** `validate_function` (`src/serialize.c`) walks every instruction and checks register spans, constant-table indices with type tags, jump-target bounds, arity limits, and multi-word instruction integrity. Jumps from instructions that do not check for interrupts (fused tests, `TESTJMP`, `TRUEJMP`, `TESTERRJMP`, `FORPREP_STEP`) must point forward, so no loop in a loaded file can run past its deadline or cancellation; a range loop's `FORLOOP` checks, and jumps back to the loop's body. A `.mgc` file whose opcode or auxiliary word is rewritten to an invalid instruction is rejected before any code executes. Size caps on every chunk prevent malformed files from requesting unbounded allocations.

- **Compile-time name resolution.** A bare name that was never declared is a *compile* error; `@global` references are resolved when the code runs. The compiler seeds its global table from builtins and the host-registered globals, and it tracks whether the program has shadowed `len`, `push`, `tostring`, etc. so the fast-path opcodes for those builtins can be safely disabled when the name has been redefined.

- **Errors that point at the code.** Every AST node keeps the span of source text its errors mark, and every instruction keeps a column and length next to its line, also in `.mgc` files. The parser, compiler and type checker report through one collector, so an error has a file, line, column and length, a message, a short label, a hint and, where it helps, a related place, such as where an unclosed bracket opened. Misspelled names get the closest name in scope. Runtime errors name the values involved and print a trace of `at function (file:line:column)` lines. The code that builds runtime errors lives in cold functions outside the dispatch loop, so it costs nothing until an error happens. Hosts read the same records through `vm_compile_error`.

- **Leaf-function inliner that reuses argument registers.** Top-level, non-method functions whose body is a single side-effect-free `return` with at most 8 parameters are inlined at calls from top-level code by binding their parameters directly to the caller's already-allocated argument registers: no `OP_CALL`, no frame setup, no `OP_MOVE`. When a later argument could run code that changes a variable passed earlier, such as a call, each argument is first copied to its own register, as a real call passes it.

- **Fixed limits instead of C stack overflows.** Code nests up to 200 levels, imports up to 200 files, coroutines resume each other up to 100 deep and calls up to 255. Going past one is an ordinary error that names the limit. Trees are freed and strings built with `+=` are read without recursion, so their length does not matter.

- **Type-directed struct field access in a dynamic language.** The compiler knows the struct type of `self` inside `fn Struct.method(self, ...)` and of locals initialized with a struct literal. Field reads and writes there compile to `OP_GETFIELD_IDX`/`OP_SETFIELD_IDX`, which read the field by slot. Each carries the field name as a guard word: the VM checks the guess against the struct and falls back to the named lookup on a mismatch, so a wrong guess can never produce a wrong result.

- **Generational GC with remembered sets and write barriers.** Young/old generations, tri-color mark-and-sweep, a `gc_write_barrier` inlined at exactly the mutating opcodes that can create old-to-young edges (an old object joins the remembered set once, so each store takes constant time), a 14-class slab allocator for small objects, and dedicated free-lists for closures and upvalues (the highest-churn objects). `protect_newborn_young` keeps objects allocated since the last collection alive through their first minor collection, which covers the classic hazard of an unrooted object held by C code while it allocates the next one. A per-VM memory limit makes the collector run before memory passes a host-set cap and stops the script with a `MemoryError` if that is not enough.

- **Coroutines via context save/restore, not `setjmp`/`longjmp`.** The dispatch loop does `coroutine.resume` and `coroutine.yield` itself: it puts the running stack, calls and open upvalues aside, goes on with the coroutine's, and changes back when the coroutine yields, returns or fails, without a second loop on the C stack. When a host resumes a coroutine (`vm_resume`), it runs in a loop of its own, and a yield comes back as an `InterpretResult` value. The caller's context is kept in a `SavedVMContext` (about 14 KB, on the heap and reused by later resumes). A suspended coroutine holds only the registers and calls it uses, under 1 KB for a small one.

- **`vm.spawn` for isolated VMs on native threads.** Each child gets its own GC, stack, globals, and modules. Every 1,024 calls and loop iterations, the dispatch loop checks an atomic cancel flag, a monotonic-clock deadline and the memory limit. `vm.spawn(path, timeout_ms)` gives a child its own deadline, and children inherit the parent's memory limit. The parent's `vm_tasks` list roots every task, so the parent collector cannot free a task still owned by a worker thread.

- **Per-call frame caching with `restrict` pointers.** The dispatch loop hoists `slots`, `ip`, `k` into `Value * restrict slots`, `Instruction * restrict ip`, `const Value * restrict k`. Combined with `__builtin_expect` annotations on the hot paths, the compiler keeps the interpreter state in registers across opcode handlers.

- **MSVC is not supported.** The dispatch loop relies on labels-as-values (computed `goto`), supported by GCC and Clang but not MSVC. A `switch`-based fallback exists in the source, but it is an unsupported work in progress and slower; the `Makefile` detects an unsupported Windows compiler early and points to a Clang-based toolchain. clang-cl, which has computed goto, builds the runtime for the MSVC target through the Rust build script and the C++ CMake build.

---

## A small example

```magnesium
// hello.mg
let name = input("Name: ")
print(_"Hello, {name}!")
```

```bash
./magnesium hello.mg
```

A larger tour lives in [`examples/showcase.mg`](examples/showcase.mg). The full language walk is [`docs/src/getting-started/quick-start.md`](docs/src/getting-started/quick-start.md).

### Embedding example

```magnesium
!strict

// Host-provided symbols are declared, not defined. The declaration goes to
// the checker and LSP; the host still has to register the runtime value.
extern fn read_score(player: string): number
extern const MAX_SCORE: number

// Multi-return errors, with `?` propagation for fallible lookups.
fn get_score(scores, name)
    return scores[name]?
end

let scores = &< Ada = 10 >
let value, err = get_score(scores, "Grace")
if err then print(err) end
```

---

## Build

Requires `git`, `make`, and a C compiler: `gcc` or `clang` on Linux/macOS, **LLVM-MinGW (clang)** on Windows (MSVC is not supported; the dispatch loop uses labels-as-values).

```bash
git clone https://github.com/QNSET-Software-Development/magnesium.git
cd magnesium
make                       # builds ./magnesium and ./mt in the repository root
./magnesium --version
```

One-line installers also exist for Linux/macOS and Windows PowerShell. See [`docs/src/getting-started/installation.md`](docs/src/getting-started/installation.md). `make install PREFIX=...` lays down the interpreter, `mt`, the shared library (`libmagnesium.{so,dylib,dll}`), the C header (`magnesium.h`), and a pkg-config file (`lib/pkgconfig/magnesium.pc`).

### The `mt` toolchain manager

```bash
mt install              # core runtime + shared library + headers + VS Code extension
mt install rust         # Rust bindings (magnesium-sys + safe magnesium crate)
mt install cpp          # C++17 header-only bindings
mt install csharp       # .NET 8 bindings via P/Invoke
mt install extension    # VS Code extension only
mt list                 # show installed components
```

Default prefix is `~/.magnesium/`; override with `MAGNESIUM_PREFIX` or `mt --prefix=<path> install`.

---

## Embedding from a host language

The C API is the low-level boundary:

```c
typedef Value (*NativeFn)(VM *vm, int arg_count, Value *args);
void vm_register_native(
    VM *vm, const char *name, NativeFn function, int arity,
    void *userdata, void (*userdata_finalizer)(void *)
);
```

Three layers above it: native functions (registered by the host), native handles (for host-owned resources like file handles, scene nodes, or ECS handles, with optional finalizers), and raw numeric FFI for narrow C function-pointer calls. A native function that returns an error value fails like a Magnesium function returning `null, err`.

For scripts the host does not trust, each VM has a **deadline** (`vm_set_deadline`), **cancellation** from any thread (`vm_request_cancel`, with thread-safe cancel handles in the bindings), a **memory limit** (`vm_set_memory_limit`), and a **sandbox** (`vm_set_sandbox`) that refuses file access, environment variables, `vm.spawn`, C header imports and imports outside the host's module paths. `mg_set_fatal_error_handler` lets the host log before the process exits on a genuine out-of-memory condition. All of these are exposed in the three bindings.

A host can also drive scripts directly: call a script function and get all its results (`vm_call`, also from inside a native callback), resume a coroutine a step at a time (`vm_resume`), supply modules itself, for example from a package in memory (`vm_set_module_resolver`, with `vm_forget_module` for reloading), load bytecode from memory, and count a script's work in ticks, one per call and loop iteration, with a hook every N ticks (`vm_set_hook`). Ticks depend only on the script, its input and the runtime version, so a tick budget stops a script at the same point on every machine. After a failed compile, `vm_compile_error_count` and `vm_compile_error` give each error as a record with its file, line, column and length, message, label, hint and related place, and `vm_last_error_column` and `vm_last_error_hint` add the column and hint of the last error, compile or runtime. These are in the three bindings too.

**Rust**: `magnesium-sys` mirrors the C types as `#[repr(C)]` (the `VM` itself stays opaque) and provides three build modes via `build.rs`: vendored (default; compiles the C source in-tree via the `cc` crate), `system` (pkg-config), and `MAGNESIUM_REPO_ROOT` (developer mode). Layout probe tests check the size of every mirrored struct and the values of every mirrored enum against the C compiler's. The safe `magnesium` crate wraps it: `Vm` holds an `Rc<VmInner>` and is `!Send + !Sync` by construction; host failures surface as `HostError` variants; native-handle data and methods are freed by `native_data_finalizer<T>`/`method_finalizer<T>`, and a panicking native closure becomes a runtime error instead of unwinding into C. The tests cover the safe API, raw FFI, and most of the `.mg` tests, run through the interpreter binary.

> **Note (Windows):** The Rust crates build cleanly with LLVM-MinGW on `x86_64-pc-windows-gnu`. Linking tests and examples needs `libgcc.a` and `libgcc_eh.a`, which the `windows-gnu` target spec asks for and LLVM-MinGW does not ship. Without installing GCC, copy LLVM-MinGW's `lib/clang/<version>/lib/windows/libclang_rt.builtins-x86_64.a` to `libgcc.a` and its `x86_64-w64-mingw32/lib/libunwind.a` to `libgcc_eh.a` in a folder, and set `RUSTFLAGS="-L native=<that folder>"`. For `x86_64-pc-windows-msvc`, build with clang-cl (`CC_x86_64_pc_windows_msvc=clang-cl`, from an environment with the Visual Studio build tools); MSVC's own `cl.exe` is rejected. On Linux and macOS, `cargo build` and `cargo test` work out of the box.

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

**C++**: Header-only (`#include <mg/magnesium.hpp>`), C++17, built with CMake. `mg::Value` is `static_assert(sizeof(Value) == sizeof(uint64_t))`-checked. `mg::Vm` supports move semantics; native functions register via `std::function`-backed trampolines, and a thrown exception becomes a runtime error; native methods are template-parameterized by the host type so `set_native_handle_method_fn<Entity>` reuses a single `MethodClosure<T>` specialization.

**C#**: .NET 8, P/Invoke, `AllowUnsafeBlocks`. `Value` is a `readonly struct` over a `ulong`. Native delegates are retained for the VM lifetime, managed exceptions are contained at the reverse P/Invoke boundary, and `GcRoot` keeps host-held values alive across VM collections. `~Vm()` is the safety net for unmanaged lifetime.

Full embedding reference: [`docs/src/reference/embedding.md`](docs/src/reference/embedding.md).

---

## Tooling

> **Note:** The language server and VS Code extension are a work in progress and may have issues. They are usable but not yet at feature parity with the core language.

**Language server** (`src/lsp.c`) is built into the interpreter itself: `magnesium --lsp` boots an LSP server over stdio. It implements 14 methods (initialize, didOpen/didChange/didClose, completion, hover, signatureHelp, documentSymbol, definition, rename, formatting, semanticTokens/full, shutdown, exit) with **no JSON library**. Base protocol framing is hand-written. Completion returns Markdown docs from hand-curated `LspItem` tables covering keywords, builtins, types, and every stdlib module.

Diagnostics compile the open document in a fresh VM under its file path (so relative imports resolve as they do at run time) and send the compiler's structured errors: each underlines the exact text, carries its hint, and links a related place, such as where an unclosed bracket opened. `didChange` republishes on every keystroke. Semantic tokens come from the lexer and mark names only (functions, methods, structs, enums and their members, parameters, variables, properties and modules) with the standard token types and modifiers, so every color theme colors them; keywords, strings, numbers and comments are left to the grammar. The native C API test drives the server in-process through `mg_lsp_handle_message`.

**VS Code extension** (`lsp/magnesium-vscode/`) is a thin `vscode-languageclient` wrapper. It ships a TextMate grammar with standard scopes, covering interpolated strings, escapes, every number form, `&<...>` dict literals, `@globals`, struct/enum declarations, method declarations, range `step`, and the `?` fallible-lookup operator; an optional Magnesium Dark theme; auto-indent rules that recognize the language's `end`-terminated blocks; and a status-bar item that shows whether the file compiles, gives the error count in its tooltip, and restarts the server when clicked after it stopped. Semantic highlighting is on for Magnesium files, so highlighting works in light and dark themes alike. `magnesium.executablePath` can only be set in user settings, and the extension does not run in untrusted folders.

---

## Testing and benchmarks

```bash
make test                # native C API test, every .mg test + CLI cases, malformed-bytecode tests
make test-native-api     # only the native C API test, which includes the language server's tests
make test-bytecode       # only the malformed-bytecode tests
make test-verbose        # only the .mg tests and CLI cases, with a diff for each failure
make test-ubsan          # full suite under UBSan with halt_on_error=1
make test-asan           # targeted ASan/leak smoke test
make test-asan-full      # full suite under ASan + leak detection + UBSan
make bench               # strict 16-benchmark Magnesium / Lua 5.4 / CPython gate
```

The **test harness** (`scripts/run_tests.sh`, and `scripts/run_tests.ps1` on Windows) runs every `tests/test_*.mg`, captures combined stdout+stderr, strips CRLF for cross-platform stability, and asserts exact-output match against `tests/expected/<name>.expected`. Negative tests fail at compile time or at run time; the assertion is on error *text*, so deterministic error messages are part of the spec. Command-line cases cover an embedded NUL byte, `--timeout` and `--memory-limit`.

The **malformed-bytecode tests** (`scripts/run_bytecode_tests.sh` / `.ps1`) compile two valid `.mgc` files, check that both load and run, then damage one field at a time: bad magic, trailing bytes, truncation, a zero register count, a register count of 257, an invalid opcode, an invalid register, an invalid value tag, an invalid constant index, an invalid jump target, an invalid loop jump target, an `ITER_NEXT` without its exit jump, an `ITER_NEXT` with an invalid variable count, a fused `?` update without the error test that follows it, one whose error test skips the wrong number of instructions, a `TESTJMP` that points backward, and a fused test whose jump points backward. The loader must reject each variant with `error: Cannot load` before executing any code.

The **benchmark suite** covers both source and bytecode modes across Magnesium, Lua 5.4, and CPython 3. It first checks equivalent output, stages the runtime and sources on the native temporary filesystem, performs one warmup, and measures five runs. The release gate compares medians and exits nonzero unless Magnesium is strictly faster than both reference runtimes for every benchmark in both modes. Sixteen benchmarks: `fib35`, `binary_trees` (depth-18 GC pressure), `sieve` (1M-element array), `mandelbrot` (400x400), `dict_bench` (250k insert/lookup), `call_loop` (10M function calls), `closure_loop` (5M upvalue mutations), `object_fields` (1M struct-field dispatches), `gc_alloc` (50kx50 arrays), `fallible_lookup` (3M `?` operator), `native_len` (5M native calls), `coroutine_switch` (200k resume/yield), and four more. `Dockerfile.bench` provides a clean Ubuntu 24.04 environment with Lua 5.4, CPython, and the low-overhead timeout dependency.

### How the benchmarks are kept fair

- Each benchmark does the same work in all three languages, and each version is written the way that language is normally written: `local function` and counting from 1 in Lua, loops inside a function in CPython.
- The times include starting the program: about 55 ms for Magnesium and Lua and 95 ms for CPython on Windows, and about 11 and 22 ms on Linux. This hides part of the lead over Lua and adds to the lead over CPython. Timed without it, Magnesium is still faster in all 16 benchmarks, the closest at 1.05 to 1.1x (`coroutine_switch` against CPython on Linux).
- When a benchmark changes, the changelog gives the reason and the results of the old and the new version with the same build.
- Speed changes are also measured with programs that are not benchmarks, so that they do not only help the benchmarks.
- Comparisons that Magnesium loses are reported in the changelog too.

Version 1.3.1 changed the benchmarks, because several favored Magnesium:

| Benchmark | Change | Reason |
| --- | --- | --- |
| `call_loop` | The function has a variable of its own | Magnesium inlined it, so no calls were made |
| `fib35`, `binary_trees`, `sieve`, `mandelbrot` | Lua uses `local function` | Calling a global function is slower in Lua |
| 12 CPython versions | The loop runs inside a function | Global variables are slower in CPython |
| `dict_bench` | Keys start at 1,000,000 | Smaller numbers fit Magnesium's cache of number texts |
| `array_loop`, `gc_alloc` | Lua counts from 1 | Counting from 0 cost Lua an extra addition |
| `binary_trees` | CPython uses `__slots__` | `object_fields` already did |
| `string_concat` | The text is read at the end | Magnesium joins the pieces only when they are read |

Most leads became smaller. With these benchmarks and the launch time included, 1.3.1 is on average 1.6 times as fast as Lua 5.4 and 2.9 times as fast as CPython 3.12 on Windows, and 1.7 and 2.9 times as fast as Lua 5.4 and CPython 3.14 on Linux. It wins all 64 comparisons on both, the closest at 1.10x (`mandelbrot` from bytecode against Lua on Windows). The [changelog](docs/src/CHANGELOG.md) has every result, and the ones before and after the benchmarks changed.

---

## Repository layout

| Path | Contents |
| --- | --- |
| `src/` | Interpreter, compiler, VM, GC, lexer, parser, type checker, serializer, LSP server, FFI glue, `mt`. |
| `bindings/rust/` | `magnesium-sys` (raw `repr(C)` mirror) + `magnesium` (safe wrapper). |
| `bindings/cpp/` | Header-only C++17 wrapper; CMake-built `magnesium-sys` static lib. |
| `bindings/csharp/` | .NET 8 P/Invoke bindings with hand-rolled marshalling. |
| `lsp/magnesium-vscode/` | VS Code extension: TextMate grammar, dark theme, language client. |
| `docs/` | mdBook source for *The Magnesium Book*. |
| `examples/` | Sample `.mg` programs including a full feature showcase. |
| `tests/` + `tests/expected/` | End-to-end `.mg` tests with exact expected outputs, fixtures, and the native C API test (`test_runtime_api.c`). |
| `benchmark/` | 16 cross-language benchmarks. |
| `scripts/` | `run_tests.sh` / `.ps1`, `run_bytecode_tests.sh` / `.ps1`, `run_bench.sh` / `.ps1`, `serve_docs.sh` / `.ps1`. |
| `Makefile`, `install.sh`, `install.ps1` | Build, installers. |
| `Dockerfile.bench` | Clean-room benchmark environment. |

---

## Status

Magnesium is at v1.3.1 and actively maintained. The docs describe the current implementation unless a section explicitly states it is a design note. See [`docs/src/CHANGELOG.md`](docs/src/CHANGELOG.md) for release notes.

## Contributors

- **Ismail Kuzey Pulat** - Developed and mapped out the entire codebase from scratch.
- thekingofdespair - Created the mascot Flow.
- regretted - Testing the language.
- The authors of the various research papers and institutions whose work on VM and interpreter performance informed Magnesium's design.

## License

MIT. See [`LICENSE`](LICENSE). Copyright (c) 2026 Ismail Kuzey Pulat.
