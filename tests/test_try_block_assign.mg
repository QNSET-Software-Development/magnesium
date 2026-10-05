// A try block whose last statement is an assignment runs it; the block's
// value is null.
let x = 1
let value, err = try
    x = 2
end
print(x, value, err)

let d = &< k = 1 >
let b = try
    d<"k"> = 5
end
print(d<"k">, b)

struct Box
    v
end
let box = Box { v = 0 }
let c = try
    box.v = 9
end
print(box.v, c)
