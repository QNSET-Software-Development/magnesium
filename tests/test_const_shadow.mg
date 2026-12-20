// A variable inside a function may reuse the name of an outer constant;
// the nearest declaration decides whether a name can be assigned.
const limit = 10
fn bump()
    let limit = 1
    limit = limit + 1
    return limit
end
print(bump(), limit)
fn read()
    return limit
end
print(read())
