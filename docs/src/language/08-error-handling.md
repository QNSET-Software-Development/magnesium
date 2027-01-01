# Error Handling

![Flow is concerned](../assets/images/FlowAngry.png)

Magnesium uses Lua-style multiple returns for recoverable failures:

```magnesium
return value, err
```

When the operation succeeds, `err` is `null`. When it fails, the value is usually `null` and `err` is an error object.

## Error Objects

Create an error with `Err(kind, message)` or `Err(kind, message, hint)`:

```magnesium
let err = Err("ConfigError", "Missing port", "Set config.port before starting.")
print(err.kind)     // ConfigError
print(err.message)  // Missing port
print(err.hint)     // Set config.port before starting.
```

An error also has `file`, `line`, `function`, and `report` fields. `report` is a formatted diagnostic string, and `print(err)` prints it:

```text
error[ConfigError]: Missing port
  at game.mg:1 in script
  hint: Set config.port before starting.
```

The `in` part names the function the error was made in: `script` for top-level code, and `<fn>` for an anonymous function, as its value prints. Runtime error traces name frames the same way.

`Err` only builds the value; creating an error does not make anything fail. `Error` is another name for `Err`.

## Manual Returns

You can always write the full multiple-return form:

```magnesium
fn require_port(config)
    if !dict.has(config, "port") then
        return null, Err("KeyError", "Key not found: port")
    end

    return config["port"]
end
```

Callers bind both values:

```magnesium
let config = &< host = "localhost" >
let port, err = require_port(config)
if err then
    print(err.report)
end
```

If a function returns fewer values than the caller asks for, Magnesium fills the missing slots with `null`.

## Built-in Functions That Fail

Standard-library functions such as `dict.require`, `array.get`, `string.at` and `fs.read` fail the same way as the function above: they give `null` and an error. With one binding you only get the `null`; bind two names to see the error:

```magnesium
let config = &< host = "localhost" >

let port = dict.require(config, "port")
print(port)        // null

let value, err = dict.require(config, "port")
print(err.kind)    // KeyError
```

Functions the host application registers follow the same rule.

## The `?` Operator

![Flow is happy](../assets/images/FlowHappy.png)

`?` is shorthand for: if this failed, stop here and pass the error on. It works on fallible lookups and calls:

For lookups:

```magnesium
fn require_name(player)
    return player.name?
end
```

For calls:

```magnesium
fn load_port(config)
    let port = dict.require(config, "port")?
    return port
end
```

On a call, `?` looks at the call's second value: when it is an error, the error is passed on; otherwise the first value is the result. A function that returns an error as its only value is not treated as failing.

Where the error goes depends on where `?` is:

- inside `try`, it jumps to `catch` (see below);
- inside a function, the function returns `null, err`;
- in top-level code, the program stops and prints the error's report, like an uncaught error (exit code 70).

## Passing Errors On

`return other()` returns only the first value of `other()`, so a wrapper written that way loses the error:

```magnesium,not_desired_behavior
fn get_setting(config, key)
    return dict.require(config, key)      // the error is dropped
end
```

Add `?` to pass the error on:

```magnesium,good_practice
fn get_setting(config, key)
    return dict.require(config, key)?
end
```

## `try ... end`

Use `try ... end` when you want to capture a propagated error instead of returning it from the current function.

```magnesium
let config = &< host = "localhost" >
let value, err = try
    dict.require(config, "port")?
end
```

The expression returns two values. On success, `value` is the last expression in the block and `err` is `null`. On failure, `value` is `null` and `err` is the propagated error.

## `try ... catch`

Use `try ... catch` when you want to handle the error locally:

```magnesium
let config = &< host = "localhost" >
try
    let port = dict.require(config, "port")?
    print(port)
catch err
    print(err.kind)
    print(err.message)
end
```

The catch variable is a normal local name.

## Errors That Stop the Program

Some errors are not values at all. They stop the program with a message, a trace of where it happened, and exit code 70:

- calling `error(message)`, or `assert(condition, message)` with a false condition;
- operations on the wrong kinds of values, such as `"n" + 1`, calling a number, or setting a field on an array;
- too many nested calls (`Stack overflow: more than 10000 calls are running at once.`);
- a deadline or memory limit set by the host application.

```text
error[RuntimeError]: Arithmetic needs numbers, but got a string ("n").
 --> game.mg:2:17
  |
2 |     let sum = a + b
  |                 ^
  = hint: To join text, turn the other value into a string with tostring(x).
  at add (game.mg:2:17)
  at <script> (game.mg:6:7)
```

An operator error names the kind of operation, arithmetic or comparison, and the values that were wrong, and marks the operator. The `at` lines list the calls that led there, innermost first, each with its file, line and column.

`try` does not catch these; they are for mistakes in the program, not expected failures. Code running in a coroutine or a `vm.spawn` child is the exception: when it stops, the caller gets an error value from `coroutine.resume` or `vm.join` instead.

Arithmetic never fails: dividing by zero gives `inf`, `-inf` or `nan` rather than an error.

## Plain Lookup

Plain lookup still returns `null` for missing keys or indexes. Use plain lookup when `null` is acceptable. Use `?` when missing data should be an error.

| Expression | Plain result on failure | `?` result on failure |
| --- | --- | --- |
| `dict[key]` | `null` | passes on `Err("KeyError", ...)` |
| `array[index]` | `null` | passes on `Err("IndexError", ...)` |
| `string[index]` | `null` | passes on `Err("IndexError", ...)` |
| `fallible_call()` | `null` | passes on the call's error |

## Designing Good Errors

Prefer stable kinds and specific messages:

```magnesium
return null, Err("ConfigError", "Missing database.host", "Set database.host in config.mg.")
```

Kinds should be short categories such as `KeyError`, `IndexError`, `TypeError`, `ConfigError`, or `ArgumentError`. Messages should say what failed. Hints should tell the caller what to do next.

## Try It

```magnesium
fn second_plus_one(items)
    let value = array.get(items, 1)?
    return value + 1
end

let good, good_err = second_plus_one([10, 20])
print(good)      // 21
print(good_err)  // null

let bad, bad_err = second_plus_one([10])
print(bad)           // null
print(bad_err.kind)  // IndexError
```

Next: [Modules](09-modules.md).
