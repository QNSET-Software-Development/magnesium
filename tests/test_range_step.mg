// Range loops with `step`, and how continue, break, closures and the loop
// variable behave in every kind of range loop.

fn collect_up(n, by)
    let out = []
    for i in 0..n step by
        push(out, i)
    end
    return out
end

print("up:", collect_up(10, 3), collect_up(9, 3), collect_up(1, 5))

let out = []
for i in 0..=9 step 3
    push(out, i)
end
print("up inclusive:", out)

out = []
for i in 10..0 step -2
    push(out, i)
end
print("down:", out)

out = []
for i in 10..=0 step -5
    push(out, i)
end
print("down inclusive:", out)

// An empty range, or one going the other way from its step, runs no times.
let runs = 0
for i in 5..5 step 1
    runs = runs + 1
end
for i in 5..0 step 1
    runs = runs + 1
end
for i in 0..5 step -1
    runs = runs + 1
end
print("empty:", runs)
runs = 0
for i in 5..=5 step -3
    runs = runs + 1
end
print("single:", runs)

// A fractional step works each value out from its position, so the values
// do not pick up rounding and the end is reached as written.
out = []
for x in 0..1 step 0.1
    push(out, x)
end
print("tenths:", len(out), out[0], out[len(out) - 1])
out = []
for x in 0..=1 step 0.1
    push(out, x)
end
print("tenths inclusive:", len(out), out[len(out) - 1])
out = []
for x in 0..=0.3 step 0.1
    push(out, x)
end
print("to 0.3:", out)
out = []
for x in 1..=0 step -0.25
    push(out, x)
end
print("quarters down:", out)
out = []
for x in 0.5..3 step 1
    push(out, x)
end
print("from a half:", out)

// The step can be any expression on the line of the range.
let width = 4
out = []
for i in 0..width * 3 step width
    push(out, i)
end
print("expression step:", out)

// `step` is an ordinary name everywhere else.
let step = 2
step = step + 1
print("name:", step)

// continue and break.
out = []
for i in 0..20 step 2
    if i == 4 then continue end
    if i == 12 then break end
    push(out, i)
end
print("continue/break step:", out)

let odd_total = 0
for i in 0..10
    if i % 2 == 0 then
        continue
    end
    odd_total = odd_total + i
end
print("continue:", odd_total)

let inclusive_total = 0
for i in 1..=10
    if i == 3 then continue end
    if i == 9 then break end
    inclusive_total = inclusive_total + i
end
print("continue inclusive:", inclusive_total)

// A while loop inside a range loop continues the while loop, and a range
// loop inside a while loop continues the range loop.
let pairs = 0
for i in 0..3
    let j = 0
    while j < 4
        j = j + 1
        if j == 2 then continue end
        pairs = pairs + 1
    end
end
let k = 0
while k < 3
    k = k + 1
    for i in 0..4
        if i == 1 then continue end
        pairs = pairs + 10
    end
end
print("nested:", pairs)

// A body with a call makes a loop that counts with doubles.
fn twice(n)
    return n * 2
end
let doubled = 0
for i in 0..5
    if i == 2 then continue end
    doubled = doubled + twice(i)
end
for i in 0..=3
    doubled = doubled + twice(i)
end
print("with calls:", doubled)

// Setting the loop variable moves where the loop counts on from.
let seen = []
for i in 0..10
    push(seen, i)
    i = i + 2
end
print("set plain:", seen)
seen = []
for i in 0..20 step 5
    push(seen, i)
    i = i + 1
end
print("set step:", seen)
seen = []
for i in 0..=1 step 0.25
    push(seen, i)
    if i == 0.25 then i = 0.75 end
end
print("set fraction:", seen)

// Each iteration has its own variable for closures.
let getters = []
for i in 0..9 step 3
    push(getters, fn() return i end)
end
print("closures:", getters[0](), getters[1](), getters[2]())

// The ends of the int range.
let low = []
for i in -2147483648..-2147483645
    push(low, i)
end
print("lowest:", low)
let high = 0
for i in 2147483640..=2147483647 step 3
    high = i
end
print("highest:", high)
high = 0
for i in 2147483646..=2147483647
    high = high + 1
end
print("highest inclusive:", high)
