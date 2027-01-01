# Functions

A function is a reusable block of code.

## Define and Call

```magnesium
fn greet()
    print("Hello!")
end

greet()
greet()
```

Output: `Hello!` `Hello!`

## Parameters

```magnesium
fn greet(name)
    print("Hello, " + name + "!")
end

greet("Alice")
greet("Bob")
```

Output: `Hello, Alice!` `Hello, Bob!`

## Multiple Parameters

```magnesium
fn describe_pet(name, species, age)
    print(_"I have a {species} named {name} who is {age} years old.")
end

describe_pet("Fluffy", "cat", 3)
```

Arguments are evaluated left to right, and each parameter gets the value its argument had at that moment, even if a later argument changes the variable it came from:

```magnesium
let count = 1
fn bump()
    count = 2
    return 0
end
print(count, bump())   // 1  0
```

## Return Values

```magnesium
fn add(a, b)
    return a + b
end

let result = add(3, 5)
print(result)  // 8
```

`return` stops the function and sends a value back.

## Multiple Returns

```magnesium
fn get_info()
    return "Alice", 30
end

let name, age = get_info()
```

Callers can ask for more return values than a function provides. Missing values become `null`:

```magnesium
fn answer()
    return 42
end

let value, err = answer()
print(value)    // 42
print(err)      // null
```

This is useful for `value, err` APIs. Success paths can return only the value, while failure paths return `null, err`.

```magnesium
fn find_player(players, name)
    return players[name]?
end
```

Only the first value travels further when a call is used inside another expression. `print(get_info())` prints only `Alice`, and `return get_info()` returns only `"Alice"`. To pass an error on from a function you call, use `?`, which the [Error Handling](08-error-handling.md) chapter explains.

## Scope

Variables inside a function exist only there:

```magnesium
fn make_message()
    let msg = "Secret"
    print(msg)
end

make_message()
// print(msg)  // ERROR: msg doesn't exist here
```

## Calling Functions Within Functions

```magnesium
fn square(x)
    return x * x
end

fn sum_of_squares(a, b)
    return square(a) + square(b)
end

print(sum_of_squares(3, 4))  // 25
```

## Recursion

A function calling itself:

```magnesium
fn countdown(n)
    if n <= 0 then
        print("Blast off!")
    else
        print(n)
        countdown(n - 1)
    end
end

countdown(5)  // 5 4 3 2 1 Blast off!
```

![Flow is concerned](../assets/images/FlowAngry.png)

Always include a base case (`n <= 0` above). Without it, the function calls itself until the program stops with a stack overflow error, after 10,000 nested calls.

## Functions as Values

```magnesium
fn apply_twice(f, x)
    return f(f(x))
end

fn add_one(n)
    return n + 1
end

print(apply_twice(add_one, 5))  // 7
```

A function can also be written without a name, right where it is needed:

```magnesium
fn map_array(items, transform)
    let result = []
    for item in items
        push(result, transform(item))
    end
    return result
end

let nums = [1, 2, 3]
let doubled = map_array(nums, fn(x) return x * 2 end)
print(doubled)  // [2, 4, 6]
```

## Methods

Methods are functions attached to a struct name:

```magnesium
struct Player
    name
    hp
end

fn Player.damage(self, amount)
    self.hp = self.hp - amount
end

let p = Player { name = "Ada", hp = 100 }
p.damage(25)
print(p.hp)      // 75
```

The method receives `self` automatically when called with dot-call syntax.

## Defer

![Flow is happy](../assets/images/FlowHappy.png)

`defer` schedules a call to run when the current block ends, whether it reaches its end or leaves early through `return`, `break` or `continue`:

```magnesium
fn use_resource()
    let resource = "file"
    defer print("closed " + resource)

    print("using " + resource)
end
```

Several deferred calls run in reverse order, the last one first. They do not run when an error stops the program. Deferred calls are useful for cleanup-style code. Keep deferred work small and predictable.

A deferred call can use the variables declared before it, and reads them when the block ends. The values after `return` are decided first, so a deferred call cannot change them.

When the cleanup itself can fail, add `?`. The function then returns the error, after the other deferred calls have run:

```mg,fragment
fn convert(path)
    defer fs.remove(path + ".tmp")?
    // ...
end
```

## Try It

1. `is_even(n)` - return `true` if even.
2. `max(a, b)` - return the larger number.
3. Recursive `factorial(n)` where `factorial(5)` = 120.
4. A `banner(name)` function that prints:
   ```
   ==============
   Hello, Alice!
   ==============
   ```

→ [Collections](07-collections.md)
