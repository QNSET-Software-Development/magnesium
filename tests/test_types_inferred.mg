!strict
// What the checker knows of code without written types must never reject code
// that runs.

// The items of a list or a dict in a variable without a written type can be
// anything, and can change.
let list = []
push(list, 1)
print(list[0] + 1)
list[0] = "one"
print(list[0] + "!")
let count = &< >
for word in ["a", "b", "a"]
    count[word] = (count[word] or 0) + 1
end
print(count.a + 1, count["b"] + 1)
let user = &< age = 5 >
user.name = "Ada"
user[1] = true
print(user.name + "!", user.age + 1, user[1])
let handlers = []
push(handlers, fn(x) return x * 2 end)
print(handlers[0](4))
const grid = [[1], [2]]
grid[0][0] = "x"
print(grid[0][0] + "y")
let picked = len(list) > 5 and [1] or []
push(picked, "z")
print(picked[0] + "y")
fn first(numbers: [number]): number return numbers[0] end
let numbers = [7, 8]
print(first(numbers))

// A value that is one of two types can be used as either.
fn get() return "text" end
let mixed = [1, get()]
print(mixed[1] + "!")
let options = &< size = 1, name = get() >
print(options.name + "!")
print((len("a") and get()) + "!")
print((true and tonumber("3")) + 1)

// A method that is read but not called takes the object as an argument.
struct Point
    x: number
end
fn Point.add(self, n: number): number return self.x + n end
let add = Point(1).add
print(add(Point(2), 3), Point(1).add(3))
let point = Point(5)
print(point["x"] + 1, point<"x"> + 1, point["add"](point, 1))

// A method can be replaced, and so can a function inside another one.
print(point.add(1))
Point.add = fn(self, a, b) return self.x + a + b end
print(point.add(1, 2))
fn replaced()
    fn inner(): number return 1 end
    inner = fn(x: number): string return "got " + tostring(x) end
    return inner(4) + "!"
end
print(replaced())

// The places of an update are read once, also when they hold functions.
let sums = [1, 2]
sums[(fn() sums[0] += 1 return 1 end)()] += 5
print(sums[0], sums[1])
point.x += 1
print(point.x)

// A function that fails returns null and an error, whatever type it returns.
fn divide(a: number, b: number): number
    if b == 0 then return null, Err("MathError", "Division by zero") end
    return a / b
end
fn halves(numbers: [number]): [number]
    let out: [number] = []
    for n in numbers
        let half, err = divide(n, 2)
        if err != null then return null, err end
        push(out, half)
    end
    let none = null
    if len(out) == 0 then return none, Err("ValueError", "Nothing to halve") end
    return out
end
let value, err = divide(1, 0)
print(value, err.kind)
let none, empty = halves([])
print(none, empty.message)
print(len(halves([4, 6])))
