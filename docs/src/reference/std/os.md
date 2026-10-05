# os

Operating system interface.

## os.clock()

Return the processor time C's `clock()` reports for the process, in seconds: CPU time on Linux and macOS, and the time since the process started on Windows. Either way, the difference between two calls measures a piece of work.

```magnesium
let start = os.clock()
// ... do work ...
let elapsed = os.clock() - start
print("took " + tostring(elapsed) + "s")
```

## os.time()

Return the current Unix timestamp (seconds since epoch).

```magnesium
print(os.time())  // 1700000000
```

## os.getenv(name)

Return the value of environment variable `name`, or `null` if not set. In a sandboxed VM it returns a `PermissionError` instead (see [Embedding](../embedding.md#sandbox)).

```magnesium
let home = os.getenv("HOME")
if home != null then
    print("Home: " + home)
end
```
