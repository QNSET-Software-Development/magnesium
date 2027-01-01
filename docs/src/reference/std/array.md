# array

Array manipulation functions. Arrays are zero-indexed.

`array.get`, `array.at`, `array.slice` and direct `arr[index]` access use Magnesium's zero-based indexing. `array.insert` and `array.remove` take one-based positions, like the Lua functions they are modelled on.

## array.new()

Create an empty array.

```magnesium
let items = array.new()
push(items, 1)
print(len(items))  // 1
```

## array.len(arr)

Return the number of elements. Same as the global `len`.

```magnesium
print(array.len([1, 2, 3]))  // 3
```

## array.push(arr, val) / array.pop(arr)

Append to the end (returning `null`), or remove and return the last element. `array.pop` of an empty array returns `null`.

```magnesium
let items = [1, 2]
array.push(items, 3)          // [1, 2, 3]
let last = array.pop(items)   // 3, items = [1, 2]
```

## array.insert(arr, i, val) / array.insert(arr, val)

Insert `val` at one-based position `i`, shifting later elements right. A position before the start inserts at the front, and one past the end appends. With two arguments, `val` is appended. Returns `null`.

```magnesium
let items = ["a", "c"]
array.insert(items, 2, "b")  // ["a", "b", "c"]
array.insert(items, "d")     // ["a", "b", "c", "d"]
```

## array.remove(arr, i) / array.remove(arr)

Remove and return the element at one-based position `i`, shifting later elements left. With one argument it removes the last element. A position out of range returns `null` and removes nothing.

```magnesium
let items = ["a", "b", "c"]
let removed = array.remove(items, 2)  // "b", items = ["a", "c"]
let last = array.remove(items)        // "c", items = ["a"]
```

## array.get(arr, index) / array.at(arr, index)

Get the element at zero-based `index`. A negative index counts from the end, so `-1` is the last element. Out of range it returns `null`, and with `?` it fails with an `IndexError`.

```magnesium
let items = [10, 20, 30]
let val = array.get(items, 1)?
print(val)                    // 20
print(array.get(items, -1))   // 30
```

## array.clear(arr)

Remove all elements. Returns `null`.

```magnesium
let items = [1, 2, 3]
array.clear(items)
print(len(items))  // 0
```

## array.contains(arr, value)

Return `true` if `arr` contains `value`.

```magnesium
print(array.contains([1, 2, 3], 2))  // true
print(array.contains([1, 2, 3], 5))  // false
```

## array.index_of(arr, value)

Return the zero-based index of the first occurrence, or `null` if not found.

```magnesium
print(array.index_of(["a", "b", "c"], "b"))  // 1
print(array.index_of(["a", "b", "c"], "z"))  // null
```

## array.first(arr) / array.last(arr)

Return the first or last element, or `null` if the array is empty.

```magnesium
let items = [10, 20, 30]
print(array.first(items))  // 10
print(array.last(items))   // 30
```

## array.extend(arr, other)

Append all elements from `other` to `arr`. Returns the modified `arr`.

```magnesium
let a = [1, 2]
let b = [3, 4]
array.extend(a, b)
print(a)  // [1, 2, 3, 4]
```

## array.slice(arr, start, end?)

Return a new array with elements from zero-based `start` to `end` (exclusive). `end` defaults to the end of the array, and a negative `start` counts from the end. A range past the end is cut to the array, and an empty range gives `[]`.

```magnesium
let items = [10, 20, 30, 40, 50]
print(array.slice(items, 1, 3))   // [20, 30]
print(array.slice(items, 2))      // [30, 40, 50]
print(array.slice(items, -2))     // [40, 50]
```

## array.sort(arr, before?)

Sort `arr` in place and return it. Without a function, the items must be all numbers or all strings: numbers go from low to high, with `nan` last, and strings are ordered byte by byte, as `<` orders them.

```magnesium
print(array.sort([3, 1, 2]))             // [1, 2, 3]
print(array.sort(["pear", "fig", "kiwi"]))  // ["fig", "kiwi", "pear"]
```

`before(a, b)` is called with two items and returns `true` when `a` goes before `b`. It must return `true` or `false`. Items for which neither goes first keep their order.

```magnesium
struct Player
    name
    score
end
let players = [Player("Ada", 30), Player("Bo", 50), Player("Cy", 30)]
array.sort(players, fn(a, b) return a.score > b.score end)
for player in players
    print(player.name)   // Bo, Ada, Cy
end
```

The function must not change the length of the array.
