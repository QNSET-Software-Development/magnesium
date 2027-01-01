# Syntax Reference

This page describes the syntax the Magnesium 1.3 compiler accepts.

## Comments

```mg
// Line comment

//[[
Block comment
]]
```

A block comment ends at the first `]]`; block comments do not nest.

## File Directives

Directives are real syntax at the top level. They are not comments.

```mg
!strict
```

```mg
!nocheck
```

No directive means dynamic mode. `!strict` checks types at compile time, and a type error stops compilation. `!nocheck` suppresses static diagnostics for the file.

## Bindings

```mg,fragment
let x = 10
const limit = 100
let a, b = pair()
```

`let` creates a mutable binding. `const` creates a binding that cannot be reassigned; assigning to it is a compile error. `let a, b = pair()` binds the values a function returns.

Several names or targets take a list of values, one each, or a single call that returns several values:

```mg
let x, y = 1, 2
x, y = y, x            // swaps: every value is computed before any target is assigned
let value, err = find("key")
value, err = find("other")
let first, second = 5  // one value that is not a call: second is null
```

The number of values must match the number of targets, unless there is one value. Targets are variables, fields (`p.x`) and indexes (`a[i]`), assigned from left to right; a target's own expressions, such as the `i` in `a[i]`, are evaluated when that target is assigned, so `i, a[i] = 1, 9` sets `a[1]`. A compound assignment such as `+=` has one target.

Global declarations use `@`:

```mg
let @shared = 1
@shared = 2
```

A bare name that was never declared is a compile error. An `@name` is looked up when the code runs, so an undefined `@name` is a runtime error.

Compound assignment works on names, fields and indexes:

```mg
let score = 10
score += 5
score -= 1
score *= 2
score /= 4
score %= 3
```

## Optional Type Annotations

Annotations are optional and valid in all checking modes:

```mg
let score: number = 10
const name: string = "Ada"

fn add(a: number, b: number): number
    return a + b
end
```

In dynamic mode, annotations do not change what the program does. In `!strict`, they are checked at compile time. Annotations never change the bytecode.

## Type Aliases

Type aliases are static-only:

```mg
type Scores = &<string, number>
type Callback = fn(number): null
type Name = string?
```

