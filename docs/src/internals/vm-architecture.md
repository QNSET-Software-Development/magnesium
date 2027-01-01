# VM Architecture

Overview of Magnesium internals. You don't need to know this to use the language.

## Register-Based VM

Most scripting languages use stack-based VMs. Magnesium uses up to 256 registers per function instead.

- Fewer instructions per operation
- Better cache locality
- No push/pop overhead

The compiler assigns temporary values and locals to registers. A function call writes return values back into the caller's destination registers. If the caller asks for more return values than the callee returns, the VM fills the remaining destination registers with `null`.

The instruction set has 116 opcodes, dispatched with computed goto. Every 1,024 calls and loop iterations the VM checks for cancellation, an expired deadline and memory that grew past the host's limit.

## NaN Boxing

All values fit in 64 bits using quiet-NaN tagging:
- **Numbers**: Raw IEEE 754 double
- **Integers**: Counters of range loops with a step, array loop indexes, `+`, `-` and `*` on them, and some natives' results, tagged with `TAG_INT`; everything else, such as number literals and `len()`, is a double
- **Booleans/Null**: Tagged sentinels
- **Pointers**: Object addresses in NaN payload space

A double is stored as its own bits, so number math needs no unboxing. Every other value is a NaN when it is read as a double, and a calculation with a NaN gives a NaN. An instruction therefore calculates first: a result that is a number shows that both operands were doubles, and only a NaN is looked at more closely.

## Garbage Collector

Generational, tri-color mark-and-sweep, stop-the-world:
- A minor collection runs when the young generation passes a quarter of the heap, but at least 1 MiB and at most 8 MiB. It frees the young objects that are out of reach and promotes the others.
- A major collection runs when the heap passes `next_gc`, then sets `next_gc` to twice what survived, and at least 2 MiB more. When it freed less than an eighth of the heap, the program is building something, and `next_gc` is as much further away again, up to 64 MiB.
- Objects that native code may still hold before rooting them survive one collection even when unreachable: those made since the running native function was called, and those a host made before the run.
- An object has a header of 8 bytes. Objects up to 1,024 bytes lie in slabs of 64 KiB, each for one of 16 sizes. A major collection goes through the slabs, frees what was not marked, and gives slabs that are empty back to the system, except for a few.
- When an old object is given a young one, a write barrier notes the old object for the next minor collection. For an array or dict with 64 slots or more it notes only the slot.
- With a memory limit, crossing it triggers a major collection, and the young generation shrinks to an eighth of the limit.

## Inline Caches

Two direct-mapped caches for hot-path lookups:
- **Field** (128 entries): Struct field access
- **Method** (128 entries): Method dispatch

Every collection, minor or major, clears them, so no entry can match a new object that reuses a freed object's memory.

Globals need no cache. The name in a global instruction remembers the index of its entry in the table of globals, and looks it up again when another name is there.

## Strings, Arrays and Dicts

Small ones are a single block of memory:
- **Strings** hold text of up to 127 bytes inside the object. `a + b` copies both when they are 23 bytes or less together, and otherwise makes a rope that refers to them, whose text is joined when it is first needed.
- **Arrays** made by a literal of up to 32 items have them right after the object. An array that outgrows its room gets a separate block, which doubles as it grows.
- **Dicts** keep their entries in the order they were added. A literal with up to 8 entries has them right after the object, and there is always room for 2. Up to 8 entries a lookup compares the keys one by one; a larger dict has a hash table behind its entries. A dict also remembers which entries held the last two text keys, because code often uses two fields of a dict or a module in turn. `d<key>` compiles exactly like `d[key]`.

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
