// Mistakes that stop the code instead of giving a wrong result.
fn attempt(name, code)
    let co = coroutine.create(code)
    let value, err = coroutine.resume(co)
    if err then
        print(name + ": " + err.message)
    else
        print(name + ":", value)
    end
end

struct Point
    x
    y
end
struct Empty
end

// More values than fields
attempt("all fields", fn() return Point(1, 2) end)
attempt("fewer values", fn() return Point(1) end)
attempt("too many", fn() return Point(1, 2, 3) end)
attempt("no fields", fn() return Empty(1) end)
attempt("a struct in a variable", fn() let make = Point return make(1, 2, 3) end)
let shapes = &< point = Point >
attempt("a struct in a dict", fn() return shapes.point(1, 2, 3) end)

// Positions are whole numbers
let items = [10, 20, 30]
print(items[1], items[1.0], items[1.5], items[-0.5], items[0 / 0])
print("abc"[1], "abc"[1.5])
let value, err = try items[1.5]? end
print(value, err.kind, err.message)
let char, char_err = try "abc"[0.5]? end
print(char, char_err.kind, char_err.message)
value, err = array.get(items, 0.5)
print(value, err.message)
value, err = string.at("abc", 2.5)
print(value, err.message)
attempt("set at 0.5", fn() items[0.5] = 1 end)
attempt("set past the end", fn() items[7.5] = 1 end)
attempt("string.sub", fn() return string.sub("hello", 1, 5 / 2) end)
attempt("string.repeat", fn() return string.repeat("ab", 2.5) end)
attempt("string.char", fn() return string.char(65.5) end)
attempt("array.slice", fn() return array.slice(items, 0.5) end)
attempt("array.insert", fn() return array.insert(items, 1.5, 0) end)
print(items, string.sub("hello", 1, 6 / 2))

// Bounds of random whole numbers
attempt("a fraction", fn() return math.random(2.5, 3.5) end)
attempt("nan", fn() return math.random(0 / 0) end)
attempt("infinity", fn() return math.random(1, 1 / 0) end)
attempt("too far apart", fn() return math.random(-1.7e308, 1.7e308) end)
for i in 0..200
    let n = math.random(-2, 2)
    if n < -2 or n > 2 or n != math.floor(n) then print("wrong", n) end
end

// A length of something that has none, and adding to something that is no array
let number = 5
let nothing = null
attempt("len", fn() return len(number) end)
attempt("len of null", fn() return len(nothing) end)
attempt("string.len", fn() return string.len([1, 2]) end)
attempt("array.len", fn() return array.len("ab") end)
attempt("dict.len", fn() return dict.len([1]) end)
attempt("two results", fn() let count, problem = array.len(number) return count end)
attempt("len in a sum", fn() let total = 1 total += len(number) return total end)
attempt("len as a value", fn() let measure = len return measure(number) end)
attempt("push", fn() push(number, 1) end)
attempt("push for its value", fn() let result = push(nothing, 1) return result end)
attempt("push as a value", fn() let add = push add("ab", 1) end)
attempt("array.push", fn() array.push(shapes, 1) end)
attempt("task.run", fn() task.run(number) end)
attempt("task.run of a built-in", fn() task.run(print) end)
print(len("abc"), len([1, 2]), len(shapes), string.len("ab"), array.len([1]), dict.len(shapes))
let routine, problem = coroutine.create(print)
print(routine, problem.message)
