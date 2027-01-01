// What a for loop over a dict allows: changing and deleting, not adding.
fn attempt(code)
    let co = coroutine.create(code)
    let value, err = coroutine.resume(co)
    if err then print(err.message) else print(value) end
end
fn numbers(n)
    let d = &< >
    for i in 0..n
        d["k" + tostring(i)] = i
    end
    return d
end

// Each key is seen once while the loop deletes them
let d = numbers(100)
let seen = 0
for key, value in d
    dict.delete(d, key)
    seen += 1
end
print(seen, len(d))

d = numbers(5)
for key, value in d
    d[key] = value * 2
end
print(d)
for key in d
    dict.delete(d, "k4")
end
print(d)

attempt(fn()
    let d = numbers(3)
    for key in d
        d[key + "x"] = 1
    end
end)
attempt(fn()
    let d = numbers(8)
    for key, value in d
        dict.delete(d, key)
        d[key + "x"] = value
    end
end)
attempt(fn()
    let d = numbers(1)
    for key in d
        d.last = true
    end
end)
attempt(fn()
    let d = numbers(2)
    for key in d
        dict.clear(d)
        d.fresh = 1
    end
end)

// Adding is fine before leaving, over a list of the keys, or to another dict
for key in d
    d.extra = 1
    break
end
for key in dict.keys(d)
    d[key + key] = 0
end
let copy = &< >
for key, value in d
    copy[key] = value
end
print(len(d), len(copy))

// Inside a loop over the same dict
attempt(fn()
    let d = numbers(2)
    for outer in d
        for inner in d
            if outer == "k1" then d.more = 1 end
        end
    end
end)
