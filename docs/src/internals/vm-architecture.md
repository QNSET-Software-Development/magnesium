# VM Architecture

Overview of Magnesium internals. You don't need to know this to use the language.

## Register-Based VM

Most scripting languages use stack-based VMs. Magnesium uses up to 256 registers per function instead.

- Fewer instructions per operation
- Better cache locality
- No push/pop overhead

The compiler assigns temporary values and locals to registers. A function call writes return values back into the caller's destination registers. If the caller asks for more return values than the callee returns, the VM fills the remaining destination registers with `null`.

The instruction set has 118 opcodes, dispatched with computed goto. Every 1,024 calls and loop iterations the VM checks for cancellation, an expired deadline and memory that grew past the host's limit.

## NaN Boxing

All values fit in 64 bits using quiet-NaN tagging:
- **Numbers**: Raw IEEE 754 double
- **Integers**: Range-loop counters, array loop indexes, `+`, `-` and `*` on them, and some natives' results, tagged with `TAG_INT`; number literals and folded constants are doubles
- **Booleans/Null**: Tagged sentinels
- **Pointers**: Object addresses in NaN payload space

A double is stored as its own bits, so number math needs no unboxing; an instruction checks the tag and then works on the value directly.

## Garbage Collector

Generational, tri-color mark-and-sweep, stop-the-world:
- A minor collection runs when the young generation passes 8 MiB and promotes the young objects that are still reachable.
- A major collection runs when the heap passes `next_gc`, then sets `next_gc` to twice what survived.
- Objects allocated since the previous minor collection survive one collection even when unreachable, since native code may still hold them before rooting them.
- With a memory limit, crossing it triggers a major collection, and the young generation shrinks to an eighth of the limit.

## Inline Caches

Four direct-mapped caches for hot-path lookups:
- **Global** (128 entries): `OP_GETGLOBAL`/`OP_SETGLOBAL`
- **Field** (128 entries): Struct field access
- **Method** (128 entries): Method dispatch
- **Dict** (256 entries): `dict.require`, and `?` lookups with a computed key (`d[key]?`)

Every other dict read, including `d["key"]?` with a constant key, `d[key]` and `d.key`, uses a small cache stored in each dict, which holds the last two text keys. Two, because code often uses two fields of a dict or a module in turn. `d<key>` compiles exactly like `d[key]`. A miss falls back to the hash table. Every collection, minor or major, clears the four caches, so no entry can match a new object that reuses a freed object's memory.

## Bytecode Format

Source compiles to `.mgc` files:
```bash
magnesium build script.mg     // Compile to script.mgc
magnesium script.mgc          // Run bytecode
```

The bytecode header has a magic/version number. When opcodes or validation rules change, old `.mgc` files must be rebuilt.

The bytecode validator checks register spans, constant references, jump targets, closure metadata, and opcode-specific operands before running loaded bytecode.

## Execution Pipeline

```
Source → Lexer → Parser → AST → Type check → Constant folding → Compiler → Bytecode → VM
```

1. **Lexer**: Token stream
2. **Parser**: Recursive descent → AST
3. **Type check**: `!strict` files are checked here; a type error stops compilation
4. **Constant folding**: `optimize_ast` folds constant expressions
5. **Compiler**: AST walker → register bytecode, fusing common instruction pairs
6. **VM**: Computed-goto dispatch

## Error Propagation Bytecode

Postfix `?` on a lookup compiles to a fallible lookup opcode instead of a normal lookup:

```magnesium
return dict[key]?
```

The fallible lookup writes the value and an error register, and a `TESTERRJMP` after it skips the error path when there is no error. The error path either jumps to the enclosing `catch`, returns `null, err` from the function after running pending `defer`s, or, in top-level code, calls the internal `__builtin_error` to report the error and stop the script.

A lookup by a constant key (`d["key"]?` or `d.key?`), and an update such as `total += d["key"]?`, fuse the lookup and the test when leaving needs no cleanup (no pending `defer` to run and no captured local to close). The error path is then always three instructions, so on success the instruction skips the `TESTERRJMP` and the path by that fixed distance without reading the jump, and the pair costs one dispatch. On failure it stores the error and lets the `TESTERRJMP` run into the error path. The bytecode loader checks the fixed length. Where cleanup is needed, the lookup and the `TESTERRJMP` stay separate instructions. Inside `try`, an update is fused only when the `?` is its first term (`total += d["key"]?`), because the other terms change the variable before the lookup runs, and `catch` must never see a half-done update.

Plain lookup still uses the nullable lookup opcode:

```magnesium
dict[key]       // value or null
dict[key]?      // value or propagated error
```

This keeps the fast nullable path simple and makes fallible behavior explicit in bytecode.

## FFI

Host integration has three layers:

- native functions registered by the host
- native handles for host-owned resources
- raw numeric FFI for narrow C function-pointer calls

Scripts can describe host-provided symbols with `extern` declarations. Those declarations feed the checker and LSP only; the host registration is still the runtime source of truth.

Script-level C header imports are experimental and should not be treated as the primary embedding path.
