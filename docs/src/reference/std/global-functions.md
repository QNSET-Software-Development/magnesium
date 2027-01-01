# Global Functions

Functions available without importing or using a namespace.

| Function | Args | Returns | Description |
|----------|------|---------|-------------|
| `print(...)` | `any...` | `null` | Print to stdout |
| `len(x)` | `array/string/dict` | `number` | Length |
| `push(arr, val)` | `array, any` | `null` | Append to array |
| `type(x)` | `any` | `string` | Type name |
| `tostring(x)` | `any` | `string` | Convert to string |
| `tonumber(x)` | `string/number` | `number/null` | Convert to number |
| `Err(kind, message, hint?)` | `string, string, string?` | `error` | Create structured error |
| `Error(kind, message, hint?)` | `string, string, string?` | `error` | Alias for `Err` |
| `assert(cond, msg?)` | `any, string?` | `null` | Stop the script if `cond` is false |
| `error(msg?)` | `any?` | - | Stop the script with a message |
| `input(prompt?)` | `string?` | `string/null` | Read stdin line |

## print(...)

Print values to stdout followed by a newline. Multiple arguments are separated by tabs. Collections print their contents: arrays as `[1, "a"]`, dicts as `&< a = 1 >`, structs as `Point { x = 1 }`, and an error prints its report.

```magnesium
print("hello")
print("score", 10)
print("x =" + tostring(42))
```

## len(x)

Return the length of a string, array, or dict. A string's length counts bytes, so an accented letter, which takes two bytes in UTF-8, counts as 2. Any other value stops the script with an error, `null` too.

```magnesium
print(len("hello"))    // 5
print(len([1,2,3]))    // 3
print(len(&<a=1>))     // 1
```

## push(arr, val)

Append `val` to the end of `arr`, which has to be an array.

```magnesium
let items = ["sword"]
push(items, "shield")
print(items)  // ["sword", "shield"]
```

## type(x)

Return the type name of `x` as a string.

```magnesium
print(type(42))      // number
print(type("hi"))    // string
print(type([]))      // array
print(type(null))    // null
print(type(print))   // native
```

See [Runtime Type Inspection](../types.md#runtime-type-inspection) for every name `type` returns.

## tostring(x)

Convert any value to a string, the same text `print` writes.

```magnesium
let score = 10
print("score: " + tostring(score))
```

## tonumber(x)

Convert a string or number to a number. The text is read the way `tostring` writes numbers: an optional sign, digits with an optional fraction (`"3.14"`, `".5"`, `"5."`) and exponent (`"1e3"`, `"2.5e-3"`), or `inf` and `nan` in any case. Spaces around it are ignored, and the decimal separator is always `.`, whatever the host's locale. Other text (including hexadecimal such as `"0x10"`), and values of other types, give `null`.

```magnesium
print(tonumber("42"))    // 42
print(tonumber("3.14"))  // 3.14
print(tonumber(7))       // 7
print(tonumber("abc"))   // null
```

## Err(kind, message, hint?)

Create a structured error value. `Error` is an alias for `Err`. The kind and message are required; calling `Err` with fewer than two arguments is a runtime error.

```magnesium
let err = Err("KeyError", "Key not found: name", "Check dict.has first.")
print(err.kind)      // KeyError
print(err.message)   // Key not found: name
print(err.hint)       // Check dict.has first.
print(err.report)    // error[KeyError]: Key not found: name (then its location and hint)
```

Error fields:

| Field | Type | Meaning |
| --- | --- | --- |
| `kind` | `string` | Stable category |
| `message` | `string` | Human-readable failure |
| `hint` | `string/null` | Optional next step |
| `file` | `string` | Source file known to the VM |
| `line` | `number` | Source line |
| `function` | `string` | Function name, `<fn>` for an anonymous function, or `script` |
| `report` | `string` | Formatted diagnostic |

`file`, `line` and `function` describe where `Err` was called. Use error values with Lua-style multi-return:

```magnesium
return null, Err("ConfigError", "Missing port")
```

## assert(cond, msg?)

Stop the script with a runtime error if `cond` is `false` or `null`. The message is `msg`, or "Assertion failed." without one.

```magnesium
fn divide(a, b)
    assert(b != 0, "division by zero")
    return a / b
end
```

`assert` is for programmer mistakes. For recoverable failures, return `Err` instead.

## error(msg?)

Stop the script with a runtime error. The message is `tostring(msg)`, or "error" without an argument. `try` cannot catch it; a coroutine or a `vm.spawn` child that calls it fails, and its caller gets the error.

```magnesium
fn validate(data)
    if data == null then error("data is required") end
    return data
end
```

`error` is unrecoverable. Use `Err` and multi-return for expected failures.

## input(prompt?)

Read one line from stdin, without the line break. Optional `prompt` is written to stdout without a newline. At the end of input it returns `null`.

```magnesium
let name = input("Name: ")
if name != null then
    print("Hello, " + name)
end
```

`io.read_line()` is the namespace form of the same function.

---

`print`, `len`, `push`, `type`, `tostring`, `tonumber` and `error` also have internal `__builtin_*` names that compiled code calls, so redefining the public names does not break string interpolation or `?`. User code should call the normal public names.
