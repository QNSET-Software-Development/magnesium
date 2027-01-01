// array.sort sorts in place and returns the array.
let numbers = [3, 1, 2.5, -1, 0 / 0, 7, 1, -1 / 0]
let result = array.sort(numbers)
print(numbers, result == numbers)
print(array.sort(["pear", "Fig", "apple", "", "app"]))
print(array.sort([]), array.sort([5]), array.sort([2, 1]))

// With a function: true when the first item goes first
print(array.sort([1, 3, 2], fn(a, b) return a > b end))
struct Person
    name
    age
end
let people = [Person("Ada", 36), Person("Bo", 20), Person("Cy", 36), Person("Di", 20)]
array.sort(people, fn(a, b) return a.age < b.age end)
for person in people
    print(person.name, person.age)
end

// Every length around the size of a run, against a slow sort
fn slow_sort(items)
    let out = []
    for item in items
        let at = len(out)
        while at > 0 and item < out[at - 1]
            at -= 1
        end
        array.insert(out, at + 1, item)
    end
    return out
end
math.randomseed(11)
let wrong = 0
for n in 0..60
    let items = []
    for i in 0..n
        array.push(items, math.random(1, 20))
    end
    let expected = slow_sort(items)
    let by_function = array.sort(array.slice(items, 0), fn(a, b) let made = [a, b] return a < b end)
    array.sort(items)
    for i in 0..n
        if items[i] != expected[i] or by_function[i] != expected[i] then wrong += 1 end
    end
end
print("wrong:", wrong)

// Equal items keep their order
let pairs = []
for i in 0..500
    array.push(pairs, [math.random(1, 9), i])
end
array.sort(pairs, fn(a, b) return a[0] < b[0] end)
let stable = true
for i in 1..500
    let a = pairs[i - 1]
    let b = pairs[i]
    if a[0] > b[0] or (a[0] == b[0] and a[1] > b[1]) then stable = false end
end
print("stable:", stable)

// A function that calls array.sort itself
print(array.sort([[2, 1], [1, 9], [0, 5]], fn(a, b) return array.sort(a)[0] < array.sort(b)[0] end))

fn attempt(code)
    let value, err = coroutine.resume(coroutine.create(code))
    print(err.message)
end
let items = [3, 2, 1]
attempt(fn() array.sort([1, "a"]) end)
attempt(fn() array.sort(["a", null]) end)
attempt(fn() array.sort([[1], [2]]) end)
attempt(fn() array.sort("text") end)
attempt(fn() array.sort(items, 5) end)
attempt(fn() array.sort(items, fn(a, b) return a - b end) end)
attempt(fn() array.sort(items, fn(a) return true end) end)
attempt(fn() array.sort(items, fn(a, b) return a.size < null end) end)
attempt(fn() array.sort(items, fn(a, b) array.push(items, 0) return true end) end)
print(array.slice(items, 0, 3))
