# Changelog

## v1.2.0 - 2026-10-02

1.2.0 prepares Magnesium for production use. It fixes the problems found in a review of the implementation, the documentation and the tools, and it adds host controls for running untrusted scripts: deadlines, cancellation, a memory limit and a sandbox. Bytecode files from 1.1.x must be rebuilt, and native code that uses the VM's struct layouts must be recompiled.

### Compatibility

For scripts:

- String escapes are decoded: `\n`, `\t`, `\r`, `\0`, `\\` and `\"` in every string, plus `\{` and `\}` inside `_"..."` strings. Inside a string, a backslash at the end of a line joins the next line. An unknown escape is a compile error, and so is a backslash in an import path (use `/`). In 1.1.x strings kept their backslashes as written, so `"a\nb"` was four characters long.
- `expr<key>` is a dict lookup only when the key is one operand followed by `>`. An operand is a name, string, number, `true`, `false`, `null` or `@global`, optionally followed by `.field`, `[index]`, `(arguments)` or a nested `<key>`, or any expression in parentheses. Otherwise `<` is less-than. This fixes scripts where a comparison earlier in the file made a later lookup fail to compile. Lookups with a single-operand key mean what they did. A key expression without parentheses, such as `d<"a" + b>`, is a compile error that suggests `d<("a" + b)>`, and a mixed chain such as `a < b > c` is a compile error that suggests `a < b and b > c`.
- A built-in or host function that fails gives a single binding `null`, as a failing script function does. Two bindings get `null, err`, and `?` and `try` work as before. `Err` and `Error` still return the error they build. In 1.1.x a single binding got the error value, which is truthy, so `if ok then` treated a failure as success. A polling loop such as `if vm.try_join(h) then break end` now keeps waiting when the child fails: write `let done, err = vm.try_join(h)` and stop on `done or err`.
- Enums are read-only, and their variants are checked when the script compiles. A variant named by a constant (`Color.Red`, `Color<"Red">`, `Color["Red"]`) compiles to its number, so a variant the enum does not have, such as `Color.Rde`, is a compile error; in 1.1.x it gave `null`. Assigning to an enum (`Color.Red = 7`, `Color[name] = 7`, `Color.Red += 1`) is a compile error. A write the compiler cannot see, through another variable or through `dict.set`, `dict.delete`, `dict.clear` or `dict.merge`, is a runtime error; in 1.1.x all of these changed the enum. A key known only at run time (`Color<name>`) still looks the variant up and gives `null` when it is missing, and enums still print, iterate and work with the `dict` functions that read.
- `for i, item in arr` gives the 0-based index and the item. In 1.1.x it gave the item and `null`.
- A `?` that fails in top-level code prints the error report and exits with code 70, like an uncaught runtime error. In 1.1.x it ended the script quietly with exit code 0.
- `for ... in` over a value that is not an array or a dict is a runtime error. In 1.1.x the loop ran zero times.
- Writing a field on a value that has no fields (an array, string, number, bool or `null`) is a runtime error, and so is an index write on anything but an array or a dict, or with the wrong key type (an array index must be a number, a dict key a string). In 1.1.x these writes were silently ignored. Reading a field of such a value still gives `null`.
- A range outside a `for` header, such as `let r = 1..3`, is a compile error. In 1.1.x it compiled to a meaningless value.
- More than 65,536 constants in one function, and an `if`, loop or `?` check that would jump over more than 32,767 instructions, are compile errors. In 1.1.x both compiled to wrong code. Moving part of the code into a function avoids either limit.
- `print`, `tostring` and string interpolation share one formatter, and collections print their contents: `[1, "a", null]`, `&< a = 1, b = "x" >` in insertion order, `Point { x = 1, y = 2 }`. Strings inside a collection are quoted and escaped, and a collection that contains itself shows `[...]` where it repeats. A struct prints as `<struct Point>`, a function as `<fn name>`, an anonymous function as `<fn>` (it printed `<script>`), and a native function as `<native name>`. An error prints its `err.report`, whose location line now names the function, as in `at main.mg:8 in load_config`. NaN prints as `nan` everywhere (1.1.x printed `-nan(ind)` on Windows and `-nan` with glibc).
- `tonumber` reads numbers the way `tostring` writes them: an optional sign, digits with an optional fraction and exponent, or `inf` and `nan` in any case, with spaces around them allowed. Hexadecimal text such as `"0x10"`, `"infinity"`, `"nan(1)"` and the other forms the C library also accepted now give `null`.
- Error reports, runtime error traces and `vm_last_error_function` name an anonymous function `<fn>`, as its value prints, instead of `script`, which now always means top-level code. A trace frame reads `[line 5] in <fn>()`. Top-level code compiled with `vm_compile_named` and no name is named `<script>`, as with `vm_compile`.
- An operator used on the wrong types gives the same message however the compiler built the expression. The message names the kind of operation and the types that were wrong, as in `Arithmetic expected numbers, got string.` and `Comparison expected numbers, got null and string.`, and an arithmetic error that involves a string adds `To join text, use + with two strings.` In 1.1.x the text depended on the instruction: `s + 1` and `s + n` gave different messages, `s / 2` named `*`, `s > n` named `<` and listed the types in reverse order, and some combined operations said only `Operands must be numbers.` Unary minus still says `Unary '-' expected a number, got string.` A host or test that matches the old text needs updating.
- Imports are searched next to the importing file first, then in the host's module paths, then in the working directory, and `.h` header imports and `vm.spawn(path)` use the same order. In 1.1.x only the working directory was searched, so a module next to the importing file now wins over one at the same relative path under the working directory. The error for a missing module lists the search order.
- The language server compiles a document under its file path, so imports in the editor resolve as they do when the file runs.

