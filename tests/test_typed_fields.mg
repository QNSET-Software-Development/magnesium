// Field access on values whose struct the compiler can infer goes by slot,
// guarded by the field name. Anything else must still work by name.
struct P
    x
    y
end
struct Q
    y
    x
end

fn P.sum(self)
    return self.x + self.y
end

fn P.shift(self, dx)
    self.x = self.x + dx
    return self.x
end

let p = P { x = 1, y = 2 }
print(p.sum(), p.x, p.y)
print(p.shift(10), p.shift(0.5))

// The receiver of a method is only a guess: another struct with the fields
// in a different order, or a dict, falls back to lookup by name.
let sum = p.sum
let q = Q { y = 5, x = 7 }
print(sum(q))
print(sum(&< x = 3, y = 4 >))

// A local that is reassigned to another struct keeps working.
let v = P { x = 1, y = 2 }
print(v.x)
v = Q { y = 30, x = 40 }
print(v.x, v.y)
v.x = v.x + 1
print(v.x)

// Non-numeric updates skip the numeric fast path.
struct Label
    text
end
fn Label.shout(self)
    self.text = self.text + "!"
    return self.text
end
let label = Label { text = "hi" }
print(label.shout(), label.shout())

// A field the struct does not declare reads as null
// (test_error_unknown_field covers writing one).
print(p.missing)
