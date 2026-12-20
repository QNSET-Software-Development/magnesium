// A closure keeps the variable it captures after the block that declared it
// ends, and every loop iteration has its own variables.

let from_if = null
if true then
    let hidden = 5
    from_if = fn() return hidden end
end
let reuses_register = 99
print("if block:", from_if(), reuses_register)

fn collect(make)
    return [make[0](), make[1](), make[2]()]
end

let ranges = []
for i in 0..3
    push(ranges, fn() return i end)
end
print("range variable:", collect(ranges))

let range_locals = []
for i in 0..3
    let tenfold = i * 10
    push(range_locals, fn() return tenfold end)
end
print("range body local:", collect(range_locals))

let items = []
for item in ["a", "b", "c"]
    push(items, fn() return item end)
end
print("for-in variable:", collect(items))

let keyed = []
for key, value in &< x = 1, y = 2, z = 3 >
    push(keyed, fn() return key + "=" + tostring(value) end)
end
print("for-in pair:", collect(keyed))

let whiles = []
let n = 0
while n < 3
    let copy = n
    push(whiles, fn() return copy end)
    n = n + 1
end
print("while body local:", collect(whiles))

// A captured variable is shared while its block runs, and each closure
// sees the updates made before the block ended.
let counters = []
for i in 0..3
    let count = 0
    let bump = fn()
        count = count + 1
        return count
    end
    bump()
    push(counters, fn() return count end)
end
print("updated before the end:", collect(counters))

// continue and break leave the iteration's variables to their closures too.
let skipped = []
for i in 0..6
    let doubled = i * 2
    push(skipped, fn() return doubled end)
    if i == 1 then continue end
    if i == 2 then break end
end
print("continue and break:", collect(skipped))

// The same inside a function, where the function's return closes the rest.
fn make_adders()
    let adders = []
    for step in 1..=3
        push(adders, fn(x) return x + step end)
    end
    return adders
end
let adders = make_adders()
print("adders:", adders[0](10), adders[1](10), adders[2](10))
