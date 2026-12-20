// Conditions with and, or and not jump as soon as they are settled. They must
// agree with the same expression used as a value, and evaluate each part at
// most once, from left to right.

let log = ""
fn note(name, value)
    log += " " + name
    return value
end

fn trace()
    let text = log
    log = ""
    return text
end

if note("a", true) and note("b", false) and note("c", true) then print("wrong") end
print("and:", trace())
if note("a", false) or note("b", true) or note("c", true) then print("yes") end
print("or:", trace())
if not (note("a", true) and note("b", true)) then print("wrong") else print("no") end
print("not and:", trace())
if not (note("a", false) or note("b", false)) then print("yes") end
print("not or:", trace())
if (note("a", false) and note("b", true)) or (note("c", true) and not note("d", false)) then
    print("yes")
end
print("mixed:", trace())
if not not note("a", 0) then print("0 is true") end
if not note("b", null) and not note("c", false) then print("null and false are not") end
print("values:", trace())

// Every combination, as a condition and as a value.
let values = [true, false, null, 0, 1, ""]
let differences = 0
for a in values
    for b in values
        for c in values
            let as_value = [
                a and b or c, a or b and c, not a and b, not (a or b) or c,
                (a or b) and (b or c), not (a and not b) and c, a == b and b != c,
                a == b or not (b == c)
            ]
            let seen = []
            if a and b or c then push(seen, true) else push(seen, false) end
            if a or b and c then push(seen, true) else push(seen, false) end
            if not a and b then push(seen, true) else push(seen, false) end
            if not (a or b) or c then push(seen, true) else push(seen, false) end
            if (a or b) and (b or c) then push(seen, true) else push(seen, false) end
            if not (a and not b) and c then push(seen, true) else push(seen, false) end
            if a == b and b != c then push(seen, true) else push(seen, false) end
            if a == b or not (b == c) then push(seen, true) else push(seen, false) end
            for i in 0..len(seen)
                if seen[i] != not not as_value[i] then differences += 1 end
            end
        end
    end
end
print("differences:", differences)

// Comparing with nan is false, so `not (x < nan)` is not `x >= nan`.
let nan = 0 / 0
let one = 1
let ten = 10
print(not (one < nan), not (one > nan), one >= nan)
if one < nan or one <= nan or one > nan or one >= nan or one == nan then print("wrong") end
if not (one < nan) and not (one >= nan) and one != nan then print("nan is neither") end
if not (nan < 5) and not (nan >= 5) and not (nan == 5) then print("nor with a number") end
if nan == nan then print("wrong") end

// Two variables, in both directions, with whole numbers from len() too.
let list = [1, 2, 3]
let size = len(list)
fn compare(a, b)
    let text = ""
    if a < b then text += "<" end
    if a <= b then text += "<=" end
    if a > b then text += ">" end
    if a >= b then text += ">=" end
    if a == b then text += "==" end
    if a != b then text += "!=" end
    return text
end
print(compare(one, ten), compare(ten, one), compare(size, 3), compare(size, 2.5), compare(-0.0, 0))
print(compare(size, len("abc")), compare(1e300, size))

// Loops leave and go on at the right places.
let i = 0
let steps = 0
while i < ten and not (i == 7) or i == 100
    i += 1
    if i == 3 or i == 5 then continue end
    steps += 1
end
print("while:", i, steps)
while true
    i -= 1
    if not (i > 2) then break end
end
print("break:", i)
while false
    print("wrong")
end
if null then print("wrong") elseif false or null then print("wrong") elseif not null then print("elseif") end

// A condition with a call that the compiler inlines, and with ?.
fn both(a, b) return a > 0 and b > 0 end
if both(1, 2) and not both(1, -2) then print("inlined") end
let d = &< on = true, off = false >
fn check(key)
    if d[key]? and not d.off? then return "on" end
    return "off"
end
print(check("on"), check("off"))
let value, err = check("missing")
print(value, err.kind)
