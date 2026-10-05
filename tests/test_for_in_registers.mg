// A key-only loop over a dict whose variable is the function's last
// register. The loop also stores each value in the register after the key.
fn count_keys(d)
    let n = 0
    for k in d
        n = n + 1
    end
    return n
end
print(count_keys(&< a = 1, b = 2, c = 3 >))

// Two variables over an array get the index and the item.
let items = ["ten", "twenty"]
print("before the loop")
for i, item in items
    print(i, item)
end
for item in items
    print(item)
end

// Over a dict they get the key and the value.
for key, value in &< x = 1 >
    print(key, value)
end
