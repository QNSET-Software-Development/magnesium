// A call evaluates its callee, receiver and arguments left to right, and an
// argument keeps the value it had when it was evaluated, even when a later
// argument changes the variable it came from.

let x = 1
fn bump_x()
    x = 2
    return 0
end
print("statement:", x, bump_x())

fn pair(a, b)
    return a * 10 + b
end
let y = 3
fn bump_y()
    y = 4
    return 5
end
let joined = pair(y, bump_y())
print("expression:", joined, y)

fn two(a, b)
    return a, b
end
let z = 6
fn bump_z()
    z = 7
    return 8
end
let first, second = two(z, bump_z())
print("multiple results:", first, second)

struct Box
    v
end
fn Box.show(self, a, b)
    print("method:", self.v, a, b)
end
fn Box.sum(self, a, b)
    return self.v + a + b
end
let box = Box { v = 100 }
let w = 9
fn bump_w()
    w = 10
    box = Box { v = 200 }
    return 1
end
box.show(w, bump_w())
w = 9
box = Box { v = 100 }
print("method result:", box.sum(w, bump_w()))

let n = 5
fn bump_n()
    n = 50
    return 0
end
print("arithmetic:", n + 1, bump_n(), n * 2)

fn first_of(a, b)
    return a
end
let rows = []
push(rows, first_of([], 0))
let d = &< >
let e = []
print("literals:", len(rows), len(e), len(d))