For hosts and tools:

- `.mgc` files built by 1.1.x are rejected and must be rebuilt: the bytecode magic is now `0x4D470110`, and the instruction set changed (see VM and bytecode).
- The `VM`, `SavedVMContext`, `ObjCoroutine` and `ObjVMTask` layouts changed. The runtime defer stack is gone, the VM keeps its error text on the heap with no length limit, and tasks carry module paths, a timeout, a memory limit and heap-allocated error text. Native code that uses these layouts must be recompiled. The Rust `magnesium-sys` mirrors match.
- Opcode numbers changed: 15 opcodes were removed and 3 added. The Rust `OpCode` mirror follows.
- `ObjDict` has a new `read_only` field, set on an enum's dict. It sits in what was padding, so the struct's size and its other fields' offsets are unchanged, and the Rust mirror has it. `dict_set` and `dict_delete` leave a read-only dict unchanged and return false.
- `disassemble_instruction` returns the offset of the next instruction, since an instruction can take more than one word.
- Errors raised through the Rust and C++ bindings carry the VM's error kind, such as `DeadlineError`, `CancelledError` or `MemoryError`, instead of always `RuntimeError`.

### Fixes

- Number literals, `print`, `tostring`, string interpolation and `tonumber` always use `.` as the decimal separator. When a host had switched the C locale to one that writes `3,14`, a literal such as `3.14` compiled as `3`, numbers printed with a comma, and `tonumber("2.5")` returned `null`.
- A script waiting in `vm.join` now stops at its own deadline (`vm_set_deadline`, `--timeout`) or cancellation, and the child it was waiting for is cancelled. Before, the wait blocked until the child finished, so a child that never finished kept the script, and the host, waiting past the deadline.
- A `try` block whose last statement was an assignment dropped the assignment.
- A `for ... in` loop whose body compiled to more than 255 instructions never ended, or failed with an unrelated runtime error.
- A function with more than 256 constants could not declare structs, use new field or method names, or set dict keys by name.
- `-0.0` keeps its sign through constant folding and the constant table, so `1 / -0.0` is `-inf`.
- `n % 0` with a literal `0` gave `n` instead of `nan` when `n` was a whole number returned by a function such as `len` or `math.floor`, and `if n % 0 == 0` stopped with a type error for such an `n`.
- On ARM64, such as Apple Silicon Macs, the C compiler could fuse a multiply and an add into one instruction that rounds once, so `a * b - c` could give a different result than on x86, or than the same expression inside `try`. Every build now compiles with `-ffp-contract=off`.
- A dict loop that names only the key wrote one slot past its function's registers when the key was the function's last register. That could corrupt memory at the end of the VM stack, and `magnesium build` refused the function.
- A failing `total += d<"key">?` skipped its function's pending `defer`s.
- Error text was cut off at fixed lengths: long messages, file and function names, traces and the errors of child VMs. "Key not found" also left out a key built with `+`.
- Standard output is flushed before a runtime error is printed, so piped output keeps its order.
- `tostring` kept the string of every integer it had converted alive until the VM was deleted, about 14 MB after 200,000 conversions.
- A garbage collection while a `.mgc` file's constants were loading could read uninitialized memory.
- Arity errors say "1 argument" instead of "1 arguments".
- Enums could not be used under `!strict`: the type checker did not know them, so even a correct `Color.Red` failed with "Unknown symbol". An enum now checks as a dict from variant names to numbers.

