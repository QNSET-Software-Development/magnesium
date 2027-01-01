# Doing Things Over and Over

## Loop

Repeat until `break`:

```magnesium
let count = 0

loop
    print(count)
    count = count + 1
    if count >= 5 then
        break
    end
end
```

Output: `0` `1` `2` `3` `4`

![Flow is concerned](../assets/images/FlowAngry.png)

Always ensure a loop can exit. Forgetting `break` creates an infinite loop.

## While Loop

Repeat while a condition holds:

```magnesium
let count = 0

while count < 5
    print(count)
    count = count + 1
end
```

Output: `0` `1` `2` `3` `4`

`while` checks the condition before every round, so if it is false at the start, the body never runs.

## For Loop

Count from A to B:

```magnesium
for i in 1..5
    print(i)
end
```

Output: `1` `2` `3` `4`

![Flow is happy](../assets/images/FlowHappy.png)

`..` is exclusive (does not include the upper bound). `..=` is inclusive:

```magnesium
for i in 1..=5
    print(i)
end
```

Output: `1` `2` `3` `4` `5`

| Operator | Meaning |
|----------|---------|
| `..` | Up to but not including |
| `..=` | Up to and including |

Add `step` to count by something other than 1. A negative step counts down:

```magnesium
for i in 0..=10 step 5
    print(i)
end

for i in 3..=1 step -1
    print(i)
end
```

Output: `0` `5` `10`, then `3` `2` `1`

## Iterate an Array

```magnesium
let fruits = ["apple", "banana", "cherry"]

for fruit in fruits
    print(fruit)
end
```

Output: `apple` `banana` `cherry`

Use two loop variables to get each item's position too. Positions start at 0:

```magnesium
for i, fruit in fruits
    print(tostring(i) + ": " + fruit)
end
```

Output: `0: apple` `1: banana` `2: cherry`

## Iterate a Dict

Use two loop variables for key and value:

```magnesium
let scores = &< Ada = 10, Grace = 12 >

for name, score in scores
    print(name + ": " + tostring(score))
end
```

With one loop variable, you get just the keys. Keys come out in the order they were added.

The loop can change values and delete keys, but adding a key to the dict it goes through stops the program with an error. To add some, loop over `dict.keys(scores)`.

Dict iteration is useful for dynamic data. If your data has a fixed shape, prefer a struct and direct fields.

A `for ... in` loop only works on arrays and dicts. Looping over a string, a number or `null` stops the program with an error.

## Sum Example

```magnesium
let numbers = [10, 20, 30, 40]
let total = 0

for n in numbers
    total = total + n
end

print(total)  // 100
```

## Nested Loops

```magnesium
for row in 1..=3
    let line = ""
    for col in 1..=4
        line = line + "* "
    end
    print(line)
end
```

Output:
```
* * * *
* * * *
* * * *
```

## When to Use What

| Situation | Use |
|-----------|-----|
| Repeat until condition | `loop` with `break` |
| Repeat while a condition holds | `while condition` |
| Count A to B (exclusive) | `for i in A..B` |
| Count A to B (inclusive) | `for i in A..=B` |
| Count by steps, or down | `for i in A..B step S` |
| Go through a list | `for item in array` |
| Go through a list with positions | `for i, item in array` |
| Go through a dict | `for key, value in dict` |

## Try It

1. Print 1 to 20.
2. Print even numbers 2 to 100, once with `if i % 2 == 0` and once with `step 2`.
3. Array of names. Print "Hello, [name]!" for each.
4. Count down from 10 with `step -1`, then print "Liftoff!".
5. Multiplication table 1-5 (nested loops).

→ [Functions](../language/06-functions.md)
