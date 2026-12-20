// A function returns its values in the order they are written, whatever order
// its variables were declared in, and no variable changes on the way out.

fn swap(a, b)
    return b, a
end

fn rotate(a, b, c)
    return b, c, a
end

fn skip_one()
    let a = 1
    let b = 2
    let c = 3
    return a, c, b
end

fn repeat_one(a, b)
    return b, b, a, a + b
end

fn keep_for_defer(list)
    let a = 1
    let b = 2
    let c = 3
    defer push(list, b)
    return a, c
end

let x, y = swap("x", "y")
print("swap:", x, y)
let p, q, r = rotate(1, 2, 3)
print("rotate:", p, q, r)
p, q, r = skip_one()
print("skip one:", p, q, r)
let s, t, u, v = repeat_one(2, 5)
print("repeat:", s, t, u, v)
let seen = []
p, q = keep_for_defer(seen)
print("with defer:", p, q, seen)
