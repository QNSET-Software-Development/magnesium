// d.name? is a lookup that fails instead of giving null: a KeyError on a
// dict, a FieldError on a struct.

struct Point
    x
end
enum Color { Red, Green }

fn port(config)
    return config.port?
end
let found, err = port(&< port = 80 >)
print("found:", found, err)
let missing, err2 = port(&< >)
print("missing:", missing, err2.kind, err2.message)

fn field(p)
    return p.x?
end
fn no_field(p)
    return p.nope?
end
let fx, ferr = field(Point { x = 7 })
print("field:", fx, ferr)
let nx, nerr = no_field(Point { x = 7 })
print("no field:", nx, nerr.kind, nerr.message)

fn sum(d)
    let total = 0
    total += d.a?
    total += d.b?
    return total
end
let s, serr = sum(&< a = 1, b = 2 >)
print("sum:", s, serr)
let s2, serr2 = sum(&< a = 1 >)
print("sum missing:", s2, serr2.kind)

print("enum:", Color.Green?)

try
    let empty = &< >
    print(empty.nothing?)
catch caught
    print("caught:", caught.kind)
end
