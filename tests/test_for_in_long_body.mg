// for-in loops whose bodies compile to more than 255 instructions.

fn step(total, value)
    let next = total + value
    return next
end

let total = 0
for item in [1, 2, 3]
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
    total = step(step(total, item), item) - item
end
print(total)

let sum = 0
for key, value in &< a = 1, b = 2, c = 3 >
    if key == "b" then continue end
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
    sum = step(step(sum, value), value) - value
end
print(sum)

let seen = 0
for item in [5, 6, 7, 8]
    if item == 7 then break end
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
    seen = step(step(seen, 1), 1) - 1
end
print(seen)
