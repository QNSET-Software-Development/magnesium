# Collections

## Array

Ordered list. Zero-indexed.

```magnesium
let fruits = ["apple", "banana", "cherry"]
print(fruits[0])     // apple
print(fruits[1])     // banana
print(len(fruits))   // 3

push(fruits, "date")
print(len(fruits))   // 4
```

Iterate:
```magnesium
for fruit in fruits
    print(fruit)
end

for i, fruit in fruits
    print(i, fruit)   // 0 apple, 1 banana, ...
end
```

Start empty:
```magnesium
let scores = []
push(scores, 10)
push(scores, 20)
```

Sort in place, from low to high or with a function that says which item goes first:
```magnesium
let points = [30, 10, 20]
array.sort(points)
print(points)         // [10, 20, 30]

array.sort(points, fn(a, b) return a > b end)
print(points)         // [30, 20, 10]
```

### Array Lookup

Plain array lookup returns `null` if the index is out of range, negative included:

```magnesium
let items = ["a", "b"]
print(items[10])       // null
```

Use `?` when the current function should return an error instead:

```magnesium
fn second(items)
    return items[1]?
end
```

The standard library also has fallible helpers that compose with `?`:

```magnesium
fn second(items)
    return array.get(items, 1)?
end
```

## Dict

Dynamic key-value lookup. Keys are usually strings, but any value except `null` and `nan` can be a key, such as a number, `true` or a struct (see [Dict Keys](../reference/syntax.md#dict-keys)).

```magnesium
let config = &< host = "localhost", port = 8080, debug = true >
print(config["host"])     // localhost
print(config.port)        // 8080
```

Set a value:
```magnesium
config.port = 3000
```

`config["port"]` and `config.port` read and write the same entry. The brackets work with any key, including keys that are not valid names and keys that are not strings.

### Dict Lookup

Plain dict lookup returns `null` when the key is missing:

```magnesium
let player = &< name = "Ada" >
print(player.level)     // null
```

Use `?` when missing keys are errors:

```magnesium
fn require_name(player)
    return player.name?
end
```

If the key exists, the value is returned. If it does not, the current function returns `null, err`.

For dictionary-heavy code, `dict.require` is often clearer:

```magnesium
fn require_name(player)
    return dict.require(player, "name")?
end
```

### Why `&<>`?

![Flow is concerned](../assets/images/FlowAngry.png)

`<` and `>` are also comparison operators, so a dict literal starts with `&<`, which nothing else uses.

### Angle-Bracket Lookup

Scripts written for earlier versions often look keys up with angle brackets: `config<"host">` is the same lookup as `config["host"]`, and it still works.

It is told apart from a comparison by what sits between the brackets. When it is a single value, a name, string, number or `@global`, perhaps followed by `.field`, `[index]`, a call or another lookup, and a `>` comes right after, it is a lookup. Otherwise `<` means less-than. A key that is an expression needs parentheses:

```magnesium
let prefix = "ho"
print(config<(prefix + "st")>)   // localhost
print(config[prefix + "st"])     // localhost
```

Without the parentheses, `config<prefix + "st">` is a compile error. And `a < b > c` reads as the lookup `a<b>`; write two comparisons as `a < b and b > c`.

Magnesium does not expose a public table type. Arrays, dicts, and structs are different data containers because that keeps scripts data-oriented and keeps tooling precise.

## Struct

Blueprint for a custom data type.

```magnesium
struct Player
    x
    y
    name
end

let p = Player { x = 10, y = 20, name = "Alice" }
print(p.x)       // 10
print(p.name)    // Alice
```

### Methods

```magnesium
fn Player.move(self, nx, ny)
    self.x = nx
    self.y = ny
end

fn Player.say_name(self)
    print(_"I am {self.name}")
end

p.say_name()
p.move(50, 50)
```

`self` is passed automatically when calling `p.move(...)`.

A struct has exactly the fields it declares. Setting a field it does not declare, such as `p.speed = 3`, stops the program with an error, which catches typos in field names. Only structs and dicts have fields: reading `.anything` on an array, string or number gives `null`, and setting one is an error.

## Dict vs Struct

![Flow is happy](../assets/images/FlowHappy.png)

| | Dict `&<>` | Struct |
|---|---|---|
| Keys | Any value but `null` and `nan` | Field name |
| Known at compile | No | Yes |
| Performance | Hash lookup | Direct offset |
| Use for | Dynamic data | Fixed shapes |

Optional data shape aliases can describe dict-shaped data in `!strict` files:

```magnesium
!strict

type PlayerData = &<
    name: string,
    score: number
>

let data: PlayerData = &<
    name = "Ada",
    score = 10,
    level = 2
>
```

This is still a dict at runtime. The alias is static metadata for diagnostics and editor support. Values may carry extra fields such as `level`, but in `!strict` code, reading one the alias does not declare, like `data.level`, is a type error.

## Enums

Enums are named sets of variants:

```magnesium
enum Direction { Up, Down, Left, Right }

let dir = Direction.Left
print(dir)                 // 2
print(Direction["Up"])     // 0
```

An enum is a read-only dict that numbers its variants from 0, so `Direction.Up` is `0` and `Direction.Left` is `2`. Use enums when a value should come from a small known set.

The compiler replaces `Direction.Left` and `Direction["Left"]` with the number, so a misspelled variant such as `Direction.Lfet` is a compile error instead of `null`. Assigning to an enum is a compile error too, and a write the compiler cannot see, through another variable or a function such as `dict.set`, is a runtime error. A key known only when the code runs, as in `Direction[name]`, is looked up then and gives `null` for a name the enum does not have. Enums print and iterate like any dict, and `dict.clone` gives a copy that can change.

## Choosing a Collection

Use an array when order matters and indexes are natural:

```magnesium
let inventory = ["key", "map", "coin"]
```

Use a dict when keys come from data:

```magnesium
let settings = &< width = 1280, height = 720 >
```

Use a struct when the shape is known by the program:

```magnesium
struct Vec2
    x
    y
end
```

## Try It

1. Array of 5 numbers. Print the sum.
2. Dict with your name, age, favorite color. Print each.
3. `Book` struct with `title`, `author`, `pages`. Make one and print it.
4. Add a `Book.describe` method.

→ [Error Handling](08-error-handling.md)
