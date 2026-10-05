# process

Process metadata. Overlaps with `os` and `fs` for convenience in scripts that prefer a single `process.*` namespace.

## process.clock()

Same as `os.clock()`: CPU time on Linux and macOS, the time since the process started on Windows.

## process.time()

Unix timestamp. Same as `os.time()`.

## process.getenv(name)

Environment variable. Same as `os.getenv(name)`, including the `PermissionError` in a sandboxed VM.

## process.cwd()

Current working directory. Same as `fs.cwd()`, including the `PermissionError` in a sandboxed VM.

## process.platform()

Return a platform identifier string: `"linux"`, `"macos"`, `"windows"`, or `"unknown"`.

```magnesium
print(process.platform())  // linux
```
