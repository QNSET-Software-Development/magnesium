// A range loop whose body ends with `if <test> then n += 1 end` must run every
// iteration, whatever the test compiles to. The compiler fuses a final
// `n += <number>` with the loop's back edge only when no branch skips it.

fn big(n)
    return n > 5
end

fn small(n)
    return n < 6
end

let calls = 0
for i in 0..10
    if big(i) then
        calls += 1
    end
end
print("call test:", calls)

let negated = 0
for i in 0..10
    if not small(i) then
        negated += 1
    end
end
print("not test:", negated)

let flags = 0
for i in 0..10
    let even = i % 2 == 0
    if even then
        flags += 1
    end
end
print("bool test:", flags)

let both = 0
for i in 0..10
    if big(i) and i < 9 then
        both += 1
    end
end
print("and test:", both)

let either = 0
for i in 0..10
    if i < 2 or big(i) then
        either += 1
    end
end
print("or test:", either)

let high = 0
let odd = 0
for i in 0..10
    if big(i) then
        high += 1
    elseif i % 2 == 1 then
        odd += 1
    end
end
print("elseif test:", high, odd)

let seen = &< >
let unique = 0
for i in 0..7
    let key = tostring(i % 4)
    if not dict.has(seen, key) then
        dict.set(seen, key, true)
        unique += 2
    end
end
print("dict test:", unique, len(seen))

let inclusive = 0
for i in 0..=10
    if big(i) then
        inclusive += 1
    end
end
print("inclusive range:", inclusive)

fn count_big(limit)
    let n = 0
    for i in 0..limit
        if big(i) then
            n += 1
        end
    end
    return n
end
print("inside a function:", count_big(10))

let plain = 0
for i in 0..10
    plain += 1
end
print("plain counter:", plain)
