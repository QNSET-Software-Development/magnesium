// a, b = <values>: every value is computed first, then the targets are
// assigned from left to right. let takes the same lists of values.

let a = 1
let b = 2
a, b = b, a
print("swap:", a, b)

fn pair()
    return 10, 20
end
let value = 0
let err = 0
value, err = pair()
print("call results:", value, err)

let x, y = 3, 4
print("let values:", x, y)
let p, q = 5
print("one value:", p, q)

let items = [0, 0, 0]
let i = 0
i, items[i] = 1, 9
print("index target, assigned after i:", i, items)

struct Point
    x
    y
end
let pt = Point { x = 0, y = 0 }
pt.x, pt.y = 7, 8
print("fields:", pt.x, pt.y)

let @first = 0
let @second = 0
@first, @second = pair()
print("globals:", @first, @second)

fn swapped()
    let c = 1
    let d = 2
    fn flip()
        c, d = d, c
    end
    flip()
    return [c, d]
end
print("captured:", swapped())

let got, failure = try
    pair()
end
print("try block:", got, failure)

let d = &< >
d.a, d["b"] = 1, 2
print("dict:", d.a, d.b)
