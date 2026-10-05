// An anonymous function shows as <fn> in error reports and traces, as its
// value prints; top-level code is still "script".

let lookup = fn(d)
    return d<"missing">?
end
let value, err = lookup(&< a = 1 >)
print(err.report)
print(lookup)

fn apply(f)
    return f(1)
end
apply(fn(x)
    return x - "a"
end)