### Host controls and embedding API

- The VM checks for cancellation, an expired deadline and the memory limit every 1,024 calls and loop iterations, using one countdown shared by calls and loops. A native call that blocks, such as `input()`, is not interrupted.
- `vm_set_deadline(vm, ms)` stops a script with a `DeadlineError` once the time is up. The deadline stays set across runs until `vm_clear_deadline`. `vm.spawn(path, timeout_ms)`, with its new optional second argument, gives the child script a deadline, and `magnesium --timeout <ms>` sets one from the command line (exit code 70). `DeadlineError` is distinct from `CancelledError` and from the `TimeoutError` of a `vm.join` wait that ran out. `vm_last_error_kind` returns the kind of the last error.
- `vm_request_cancel`, `vm_clear_cancel` and `vm_cancel_requested` let a host stop a running script from another thread, for example a Stop button. The script stops with a `CancelledError` at the same checks as a deadline (every 1,024 calls and loop iterations, and while waiting in `vm.join`), and its `vm.spawn` children are cancelled too. The request stays until `vm_clear_cancel`. The Rust, C++ and C# bindings add `cancel_handle()` / `GetCancelHandle()`, a handle that can be used from any thread and does nothing once the VM is gone, plus `request_cancel`, `clear_cancel` and `cancel_requested`.
- `vm_set_memory_limit(vm, bytes)` stops a script whose live memory passes the limit with a `MemoryError`. Garbage never counts: the VM collects before it decides. Growth whose size the script chooses, such as `string.repeat`, `string.replace`, `array.extend`, writing far past the end of an array or doubling a string in a loop, is refused before it happens. `vm.spawn` children inherit the limit, `vm_clear_memory_limit` removes it, and `magnesium --memory-limit <MB>` sets it from the command line.
- `mg_set_fatal_error_handler(handler)` lets the host log or save its state before the process exits on a fatal error, such as the system running out of memory. Every exit in the runtime goes through it, and the compiler, parser and type checker no longer crash when an allocation fails.
- `vm_set_sandbox(vm, true)` is for untrusted scripts. The `fs` module, `io`'s file functions, `os.getenv`, `process.getenv`, `process.cwd`, `vm.spawn` and FFI binding return a `PermissionError`, `.h` header imports are refused, and imports resolve only through the host's module paths, with no absolute paths or `..`. Console input and output, clocks, coroutines and tasks stay available. `vm_is_sandboxed` reports the setting. A sandbox does not limit time or memory, so combine it with a deadline and a memory limit.
- `vm_add_module_path` and `vm_clear_module_paths` manage the host directories that imports search.
- `mg_error_value(vm, kind, message, hint)` makes an error value for a native function to return, so a host function can fail the way the built-ins do: the script gets `null, err`, `?` passes it on and `try` catches it. The error records the script's file, line and function. The Rust, C++ and C# bindings add `ctx.error(kind, message, hint)` (`ctx.Error` in C#) to native callbacks; before, a failing host callback could only stop the script.
- The bindings expose the rest as well. Rust `Vm`: `set_deadline`, `clear_deadline`, `try_add_module_path`, `add_module_path`, `clear_module_paths`, `set_sandbox`, `is_sandboxed`, `set_memory_limit` and `clear_memory_limit`, plus `magnesium::set_fatal_error_handler`. C++ `mg::Vm`: the same methods without `try_add_module_path`, plus `mg::set_fatal_error_handler`. C# `Vm`: `SetDeadline`, `ClearDeadline`, `AddModulePath`, `ClearModulePaths`, the `Sandboxed` property, `SetMemoryLimit`, `ClearMemoryLimit` and the static `SetFatalErrorHandler`, plus `InterpretError.RuntimeErrorKind`.

