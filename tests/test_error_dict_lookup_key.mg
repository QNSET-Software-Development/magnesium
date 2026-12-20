// A lookup key that is an expression needs parentheses: d<("a" + b)>, or d["a" + b].
let d = &< ab = 1 >
let b = "b"
let v = d<"a" + b>
print(v)
