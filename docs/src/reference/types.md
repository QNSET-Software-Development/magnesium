# Types Reference

Magnesium is dynamically typed at runtime. Values carry their runtime kind, and normal scripts do not have to write type annotations.

Optional static types exist for tooling and strict checking. They are parsed in every mode, but they never change what a program does or the bytecode it compiles to.

## Runtime Values

### Number

Whole numbers and fractions are both `number`.

```mg
let n = 42
let pi = 3.14159
let big = 1_000_000
let mask = 0xFF
let tiny = 2.5e-3
```

See [Literals](syntax.md#literals) for every way to write a number. Numbers are 64-bit floating point, so whole numbers are exact up to 2^53. The VM keeps some whole numbers, such as loop indexes and the results of adding, subtracting or multiplying them, in a faster 32-bit form, but scripts cannot tell the difference. Division by zero gives `inf`, `-inf` or `nan` rather than an error.

### String

Strings use double quotes and are immutable. See [Strings and Escapes](syntax.md#strings-and-escapes) for escapes such as `\n`.

```mg
let s = "hello"
let msg = _"Hello, {name}!"
```

Use `+` to join strings. It does not convert numbers, so use `tostring` or interpolation:

```mg,fragment
print("hp: " + tostring(hp))
print(_"hp: {hp}")
```

### Bool

Boolean values are `true` and `false`.

```mg
let ready = true
```

Only `false` and `null` are false in a condition. `0`, `""` and empty collections are true.

### Null

`null` means no useful value.

```mg
let data = null
```

Functions that do not return a meaningful value return `null`.

### Array

Arrays are ordered, mutable, and zero-indexed with `[]`.

```mg
let items = ["a", "b", "c"]
print(items[0])      // a
push(items, "d")
print(len(items))    // 4
```

Use arrays when order matters.

### Dict

Dicts are dynamic key-value maps. Dict literals use `&< >`.

```mg
let settings = &< width = 1280, height = 720 >
print(settings["width"])
settings["fullscreen"] = true
```

Identifier-style literal keys become string keys:

```mg
let player = &< name = "Ada", hp = 100 >
print(player.name)
```

`dict["key"]` and `dict.key` look up the same key. A key can be any value but `null` and `nan`, so numbers, booleans and structs work as keys too (see [Dict Keys](syntax.md#dict-keys)):

```mg
let names = &< 1 = "one", 2 = "two" >
print(names[2])
```

A missing key reads as `null`. The angle-bracket form `dict<"key">` is the same lookup; see [Angle-Bracket Lookup](syntax.md#angle-bracket-lookup) for its rules.

Magnesium does not have a public Lua-style table type. Use arrays, dicts, and structs directly.

### Struct

Structs are named fixed-field records owned by Magnesium code.

```mg
struct Point
    x
    y
end

let p = Point { x = 1, y = 2 }
print(p.x)
```

Structs are better than dicts when the fields are known by the program. Writing a field the struct does not declare is a runtime error.

### Function

Functions are first-class callable values.

```mg
fn add(a, b)
    return a + b
end

let f = add
print(f(2, 3))
```

Functions can return multiple values:

```mg
fn pair()
    return "left", "right"
end

let a, b = pair()
```

### Error

Recoverable errors are structured values.

```mg
let err = Err("KeyError", "Key not found: name", "Check dict.has first.")
print(err.kind)
print(err.message)
print(err.hint)
print(err.report)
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

`print(err)` and `tostring(err)` give the report. Use `?` with fallible calls and lookups when you want to propagate `null, err`.

## Static Type Modes

A file has one of three checking modes:

| Directive | Meaning |
| --- | --- |
| no directive | Dynamic mode. Type annotations parse, but no type diagnostics are reported by default. |
| `!strict` | Types are checked at compile time. A type error stops compilation (exit code 65 from the command line). |
| `!nocheck` | Static diagnostics are suppressed even if tooling or the host asks for checking. |

The directive must be written directly, not as a comment:

```mg
!strict
```

Do not write `--!strict`.

## Optional Annotations

Annotations are always optional:

```mg
let score: number = 10
const name: string = "Ada"

fn add(a: number, b: number): number
    return a + b
end
```

In dynamic mode, these annotations are metadata only. In `!strict`, a mismatch is a compile error:

```text
error: This value is a string, but the variable is declared as a number.
 --> typed.mg:3:21
  |
3 | let score: number = "ten"
  |                     ^^^^^ this is a string
```

## Static Type Syntax

Primitive static types:

```mg,fragment
number
string
bool
null
any
unknown
```

Array types:

```mg
let scores: [number] = [10, 20, 30]
```

Dict types:

```mg
let prices: &<string, number> = &<
    apple = 2,
    banana = 3
>
```

Function types:

```mg
type ScoreCallback = fn(number): null
```

`null` is the return type for functions with no useful result.

## `any` And `unknown`

`any` is an escape hatch. It can be used as anything.

```mg,fragment
let value: any = read_value()
value + 1        // allowed in strict mode
value()          // allowed in strict mode
```

`unknown` is safe opaque data. Anything can be assigned to `unknown`, but strict mode will not let you use it as a number, string, function, array, or dict without first converting or checking it.

```mg,fragment
let value: unknown = read_value()
value + 1        // strict error
value()          // strict error
```

## Data Shape Aliases

Data shape aliases describe dict-shaped data. They are static-only and do not create structs, classes, objects, or tables.

```mg
type PlayerData = &<
    name: string,
    score: number
>

let player: PlayerData = &<
    name = "Ada",
    score = 10,
    level = 2
>
```

Shapes are open by default. Required fields must exist, but a value may carry extra fields. This matches dynamic data from config files, parsed payloads, and host APIs. In `!strict`, reading a field the shape does not declare, such as `player.level` above, is a type error.

Use a struct instead when Magnesium owns the fixed runtime record:

```mg
struct Player
    name
    score
end
```

## Extern Declarations

`extern` declares host-provided symbols for the checker and LSP.

```mg
extern fn read_score(): number
extern fn save_score(score: number): null
extern const MAX_SCORE: number
```

Extern declarations emit no bytecode and do not create runtime values. The host must register or set the matching global before the script uses it.

## Runtime Type Inspection

Use the built-in `type(value)` when runtime logic needs to branch by value kind:

```mg
print(type(42))       // number
print(type("hi"))     // string
print(type([]))       // array
print(type(&<>))      // dict
```

| `type()` result | Values |
| --- | --- |
| `number` | numbers |
| `string` | strings |
| `bool` | `true`, `false` |
| `null` | `null` |
| `array` | arrays |
| `dict` | dicts, enums, module exports |
| `function` | functions and closures written in Magnesium |
| `native` | built-in and host-registered functions, such as `print` |
| `ffi` | functions bound from C with `__ffi_bind` or a header import |
| `native_handle` | host objects with methods |
| `struct` | a struct declaration, such as `Point` |
| `instance` | a struct value, such as `Point(1, 2)` |
| `error` | error values |
| `vm_task` | handles from `vm.spawn` |
| `coroutine` | coroutines |