### Compiler

- Inside `fn Point.method(self, ...)`, and for locals initialized with a struct literal (`Point { ... }` or `Point(...)`), field reads and writes use the field's slot directly. Each such instruction names the field in a guard word. When the value turns out to be another struct, a dict or anything else, the access falls back to the lookup by name, so a wrong guess never gives a wrong result. Type annotations are still not used, so they never change the bytecode. The 1.1.x README described this, but the compiler never emitted it.
- `d<"key">?` and `total += d<"key">?` stay single fused instructions, and a failure now takes the normal error path, so it behaves like the unfused forms: `catch` sees it, a function returns `null, err`, and top-level code reports it. Where leaving would run a `defer` or close a captured variable, they compile unfused.
- `total += d<"key">?` and `total = total + d<"key">?` inside `try` now compile to the fused lookup-and-update instruction, as they already did outside `try`. An update whose `?` comes after another term still does not, so a failing lookup never leaves a half-updated variable for `catch`.
- An enum variant named by a constant compiles to its number instead of a lookup in the enum's dict, so it costs nothing at run time and combines with other code like a number literal: `total += Color.Blue` is one add-immediate instruction.
- The compiler finds a repeated constant through a hash index instead of comparing it with every earlier constant of the function, so compile time grows linearly with the number of constants. Checking a script of 60,000 distinct strings took 0.6 s and now takes under 0.1 s; the language server, which recompiles on each edit, gains the same. The bytecode is unchanged, and `chunk_add_constant` works as before.

### VM and bytecode

- The dispatch table covers all 256 opcode bytes, so dispatching needs no bounds check, and every handler gets its own indirect jump.
- Removed 15 opcodes the compiler no longer emitted or never did: `TEST`, `CONCAT`, `SETARRAY`, `DEFER`, `ARRAY_MARK_FALSE_STRIDE`, the benchmark-shaped loop instructions `FORADDLOCAL_FIELD_PROP`, `FORADDGLOBAL_FIELD_PROP`, `FOR_MODI_ACCUM` and `FOR_FIELD2_ACCUM` with their `_INC` forms, and `MULLOCAL_ADD` and `MULLOCAL_SUB`, whose code in the compiler (for `x += a * b`) sat behind an earlier return and never ran. The runtime defer stack, which only `DEFER` used, is gone.
- Added `GETFIELD_W` and `SETFIELD_W`, which take the field name from a 16-bit operand, and `SEALDICT`, which makes an enum's dict read-only once its variants are set, for 109 opcodes in all. One list, `MG_OPCODES`, generates the opcode enum, the name table and the dispatch table.
- Changed instruction formats, all checked by the bytecode verifier:
  - `GETFIELD_IDX` and `SETFIELD_IDX` carry a guard word that names the field;
  - `ITER_NEXT` is two words, the second a 24-bit jump out of the loop, and its C operand says whether the loop names two variables;
  - `NEWSTRUCT` field names are 16-bit constant indexes;
  - `GETFIELD_PROP`, `ADDLOCAL_FIELD_PROP` and `SUBLOCAL_FIELD_PROP` are followed by a `TESTERRJMP` that jumps over exactly 3 instructions (`MG_FUSED_ERROR_PATH_WORDS`).
- `.mgc` files are little-endian on every host.
- The disassembler prints multi-word instructions in full, using the verifier's instruction lengths.

### Language server

