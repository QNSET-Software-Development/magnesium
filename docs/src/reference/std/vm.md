# vm

Isolated VM operations. `vm.spawn` creates a fresh VM on a native worker thread and runs the `.mg` or `.mgc` file. The child has separate globals, heap, imports, and task queue. It still shares process-level IO and filesystem permissions.

## vm.spawn(path, timeout_ms?)

Spawn an isolated VM running the given script. Returns a task handle, or `null` and an error if the task cannot be started.

`path` is found like an import: next to the calling script first, then in the host's module paths, then in the working directory. A file that does not exist still gives a handle; `vm.join` then reports the `IOError`.

```magnesium
let handle = vm.spawn("scripts/worker.mg")
```

With `timeout_ms`, the child stops with a `DeadlineError` if it runs longer, counting from before it compiles:

```magnesium
let handle = vm.spawn("scripts/worker.mg", 5000)
```

The child also gets the spawning VM's memory limit, if the host set one. In a sandboxed VM, `vm.spawn` returns a `PermissionError` (see [Embedding](../embedding.md#sandbox)).

## vm.status(handle)

Return the task status: `"running"`, `"ok"`, or `"error"`.

```magnesium
let handle = vm.spawn("scripts/worker.mg")
print(vm.status(handle))  // running
```

## vm.join(handle, timeout_ms?)

Wait for the spawned VM to finish. Returns `true` on success, or `null` and an error describing the failure. With `timeout_ms`, it waits at most that long and returns `null` and a `TimeoutError` if the child is still running; the child keeps running.

The waiting script's own deadline and cancellation still apply while it waits: when either fires, the child is cancelled and the waiting script stops with a `DeadlineError` or `CancelledError`, as it would anywhere else.

```magnesium
let handle = vm.spawn("scripts/worker.mg")
let ok, err = vm.join(handle)
if ok then
    print("worker finished")
else
    print("worker failed: " + err.message)
end
```

With a timeout:

```magnesium
let handle = vm.spawn("scripts/worker.mg")
let ok, err = vm.join(handle, 5000)
if err != null and err.kind == "TimeoutError" then
    print("still running after 5s")
end
```

The error kinds a join can report:

| Kind | Cause |
| --- | --- |
| `TimeoutError` | the `timeout_ms` of `vm.join` passed; the child is still running |
| `DeadlineError` | the child ran past the `timeout_ms` given to `vm.spawn` |
| `CancelledError` | `vm.cancel` stopped the child |
| `RuntimeError` | the child stopped with a runtime error; the message is the child's |
| `CompileError` | the child script did not compile |
| `IOError` | the file could not be read |
| `BytecodeError` | the `.mgc` file could not be loaded |
| `MemoryError` | the child passed the host's memory limit |

## vm.try_join(handle)

Non-blocking check. Returns `true` if the worker finished successfully, `false` while it is still running, and `null` and an error if it failed. Use it in loops that need to poll without blocking.

```magnesium
let handle = vm.spawn("scripts/worker.mg")
loop
    let done, err = vm.try_join(handle)
    if done then
        break
    end
    if err != null then
        print(err.report)
        break
    end
    // do other work
end
```

## vm.cancel(handle)

Request cooperative cancellation. Magnesium loops and calls notice it within about a thousand steps, but a blocking native operation such as reading input finishes first. Returns `true` if the cancel signal was sent. A cancelled child's join reports a `CancelledError`.

```magnesium
let handle = vm.spawn("scripts/worker.mg")
vm.cancel(handle)
```
