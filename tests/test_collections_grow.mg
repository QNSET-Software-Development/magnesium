// Arrays and dicts keep their contents while they grow, shrink and move.
fn text(i) return "k" + tostring(i) end

for size in [0, 1, 2, 3, 4, 7, 8, 9, 12, 13, 24, 25, 100]
    let d = &< >
    for i in 0..size d[text(i)] = i end
    let deleted = 0
    for i in 0..size
        if i % 3 == 0 and dict.delete(d, text(i)) then deleted += 1 end
    end
    for i in 0..size
        if i % 3 == 0 then d[text(i)] = -i end
    end
    let order = 0
    let sum = 0
    for key, value in d
        order = (order * 7 + len(key) + value) % 10007
        sum += value
    end
    let missing = 0
    for i in 0..size
        if d[text(i)] == null then missing += 1 end
    end
    print(size, len(d), deleted, order, sum, missing, d[text(size)])
end

// A literal grows past the room it was made with.
let point = &< x = 1, y = 2 >
point.z = 3
point.x += 10
dict.delete(point, "y")
point.y = 4
point.w = 5
print(point)
let copy = dict.clone(point)
copy.x = 0
dict.clear(point)
print(point, len(point), point.x, copy)
point.again = true
print(point)

// The same key again and again in a dict that never gets larger.
let turning = &< keep = 1 >
for i in 0..5000
    turning[text(i)] = i
    dict.delete(turning, text(i))
end
print(turning, len(turning))

// Array literals of every size, filled further.
let lengths = []
let a = [1]
let b = [1, 2, 3]
let c = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16]
for i in 0..40
    array.push(a, i)
    array.push(b, i)
    array.push(c, i)
end
print(len(a), a[0], a[1], a[40], len(b), b[2], b[3], b[42], len(c), c[15], c[16], c[55])
print(array.pop(c), array.remove(c, 1), array.insert(c, 1, "first"), c[0], c[1], len(c))

// A long list that lives on while its items are replaced by new objects.
let rows = []
for i in 0..300 array.push(rows, [i]) end
let lookup = &< >
for i in 0..300 lookup[text(i)] = &< at = i > end
for turn in 1..40
    for i in 0..300
        rows[i] = [i, turn, text(i)]
        lookup[text(i)] = &< at = i, turn = turn >
    end
    array.insert(rows, 1, ["new", turn, "k"])
    array.remove(rows, 301)
end
let good = 0
for i in 39..300
    if rows[i][0] == i - 1 and rows[i][1] == 39 and rows[i][2] == text(i - 1) then good += 1 end
end
for i in 0..300
    if lookup[text(i)].at == i and lookup[text(i)].turn == 39 then good += 1 end
end
print(good, len(rows), len(lookup), rows[0])