- Hover and completion text was checked against the implementation and corrected, among others the `for` and `enum` examples, which did not parse, `defer`, `try`, `len`, `Err`, `string.find`, the 1-based `array.insert` and `array.remove`, and the coroutine and `vm` statuses.
- `math.pi` and `math.huge` have completion and hover items, `error`'s message is shown as optional, and both forms of `array.insert` are listed.
- `serverInfo` reports the version from `magnesium.h`.

### Bindings

- Rust: the `CallFrame` mirror lacked a field, so every field after `frames` in the `SavedVMContext` and `ObjCoroutine` mirrors was 2 KB off. New tests compare the size of every mirrored struct and every opcode name with the C header.
- C++: the integration tests compiled every `assert` out in Release builds, so they caught only crashes. They now check their results.
- Rust: two tests that shared a finalizer flag failed now and then when run in parallel, and the `.mg` test harness now joins standard output and standard error the way the official runner does.

### Build, tools, and CI

- MSVC's `cl.exe` remains unsupported, and the Makefile, the C++ CMake build and the Rust build script now reject it with the same reason. The switch-dispatch fallback in `vm.c` is marked as unsupported work in progress. The supported compilers are GCC and Clang, including LLVM-MinGW on Windows.
- `ws2_32` is no longer linked on Windows.
- Changing a header rebuilds everything that includes it, in the Makefile and in the Rust build script.
- The CLI, the language server, `mt` and the `magnesium.pc` that `make install` writes all take the version number from `magnesium.h`.
- A new CI job runs the Rust, C++ and C# binding tests and the Rust `rust_call` example.
- The malformed-bytecode tests read opcode numbers from `magnesium.h`. There are 15 cases (10 in 1.1.1), and the jump cases now really test jumps.
- `scripts/lsp_smoke.py` was removed.
- New command-line tests cover `--timeout`, including a script waiting in `vm.join`, and `--memory-limit`.
- `install.ps1` no longer falls back to a stale `magnesium.dll`.
- `.gitignore` covers compiled bytecode, `node_modules`, Python caches, `.vsix` packages and build outputs.

### Documentation and editor

- Every page of the book was checked against the implementation. Rewritten: the syntax reference (escapes, operators including the sign of `%` and division by zero, the lookup rule, loops, limits), the embedding guide (limits for untrusted scripts, cancellation, native errors, module paths, fatal errors, header imports), the VM internals, error handling, coroutines and `vm`. Tutorial examples that printed something other than what they showed, or used undefined functions, were fixed.
- The README describes only what the implementation does, and `llms.html` is updated for 1.2.0.
- VS Code extension 3.7.0: switching the color theme is opt-in through `magnesium.autoSwitchTheme` (off by default), and number highlighting no longer accepts exponents, which the language does not have.
- The book's syntax highlighter knows `extern`, `type` and string escapes.
- `examples/syntax_test.mg` reported "OK" for a child script that had failed.

### Performance

Measured in-process against 1.1.1 built with the same compiler flags, on Windows:

- Calls are 12 to 15% faster (fib35, call_loop), because every handler now has its own dispatch jump.
- Struct field access is 7% faster on object_fields and 29% faster with many struct types that share field names, from the slot-indexed field access.
- Loops of `total += d<"key">?` are 3.5 to 23% faster, and a plain `d<"key">?` lookup 7% faster.
- Two benchmarks measured slightly slower: control_flow by about 1.5%, and native_len, which calls a native function in a loop, by about 3%.

### Correction to the 1.1.0 notes

- 1.1.0 said division and modulo by zero were kept "as runtime errors". They are not errors: `x / 0` gives `inf` or `-inf`, and `0 / 0` and `x % 0` give `nan`, in 1.1.x as in 1.2.0. What 1.1.0 changed is that the compiler no longer folds them to zero.

### Validation

- On Windows (LLVM-MinGW clang 22): source and CLI suites 98 of 98 and the malformed-bytecode suite 15 of 15, each with both the PowerShell and the POSIX runner; the native C API tests (42 test functions) passed.
- AddressSanitizer and UndefinedBehaviorSanitizer builds passed the source suite and the native C API tests without reports. The switch-dispatch build passed the source suite.
- Rust: 161 tests passed (56 integration, 83 `.mg`, 22 raw FFI). C++: 58 of 58. C#: 59 of 59.
- The release benchmark gate passed on Windows: Magnesium beat Lua 5.4 and CPython in all 16 workloads in source and bytecode modes (medians of five runs after one warmup). The closest margins were against Lua for fallible_lookup in bytecode mode (1.03x) and sieve in source mode (1.05x), and against CPython for dict_bench (1.68x).

