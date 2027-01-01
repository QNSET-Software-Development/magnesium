# fs

Filesystem operations for whole files. A failed operation returns `null` and an `IOError`, such as `Cannot open 'data.txt'.`. Operations that succeed without a result, such as `fs.write`, return `true`.

Paths are UTF-8 on every platform, so a file can have a name in any language.

In a VM the host runs in a sandbox (see [Embedding](../embedding.md#sandbox)), these functions return a `PermissionError` instead of running.

## fs.read(path)

Read entire file contents. Fallible.

```magnesium
let text = fs.read("data.txt")?
```

## fs.write(path, text)

Write entire file contents. Fallible.

```magnesium
fs.write("output.txt", "hello")?
```

## fs.append(path, text)

Append to a file. Fallible.

```magnesium
fs.append("log.txt", "new entry\n")?
```

## fs.exists(path)

Return `true` if a file or directory exists at `path`, `false` if not. Fallible - returns an `Err` when the check itself fails.

```magnesium
if fs.exists("config.txt") then
    let text = fs.read("config.txt")?
    print(text)
end
```

## fs.remove(path)

Delete a file. Fallible.

```magnesium
fs.remove("temp.txt")?
```

## fs.rename(from, to)

Rename or move a file. Fallible.

```magnesium
fs.rename("old.txt", "new.txt")?
```

## fs.cwd()

Return the current working directory. Fallible.

```magnesium
print(fs.cwd()?)  // /home/user/project
```
