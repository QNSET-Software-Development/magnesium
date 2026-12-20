// mix has a variable of its own, so the compiler does not inline it: this
// times calls.
fn mix(a, b, c)
    let scaled = b * 2
    return a + scaled - c
end

let total = 0
for i in 0..10000000
    total = total + mix(i, 3, 1)
end
print(total)
