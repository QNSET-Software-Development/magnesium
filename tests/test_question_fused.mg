// `total += d<"key">?` and `d<"key">?` compile to fused instructions.

fn with_defer(d)
    let total = 0
    defer print("deferred cleanup ran")
    total += d<"missing">?
    return total
end
let v, e = with_defer(&< a = 1 >)
print(v, e.kind)

fn lookup_with_defer(d)
    defer print("lookup cleanup ran")
    return d<"missing">?
end
let v2, e2 = lookup_with_defer(&< a = 1 >)
print(v2, e2.kind)

// Inside try the error goes to catch, and the local after the updated one
// keeps its value.
let d = &< a = 1 >
let total = 0
let count = 5
try
    total += d<"a">?
    total -= d<"missing">?
    print("not reached")
catch problem
    print("caught", problem.kind, total, count)
end

let found, found_err = try
    d<"a">?
end
print(found, found_err)

// In top-level code a failure stops the script.
total += d<"a">?
print(total)
total += d<"missing">?
print("not reached", total)
