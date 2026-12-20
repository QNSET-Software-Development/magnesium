// A dict that keys keep entering and leaving stays small, and looking for a
// missing key in it always ends.

let found = 0
for seed in 0..500
    let d = &< >
    for i in 0..8
        d[seed * 100 + i] = i
        dict.delete(d, seed * 100 + i)
    end
    if dict.has(d, -1) or d[-1] != null then found += 1 end
end
print("missing keys found:", found)

// A queue: each key leaves after the next one enters.
let queue = &< >
for i in 0..100000
    queue[i] = i * 2
    if i >= 3 then dict.delete(queue, i - 3) end
end
print(dict.len(queue), queue[99997], queue[99998], queue[99999], queue[99996])
print(dict.keys(queue))

// Setting keys that are already there keeps their order and count.
let d = &< a = 1, b = 2, c = 3, d = 4, e = 5, f = 6 >
for turn in 0..100
    for name in dict.keys(d)
        d[name] += 1
    end
end
print(d)
