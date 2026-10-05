# io

Console and file I/O. The file helpers are aliases for the `fs` namespace and are designed for `?`.

## io.write(...)

Write values to stdout with no separator between them and no trailing newline.

```magnesium
io.write("Loading")
io.write(".")
io.write(".")
print("")  // force newline
```

## io.read_line(prompt?)

Read one line from stdin, without the line break. Same as the global `input()`: the optional `prompt` is written first, and at the end of input it returns `null`.

```magnesium
let line = io.read_line("> ")
if line == null then
    print("no more input")
end
```

## io.read_file(path)

Read the entire contents of a file. Fallible - returns an `Err` on failure.

```magnesium
let text = io.read_file("config.txt")?
```

## io.write_file(path, text)

Write `text` to a file, replacing existing contents. Fallible.

```magnesium
io.write_file("output.txt", "hello world")?
```

## io.append_file(path, text)

Append `text` to the end of a file. Fallible.

```magnesium
io.append_file("log.txt", "entry\n")?
```

In a VM the host runs in a sandbox (see [Embedding](../embedding.md#sandbox)), the file functions return a `PermissionError` instead of running.