## v1.1.1 - 2026-07-30

### Repository links

- Replaced the old repository name `magnesium-dev` with the new name `magnesium-showcase` in `install.sh`, `install.ps1`, build instructions, the `mt` toolchain manager, documentation links, and Visual Studio Code extension links.

## v1.1.0 - 2026-07-29

### Compatibility

- Changed the public `CallFrame`, `ObjDict`, `ObjNative`, `ObjFFI`, and `VM` layouts. Native clients that use these layouts must rebuild.
- Changed `array_set(ObjArray *, int, Value)` to `array_set(VM *, ObjArray *, int, Value)` so writes can run the GC barrier.
- Changed the low-level public `new_native` and `new_ffi` name arguments from `const char *` to GC-managed `ObjString *` values.
- Changed the Windows shared library name to `libmagnesium.dll`. Windows dynamic consumers must define `MG_USE_SHARED`.
- Changed `vm_set_global_value` to return true for any successful write, including replacement of an existing global.
- Changed `and` and `or` type inference to join operand types instead of always returning `bool`.
- Changed numeric output to use the shortest round-trippable form and to print integral doubles without scientific notation.
- Tightened type checking for shapes, dict keys, struct fields, exports, and range loop variables.
- Kept the bytecode magic, opcode numbers, and opcode count unchanged. Legacy batch opcodes still decode, but the compiler no longer emits them.

### Frontend and compiler

- Fixed physical line tracking for escaped newlines and interpolated strings.
- Parsed interpolation expressions with the normal parser, including nested braces, quoted strings, and escaped braces.
- Separated lexical identifier resolution from explicit `@global` resolution.
- Included built-ins, modules, extern declarations, and exports in global collection and type propagation.
- Added function declaration expression types and function body checking.
- Checked shape compatibility by required field name and type; checked dict literals field by field when passed as shapes.
- Reported unknown structs, unknown fields, incompatible exports, invalid dict keys, and unsupported two-variable range loops.
- Fixed chained comparison parsing and single-evaluation semantics for compound field and index assignments.
- Fixed shared AST ownership that could double-free compound assignment nodes.
- Fixed multi-value register reservation and null filling for missing, non-call, and fallible results.
- Kept division and modulo by zero as runtime errors instead of folding them to zero.
- Replaced compiler aborts and operand truncation with diagnostics for register, local, upvalue, constant, argument, return, and struct field limits.
- Disabled the fused fallible field-update form when its field constant does not fit the instruction operand.
- Fixed temporary register restoration, per-iteration cleanup, defer execution, and captured upvalue closing on non-local exits.
- Rooted active compiler functions, global names, imported functions, and object constants across collection.
- Added write barriers when promoted functions receive names, source names, or object constants.
- Removed compiler source-shape recognition for the legacy batch opcodes.

### VM, GC, objects, and standard library

