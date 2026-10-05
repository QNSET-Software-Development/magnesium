// A for loop over anything but an array or a dict is a runtime error.
fn count_items(items)
    let n = 0
    for item in items
        n = n + 1
    end
    return n
end

print(count_items([1, 2, 3]))
print(count_items(&< a = 1, b = 2 >))
print(count_items("abc"))
