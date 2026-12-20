// while <condition> ... end runs its body while the condition holds.

let i = 0
let total = 0
while i < 10
    total += i
    i += 1
end
print("count:", i, total)

i = 0
let odd = 0
while i < 10
    i += 1
    if i % 2 == 0 then continue end
    odd += 1
end
print("continue:", odd)

i = 0
while true
    i += 1
    if i >= 5 then break end
end
print("break:", i)

let n = 0
while n > 0
    n -= 1
end
print("zero iterations:", n)

let calls = 0
fn below_three(x)
    calls += 1
    return x < 3
end
let k = 0
while below_three(k)
    k += 1
end
print("call condition:", k, calls)

let outer = 0
let pairs = 0
while outer < 3
    let inner = 0
    while inner < 3
        pairs += 1
        inner += 1
    end
    outer += 1
end
print("nested:", pairs)

let stack = [1, 2, 3]
while len(stack) > 0 and stack[0] != null
    array.pop(stack)
end
print("emptied:", len(stack))