- Reduced the initial stack from 65536 values to 1024 values and retained dynamic growth.
- Fixed frame slots and open upvalue pointers after stack relocation.
- Restored caller stack bounds, cleared dead return windows, and closed transient upvalues on every VM exit path.
- Added `vm_root_value`, `vm_root_set`, `vm_root_get`, and `vm_unroot_value`; minor and major GC trace these host roots.
- Copied host callback arguments into stable GC-visible snapshots for each callback.
- Stored native and FFI names as GC-managed strings instead of borrowed pointers.
- Fixed major/minor collection ordering and stopped minor GC from traversing unrelated old-to-old edges.
- Added missing tracing and barriers for native objects, coroutine snapshots, arrays, upvalues, dict keys, compiler objects, and deserialized values.
- Cleared weak caches and unmarked interned strings before reclamation.
- Made the integer-to-string cache lazy and retained dictionary-owned keys in the monomorphic cache.
- Stored monomorphic dictionary hit values directly, updated them on replacement, and invalidated them on deletion, clearing, and resize.
- Added allocation and length overflow checks to stacks, arrays, strings, paths, tasks, defers, coroutines, and structs.
- Rejected NaN, infinity, fractions, and out-of-range values where integer indices or counts are required.
- Fixed `INT32_MIN % -1`, floating-point modulo, and non-finite or overflowing range counts.
- Fixed full-string and `ERANGE` checks in numeric conversion.
- Fixed bounds handling in string and array operations, including array self-extension.
- Preserved embedded NUL bytes in `fs.read`; fixed directory detection in `fs.exists` and overflow checks in path joining.
- Fixed coroutine snapshots, stack accounting, terminal upvalues, yielded state, task cancellation, and timeout propagation.
- Cancelled and joined child tasks before VM teardown and prevented duplicate child error output.
- Preserved structured error kind, message, file, line, function, trace, and hint data through rope-safe access.
- Made runtime and string introspection null-safe; `vm_string_length` now reports logical rope length.

### Bytecode

- Added graph preflight before opening or truncating a bytecode destination.
- Rejected malformed pointers, counts, capacities, register metadata, unsupported constants, cyclic functions, and cyclic ropes during save.
- Added depth, count, string, rope, instruction, constant, and aggregate allocation limits.
- Preserved an existing destination when save preflight fails.
- Checked bytecode read and write counts, input bounds, and the save-path close result.
- Rejected truncated input, trailing data, unknown tags, and zero-count allocation edge cases.
- Validated instruction boundaries before control flow.
- Rejected standalone auxiliary words, truncated multi-word instructions, bad opcodes, bad operands, invalid captures, invalid fallthrough, and jumps into metadata.
- Rooted and barriered loaded functions, strings, constants, closures, and metadata across allocation.

### Language server

- Read exact `Content-Length` payloads and replaced fixed response buffers with dynamic buffers.
- Added bounds checks for truncated escapes, Unicode escapes, and surrogate pairs.
- Fixed JSON escaping and unescaping for URI, source text, diagnostics, and responses.
- Converted positions between UTF-8 byte offsets and LSP UTF-16 code units.
- Fixed Unicode positions for hover, definition, rename, completion, diagnostics, and semantic tokens.
- Fixed `didOpen`, `didChange`, and `didClose` document ownership and cleanup.
- Fixed long diagnostics, large formatting responses, malformed request handling, and large-document behavior.
- Expanded smoke coverage for malformed JSON, escaped input, Unicode positions, formatting, completion, hover, definition, rename, symbols, and document lifecycle.

### Embedding and bindings

- Added `MG_API`, `MG_BUILD_SHARED`, and `MG_USE_SHARED` handling for the exported C surface.
- Added host-root, error-value, native-userdata, stack, allocation, and rope-safe string accessors.
- Added native C API coverage for roots, barriers, callback arguments, userdata, globals, errors, strings, stack growth, coroutines, tasks, bytecode, files, and teardown.
- C++ now shares VM lifetime state across values, errors, callbacks, and roots; errors own their text and location snapshots.
- C++ roots are move-safe and become inert after VM release; typed native handles retain closure state until finalization.
- Rust raw layouts and declarations now match the C ABI; safe wrappers retain VM ownership and reject cross-VM values.
- Rust native callbacks use retained closure userdata, contain panics, and preserve error and return ownership.
- Rust vendored/system builds and Windows library naming were fixed; both Rust crates are now `publish = false`.
- C# now has explicit package version `1.1.0`, host roots, global access, native registration, error snapshots, rope-safe strings, and allocation metrics.
- C# now retains delegates and callback contexts until finalization and contains managed exceptions at reverse P/Invoke boundaries.

### Build, toolchain, CI, and tests

