// Ranges near the largest whole numbers, where adding 1 stops working.
fn attempt(code)
    let co = coroutine.create(code)
    let value, err = coroutine.resume(co)
    if err then print(err.message) else print(value) end
end

let max = 9007199254740991
for i in max - 3..max
    print(i)
end
for i in max - 1..=max
    print(i)
end
for i in -max..-max + 2
    print(i)
end

attempt(fn() for i in max + 1..max + 5 end end)
attempt(fn() for i in 0..=1e300 end end)
attempt(fn() for i in -1 / 0..0 end end)
attempt(fn() for i in 0 / 0..3 end end)
attempt(fn() for i in 0..0 / 0 end end)
attempt(fn() for i in 0.5..1e17 end end)

// An endless range is left with break
let last = 0
for i in 0..1 / 0
    last = i
    if i == 1000 then break end
end
print(last)

// With a step, the numbers have to be close enough together for it
for i in max + 1..max + 7 step 2
    print(i)
end
attempt(fn() for i in max + 1..max + 7 step 1 end end)
attempt(fn() for i in 1e17..0 step -0.5 end end)
attempt(fn() for i in 0 / 0..3 step 1 end end)
for i in 3..-1 / 0 step -1.5
    print(i)
    if i < 0 then break end
end

// A range that starts at a fraction starts at exactly that number
for i in 0.1..2
    print(i)
end
for i in -0.1..=0.9
    print(i)
end
for i in 1e-17..=1
    print(i)
end
for i in 0.1..0.1 print("never") end
for i in 0.7..0.2 print("never") end
for i in 0.1..=0.1
    if i > 0 then continue end
end
let steps = 0
for i in 0.5..3
    for j in 0.25..=1.25
        if j > 1 then break end
        steps += i + j
    end
end
print(steps)
attempt(fn() for i in 0.1..1 / 0 if i > 2 then return i end end end)
