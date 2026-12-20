// A `loop` whose body ends with `n += <number>` gets that update fused with
// the jump back to the start, and a jump to the end of the body goes straight
// back to the start. Every iteration must still run the right statements.

let i = 0
let total = 0
loop
    if i >= 10 then break end
    total += i
    i += 1
end
print("plain:", i, total)

i = 0
let evens = 0
loop
    if i >= 10 then break end
    if i % 2 == 0 then
        evens += 1
    else
        evens += 0
    end
    i += 1
end
print("if else:", evens)

i = 0
let skipped = 0
loop
    i += 1
    if i > 10 then break end
    if i < 4 then
        skipped += 1
    end
end
print("if last:", i, skipped)

i = 0
let counted = 0
loop
    i += 1
    if i > 10 then break end
    if i < 4 then continue end
    counted += 2
end
print("continue:", counted)

i = 0
let big = 0
loop
    if i >= 10 then break end
    if i > 6 then
        big += 1
    else
        i += 1
        continue
    end
    i += 1
end
print("else continue:", i, big)

fn is_odd(n)
    return n % 2 == 1
end

i = 0
let odd = 0
loop
    if i >= 10 then break end
    if is_odd(i) then
        odd += 1
    end
    i += 1
end
print("call test:", odd)

let outer = 0
let inner_total = 0
loop
    if outer >= 3 then break end
    let j = 0
    loop
        if j >= 4 then break end
        inner_total += j
        j += 1
    end
    outer += 1
end
print("nested:", outer, inner_total)