`T?` is a type for `T` or `null`, and `geo.Point` is a type that the imported file `geo` exports. See [Static Type Syntax](types.md#static-type-syntax) for all of them.

Data shape aliases describe dict-shaped data:

```mg
type PlayerData = &<
    name: string,
    score: number
>
```

Shapes are open. Extra fields are allowed.

## Extern Declarations

Extern declarations describe host-provided globals for the checker and LSP.

```mg
extern fn read_score(): number
extern fn save_score(score: number): null
extern const MAX_SCORE: number
```

Extern declarations emit no bytecode. The host must provide the actual runtime value.

## Literals

| Value | Syntax |
| --- | --- |
| Number | `42`, `3.14`, `6.02e23`, `0xFF`, `1_000_000` |
| String | `"hello"`, `_"Hello, {name}"` |
| Bool | `true`, `false` |
| Null | `null` |
| Array | `[1, 2, 3]` |
| Dict | `&< name = "Ada", hp = 100 >` |
| Struct literal | `Point { x = 1, y = 2 }` or `Point(1, 2)` |
| Function literal | `fn(x) return x end` |
| Error | `Err("Kind", "message")` |

A number literal is decimal digits with an optional fractional part and an optional exponent (`1e3`, `2.5e-3`, `1E6`), or hexadecimal digits after `0x` (`0xFF`, `0x1f`). A `_` may stand between two digits to group them: `1_000_000`, `0xFF_FF`, `3.141_592`. A literal cannot start or end with `.`, and a letter cannot follow it directly. A hexadecimal literal must be at most 2^53 (`0x20_0000_0000_0000`), the largest whole number a number holds exactly, and a decimal literal must be below about `1.8e308`. A negative number is a minus sign applied to a literal.

Every list in brackets may end with a comma: array and dict literals, struct literals, call arguments, parameters, enum variants, and the lists in types.

```mg
let colors = [
    "red",
    "green",
]
```

### Strings and Escapes

A string literal may span several lines. These escapes work in every string literal:

| Escape | Meaning |
| --- | --- |
| `\n` | newline |
| `\t` | tab |
| `\r` | carriage return |
| `\0` | NUL byte |
| `\\` | backslash |
| `\"` | double quote |

A backslash at the end of a line joins the next line to this one; neither the backslash nor the line break is part of the string.

Inside an interpolated string `_"..."`, `{expression}` inserts a value, and `\{` and `\}` write literal braces. In a plain string, `{` and `}` are ordinary characters.

```mg
let name = "Ada"
print("tab:\there")
print(_"Hello, {name}! Braces: \{ \}")
```

Any other escape, such as `\d`, is a compile error. Write Windows paths with `/` or with `\\`.

## Operators

```text
+  -  *  /  %                  // arithmetic
==  !=  <  >  <=  >=           // comparison
and  or  not  !                // logical
..  ..=                        // ranges in a for loop
?                              // fallible propagation
+=  -=  *=  /=  %=             // compound assignment
```

- `+` adds two numbers or joins two strings. A number and a string do not mix: `"n" + 1` is a runtime error, so convert with `tostring` or use an interpolated string.
- `%` is truncated modulo: the result has the sign of the dividend. `-7 % 3` is `-1`, and `7 % -3` is `1` (Lua and Python give `2` and `-2`).
- Division by zero is not an error: `1 / 0` is `inf`, `-1 / 0` is `-inf`, `0 / 0` is `nan`, and `x % 0` is `nan`.
- `<`, `<=`, `>` and `>=` compare two numbers or two strings. Strings are compared byte by byte, so `"Z" < "a"` and `"10" < "9"`. Any other pair, such as a string and a number, is a runtime error.
- `0` and `-0` are equal and both print as `0`.
- `nan` equals nothing, not even itself: `nan == nan` is `false` and `nan != nan` is `true`, as in IEEE 754 floating point. `array.contains` and `array.index_of` never find it.
- Only `false` and `null` are false in a condition. `0`, `""` and `[]` are true.
- There are no bitwise operators, no exponent operator and no integer division operator. `//` always starts a comment.

## Control Flow

```mg
if x > 5 then
    print("big")
elseif x > 0 then
    print("small")
else
    print("zero")
end
```

```mg,fragment
while count < 10
    count += 1
end
```

`while` checks its condition before every iteration and stops when it is false or `null`.

```mg,fragment
loop
    if done then
        break
    end
end
```

`loop` runs until a `break`. `break` leaves the innermost loop and `continue` starts its next iteration; in a `while` loop, that checks the condition again.

### Range Loops

```mg
for i in 0..10
    print(i)
end

for i in 0..=10
    print(i)
end
```

`0..10` counts from 0 up to 9, and `0..=10` includes 10. A range can only follow `in` in a `for` loop; anywhere else it is a compile error. A range loop has exactly one variable.

The numbers of a range must be from `-9007199254740991` to `9007199254740991` (2^53 - 1), since past that adding 1 does not always give the next number. Anything else is a runtime error, except that a range may end at infinity: `0..math.huge` counts until the loop is left.

```mg
for i in 0..10 step 2
    print(i)        // 0, 2, 4, 6, 8
end

for i in 10..=0 step -5
    print(i)        // 10, 5, 0
end

for x in 0..=1 step 0.25
    print(x)        // 0, 0.25, 0.5, 0.75, 1
end
```

`step` sets how much the variable changes each time. It can be negative, to count down, or a fraction. A range that goes the other way from its step runs no times, and a step of `0` or `nan` is a runtime error, as is a step too small to count with numbers as large as the range's. `step` is a keyword only on the line of the range; anywhere else it is an ordinary name.

With a fractional step, each value is worked out from its position, as the start plus a whole number of steps, so rounding does not add up: `0..1 step 0.1` runs 10 times and `0..=1 step 0.1` runs 11 times, ending at exactly `1`.

The body can set the loop variable, and the loop counts on from the value it was given. Setting it to anything but a number is a runtime error.

### Collection Loops

```mg,fragment
for item in items
    print(item)
end

for i, item in items
    print(i, item)
end

for key in settings
    print(key)
end

for key, value in settings
    print(key, value)
end
```

Over an array, one variable gets each item, and two variables get the zero-based index and the item. Over a dict, one variable gets each key, and two get the key and the value, in insertion order. Looping over anything else is a runtime error.

The body of a loop over a dict can change values and delete keys. Adding a key is a runtime error, since the loop could not tell whether to visit it; loop over `dict.keys(d)` to add some.

In every kind of loop, each iteration has its own variables, the loop's and the body's: a closure made in the body keeps the values of the iteration that made it.

```mg
let getters = []
for i in 0..3
    push(getters, fn() return i end)
end
print(getters[0](), getters[2]())   // 0 2
```

## Functions

```mg
fn add(a, b)
    return a + b
end
```

With optional annotations:

```mg
fn divide(a: number, b: number): number
    return a / b
end
```

Methods attach to a struct name:

```mg
fn Player.move(self, nx, ny)
    self.x = nx
    self.y = ny
end
```

A function can return several values with `return a, b`. When such a call is an argument to another call, only its first value is passed. Two parameters of a function cannot have the same name.

## Arrays

Arrays use `[]`.

```mg
let arr = [1, 2, 3]
arr[0]
arr[0]?
push(arr, 4)
array.pop(arr)
```

Indexes are zero-based whole numbers. Reading past the end gives `null`; `arr[i]?` fails with an `IndexError` instead. Assigning past the end fills the gap with `null`. An index that is not a whole number, such as `1.5`, reads as `null`, fails with `?`, and cannot be assigned to.

## Dicts

Dict literals use `&< ... >`. A lookup puts the key in brackets, or names it after a dot:

```mg
let d = &< a = 1, b = 2 >
let key = "b"
d["a"]
d[key]
d.a
d["a"]?
d.a?
d["c"] = 3
d.c = 3
```

`d["a"]` and `d.a` look up the same key. A missing key reads as `null`; `d[key]?` and `d.a?` fail with a `KeyError` instead.

### Dict Keys

A key can be any value except `null` and `nan`. Two keys are the same key exactly when `==` says they are equal:

- numbers by value: `1`, `1.0` and `1e0` are one key, and so are `0` and `-0`;
- strings by their contents;
- `true` and `false` by value;
- arrays, dicts, structs, functions and other objects by identity, so two arrays with the same items are two different keys.

`1`, `"1"` and `true` are three different keys. A dict literal names a key with a name, a string, a number (a negative one too), `true` or `false`; any other key is set with `d[key] = value`:

```mg
let names = &< 1 = "one", 2 = "two", true = "yes" >
let p = Point { x = 1, y = 2 }
let seen = &< >
seen[p] = true
```

Storing a `null` or `nan` key is a runtime error, and looking one up finds nothing. Keys keep the order they were added in, and `for key, value in d` gives each key with its own type.

### Angle-Bracket Lookup

`d<key>` is the same lookup as `d[key]`:

```mg
let d = &< a = 1, b = 2 >
let key = "b"
d<"a">
d<key>
d<("a")>
d<"a">?
d<"c"> = 3
```

`expr<KEY>` is a dict lookup when `KEY` is one operand followed directly by `>`. An operand is:

- a name, string, interpolated string, number, `true`, `false`, `null` or `@global`;
- optionally followed by any chain of `.name`, `[...]`, `(...)` or another `<operand>`;
- or any expression in parentheses.

Otherwise `<` means less-than. A key that is an expression needs parentheses: `d<(prefix + "name")>`. Without them, as in `d<prefix + "name">`, the compiler reports an error. A chain like `a < b > c` reads as the lookup `a<b>`; write `a < b and b > c` for two comparisons. `&<` only starts a dict literal.

## Structs

Struct declarations list field names, optionally with types, and end with `end`:

```mg
struct Point
    x: number
    y
end
```

Construction:

```mg
let p = Point(1, 2)
let q = Point { x = 1, y = 2 }
```

A field that gets no value is `null`. More values than fields is a runtime error, and naming a field twice is a compile error.

Field access:

```mg
p.x
p.x = 10
```

Writing a field the struct does not declare is a runtime error. Only structs and dicts have fields: reading a field of any other value gives `null`, and writing one is a runtime error.

## Modules

```mg
import "math_utils"
import "math_utils" as math_utils

export fn add(a, b)
    return a + b
end
```

An import gives the module's export dict. Without `as`, the name is the file name without its directory and extension. Import paths use `/`; a backslash in an import path is a compile error. See [Modules](../language/09-modules.md) for how paths are found.

## Fallible Propagation

```mg
fn get_value(dict, key)
    return dict[key]?
end
```

`?` works on:

```mg,fragment
dict[key]?
dict.key?
dict<key>?
array[index]?
string[index]?
fallible_call()?
```

`dict.key?` is the same lookup as `dict["key"]?`. On a struct, `p.field?` fails with a `FieldError` when the struct has no such field.

On success it gives the value. On failure:

- inside `try`, it jumps to `catch`;
- inside a function, it returns `null, err` from the function;
- in top-level code, it reports the error and stops the script with exit code 70, like an uncaught runtime error.

## Try/Catch

```mg,fragment
try
    let port = dict.require(config, "port")?
    print(port)
catch err
    print(err.report)
end
```

Without `catch`, `try` is an expression that gives the value and the error:

```mg,fragment
let port, err = try
    dict.require(config, "port")?
end
```

## Defer

```mg,fragment
defer cleanup()
```

A deferred call runs when the block it appears in ends, including through `return`, `break` or `continue`. Several deferred calls run in reverse order. They do not run when a runtime error stops the script.

- The call, with its arguments, is evaluated when the block ends. It sees the names declared before the `defer`, with the values they have by then.
- The values of a `return` are fixed before the deferred calls run, so a deferred call cannot change them.
- A `?` is allowed, as in `defer fs.remove(path)?`. When it fails, the other deferred calls still run, and then the error goes to the `catch` around the `defer`, or the function returns `null` and the error. If the block is being left because of another error, that one is kept.

## Enums

```mg
enum Status { Ok, Error, Pending }
let s = Status.Ok
```

An enum is a read-only dict of numbers counting from 0: `Status.Ok` is `0` and `Status["Pending"]` is `2`.

- A variant named by a constant (`Status.Ok`, `Status["Ok"]` or `Status<"Ok">`, with or without `?`) compiles to its number. Naming a variant the enum does not have is a compile error.
- Assigning to an enum, as in `Status.Ok = 5` or `Status[name] = 5`, is a compile error. A write through another variable, or through `dict.set`, `dict.delete`, `dict.clear` or `dict.merge`, is a runtime error.
- A key known only at run time (`Status[name]`) is an ordinary lookup: `null` when the enum does not have it.
- Variants are plain numbers, so variants of two enums compare by number.
- Listing a variant twice is a compile error.

## Limits

| Limit | Maximum |
| --- | --- |
| Registers (locals and temporaries) in one function | 256 |
| Captured variables in one function | 256 |
| Constants in one function | 65,536 |
| Arguments in a call | 255 (254 for a method call) |
| Values a function returns | 255 |
| Fields in a struct | 255 |
| Nested calls | 10,000, then a stack overflow error |
| Coroutines resumed inside each other | 100, then a `StateError` |
| Levels of nested code (blocks, functions, brackets, unary operators, types) | 200 |
| Files importing each other in a chain | 200 |
| Instructions an `if`, loop or error check can jump over | 32,767 |
| String length | 2,147,483,647 bytes |

Numbers are 64-bit floating point, so whole numbers are exact up to 2^53. Going past a compile-time limit is a compile error that names it. When code hits one, move part of it into a function.