- Corrected platform flags and names for Windows DLLs, Darwin dylibs, POSIX PIC, `mt.exe`, test executables, and `ws2_32` linkage.
- Added sanitized native API binaries and ran sanitizer modes sequentially to avoid output collisions.
- Fixed Windows Make test and sanitizer recipes to use PowerShell runners, Windows paths, and platform-supported sanitizer options.
- Updated install targets to build and install the interpreter, shared library, toolchain, header, and pkg-config file with platform-correct names.
- Updated `install.sh` to require `make`, select one C compiler, and pass it to build and install.
- Fixed `mt` argument, prefix, quoting, path, package, binding, extension, install, and uninstall handling on Windows and POSIX.
- Fixed the Windows `mt remove_tree` long-path heap overflow by measuring the quoted command before allocation.
- Added refusal checks for empty, dot, navigation, root, drive-root, and current-directory uninstall targets.
- Added Linux and Windows CI jobs for core builds, source tests, native API tests, bytecode tests, and release benchmark gates.
- Expanded the Windows source, bytecode, and benchmark runners with timeouts, abnormal-exit checks, and output validation.
- Added cancellation regression coverage for range entry, fused loop backedges, and conditional negative-jump backedges.
- Fixed PowerShell process environment normalization so benchmark launches return one `ProcessStartInfo` object.
- Added generated embedded-NUL source coverage.
- Removed LuaJIT from the benchmark image, added Perl timeout support, and added a `luac` smoke check.
- Synchronized the VS Code extension lockfile with its `3.6.2` manifest.
- Added LF rules for shell scripts, Makefiles, and Dockerfiles.

### Performance and benchmark integrity

- Added guarded runtime fusion for comparison plus `TESTJMP` and local add/subtract plus `LOOP`.
- Split dictionary cache hits from cold probe paths and loaded monomorphic hit values without a second entry lookup.
- Outlined uncommon propagated field-update lookup, type, concatenation, and error paths.
- Moved numeric range cancellation polling to range entry and loop backedges while retaining bounded cancellation latency.
- Direct-threaded existing numeric range and loop instructions for general local add and subtract updates.
- Direct-threaded successful range-loop continuations to existing immediate comparison handlers.
- Checked negative `JMP` backedges for cancellation and direct-threaded them to existing range-loop and immediate comparison handlers.
- Direct-threaded adjacent existing immediate and three-input arithmetic handlers.
- Executed guarded adjacent `MUL`, `MULI`, `MULADD`, `SUBADD`, comparison, and loop sequences without changing emitted bytecode; type and layout mismatches use the original handlers.
- Added an inline reciprocal remainder path for small nonzero immediate integer divisors with signed remainder semantics and a general fallback.
- Used remaining-word checks before arithmetic lookahead and required the expected `JMP` word before consuming comparison sequences.
- Fused adjacent instance `GETFIELD`, numeric `ADD`, and matching `SETFIELD` instructions after a field-cache hit, with the original handlers retained as the fallback.
- Added direct numeric array `GETINDEX` and `SETINDEX` paths with generic fallbacks.
- Corrected integer accumulator and mixed-number handling in existing local arithmetic fast paths.
- Added dispatch-table size and opcode bounds checks; made the Clang computed-goto condition explicit.
- Kept loop cancellation checks on fused paths.
- Reduced startup work through the smaller initial stack and lazy integer-to-string cache.
- Removed compiler emission of the exact-shape batch opcode families without adding replacement opcodes.
- Kept all 48 benchmark source files content-equivalent to `HEAD`; no benchmark name, path, or workload detection was added.
- Benchmark runners now use isolated source copies, validate every warmup and timed result, reject stderr/nonzero/timeout, and compare five-run medians.
- The release gate requires Magnesium to beat Lua 5.4 and CPython for all 16 workloads in source and bytecode modes.

### Validation

- Windows and POSIX source/CLI suites: 60 of 60 passed.
- Windows and POSIX malformed-bytecode suites: 10 of 10 passed.
- Native C API, ASan, and UBSan suites passed.
- Rust: 118 tests passed; `rustfmt` and `clippy` passed.
- C++: 50 of 50 passed on Windows and POSIX.
- C#: 51 of 51 passed.
- Windows and POSIX LSP smoke suites passed.
- Windows and POSIX release benchmark gates passed all 16 workloads in source and bytecode modes.

## v1.0.0

Initial release.
