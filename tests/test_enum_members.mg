// Enum members are fixed at compile time: static accesses compile to the
// member's number, and the enum is still a read-only dict at run time.
enum Color { Red, Green, Blue }
enum Size { Small, Large }

// Static access in every form
print(Color.Red, Color<"Green">, Color["Blue"], Color.Blue?)
print(Color.Red == Size.Small, Color.Green + 10)

// The dict itself: printing, type, the dict functions that read
print(Color)
print(type(Color), type(Color.Red))
print(dict.keys(Color), dict.values(Color), dict.has(Color, "Red"), dict.len(Color))

// Dynamic access stays a run-time lookup
let name = "Blue"
let missing = "Purple"
print(Color[name], Color<name>, Color<missing>, dict.get(Color, missing, -1))

// Iteration
for key, value in Color
    print(key, value)
end

// A copy can change; the enum does not
let copy = dict.clone(Color)
copy.Purple = 3
print(copy)
print(Color)

// Functions, elseif conditions and closures see the enum
fn pick(which)
    if which == 1 then
        return Color.Green
    elseif which == 2 then
        return Color.Blue
    end
    return Color.Red
end
print(pick(1), pick(2), pick(3))
let get_red = fn() return Color.Red end
print(get_red())

// A parameter with the enum's name hides the enum
fn shadow(Color)
    return Color.Red
end
print(shadow(&< Red = "the parameter" >))

// An enum declared in a function
fn mood()
    enum Mood { Happy, Sad }
    return Mood.Sad
end
print(mood())

// Members in updates, interpolation, indexes and try blocks
let total = 0
total += Color.Blue
total = total + Color.Green
print(total, _"{Color.Green} and {Color<"Blue">}")
let counts = [0, 0, 0]
counts[Color.Green] += 5
print(counts)
let value, err = try
    Color.Blue
end
print(value, err)

// A repeated member keeps its last number, in the dict and in the code
enum Repeat { A, B, A }
print(Repeat, Repeat.A)
