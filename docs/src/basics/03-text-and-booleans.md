# Text and Booleans

## Strings

A string is text in quotes.

```magnesium
let greeting = "Hello"
print(greeting)
```

### Joining Strings

Use `+`:

```magnesium
let first = "Magnesium"
let last = "Language"
print(first + " " + last)  // Magnesium Language
```

`+` only joins text to text. To add a number to a message, convert it with `tostring`, or use an interpolated string (next section):

```magnesium
let lives = 3
print("Lives: " + tostring(lives))  // Lives: 3
```

Writing `"Lives: " + lives` stops the program with an error.

### Special Characters

A backslash starts an escape, a way to write characters you cannot type directly inside quotes:

| Escape | Meaning |
|--------|---------|
| `\n` | new line |
| `\t` | tab |
| `\"` | a double quote |
| `\\` | a backslash |

```magnesium
print("Line one\nLine two")
print("She said \"hi\"")
```

Any other letter after a backslash is an error, so write a Windows path like `"C:\\games"` or, simpler, `"C:/games"`.

### Interpolated Strings

Prefix with `_` to embed variables:

```magnesium
let name = "Alice"
let msg = _"Hello, {name}!"
print(msg)  // Hello, Alice!
```

```magnesium
let x = 10
let y = 20
print(_"The sum of {x} and {y} is {x + y}")  // The sum of 10 and 20 is 30
```

## Booleans

Two values: `true` and `false`.

```magnesium
let is_raining = true
let is_sunny = false
```

### Comparisons

| Symbol | Meaning |
|--------|---------|
| `==` | Equal to |
| `!=` | Not equal to |
| `<` | Less than |
| `>` | Greater than |
| `<=` | Less than or equal |
| `>=` | Greater than or equal |

```magnesium
let a = 5
let b = 10
print(a == b)  // false
print(a < b)   // true
print(a >= b)  // false
```

`==` and `!=` compare any two values. The other four compare two numbers or two strings. Strings are ordered like words in a dictionary, except that capital letters come before small ones:

```magnesium
print("apple" < "banana")  // true
print("Zoe" < "ada")       // true
```

Comparing a string with a number, as in `"5" < 10`, stops the program with an error.

### Logical Operators

```magnesium
let age = 25
let has_license = true

print(age >= 16 and has_license)  // true
print(age >= 16 or false)         // true
print(not has_license)            // false
```

## Null

`null` means "no value".

```magnesium
let enemy = null
print(enemy)  // null
```

`null` is also the default result for plain missing lookups:

```magnesium
let player = &< name = "Ada" >
print(player["level"])     // null
```

Later, the error-handling chapter shows how to use `?` when a missing lookup should become an error.

![Flow is happy](../assets/images/FlowHappy.png)

## Common Mistakes

![Flow is concerned](../assets/images/FlowAngry.png)

| Wrong | Right |
|-------|-------|
| `=` for comparison | `==` for comparison |
| `x = 5` (assignment) | `x == 5` (ask if equal) |

## Truthiness

Conditions use truthiness:

```magnesium
if null then
    print("does not run")
end

if false then
    print("does not run")
end

if "hello" then
    print("strings are truthy")
end
```

`false` and `null` are falsey. Every other value is truthy, including `0`, the empty string `""` and an empty array.

## Try It

1. Join two strings with a space.
2. Use `_"..."` with variables.
3. What is `5 == 5`? `5 == 6`?
4. Create `temperature = 75`. Print whether it's hot (`> 80`), cold (`< 60`), or neither.

→ [Making Decisions](04-making-decisions.md)
