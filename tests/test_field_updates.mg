// obj.field = obj.field + value, written out or with += and -=, gives the
// same as reading, adding and writing one after the other, for any object and
// any value.

struct Body x y name end

fn Body.move(self, dx, dy)
    self.x = self.x + dx
    self.y -= dy
end

let b = Body(1, 2, "b")
b.move(0.5, 0.25)
b.move(2, 2)
print(b.x, b.y)

// Through a variable whose struct the compiler does not know.
fn shift(thing, by)
    thing.x = thing.x + by
    thing.x += by * 2
    thing.x = thing.x - 1
    thing.x -= by
    return thing.x
end
print(shift(b, 3), shift(&< x = 10 >, 3), shift(b, len("abc")))

// Text, and whole numbers from len().
b.name = b.name + "ody"
b.name += "!"
print(b.name)
b.x = len("four")
b.x += len("two")
b.x = b.x + 1
print(b.x, b.x + 0.5)

// The object is found once, and the value sees the old field.
let found = 0
let list = [b]
fn first()
    found += 1
    return list[0]
end
first().x += 1
first().x = list[0].x + 1
print(found, b.x)
b.x = b.x + b.x
b.x = b.x - b.y * 2
print(b.x)

// A call in the value can change the field before it is read or after.
fn set_x(to)
    b.x = to
    return 1
end
b.x = 5
b.x = b.x + set_x(100)
print(b.x)
b.x = 5
b.x += set_x(100)
print(b.x)

// The same names in an inner scope are other variables.
let other = Body(10, 0, "other")
if true then
    let b = other
    b.x = b.x + 1
end
print(b.x, other.x)

// A field of a captured variable, a field in a loop, and nan.
let add = fn(n) other.x += n end
for i in 0..4 add(i) end
print(other.x)
other.x += 0 / 0
print(other.x, other.x == other.x)

// What cannot be added stays an error the script can see.
fn broken()
    let empty = Body(null, 1, "empty")
    empty.x += 1
end
let co = coroutine.create(broken)
let value, err = coroutine.resume(co)
print(value, err.message)
