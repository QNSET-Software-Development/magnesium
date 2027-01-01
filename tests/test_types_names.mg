!strict
// The names of enums and of the kinds of values are types.
enum Color { Red, Green }
let color: Color = Color.Red
color = Color.Green
print(color + 1)
fn next_color(from: Color): Color
    return (from + 1) % 2
end
print(next_color(color))
fn local_enum(): number
    enum Size { Small, Large }
    type Sizes = [Size]
    let sizes: Sizes = [Size.Small, Size.Large]
    return sizes[1]
end
print(local_enum())

let items: array = [1, "two"]
push(items, true)
items[0] = "one"
let settings: dict = &< a = 1, 2 = "b" >
print(items[0], settings[2])
fn each(of: array, action: function): null
    for item in of
        action(item)
    end
end
each(items, print)
each([3], fn(n) print(n * 2) end)
let problem: error = Err("KeyError", "No such key", "Check it first.")
print(problem.kind + ": " + problem.message, problem.hint, problem.line)
fn describe(err: error?): string
    if err == null then return "fine" end
    return err.message
end
print(describe(null), describe(problem))
