// A dict key can be any value but null and NaN. Two keys are the same key
// exactly when == says they are equal: numbers by value, strings by
// contents, everything else by identity.

let d = &< 1 = "one", 2 = "two", true = "yes", -3 = "minus", name = "n", >
print(d)
print("lookups:", d[1], d[1.0], d[true], d[-3], d.name, d["1"])

d[0] = "zero"
print("zero and minus zero:", d[-0], d[0.0])
d[1.5] = "half"
d[4294967296] = "large"
print("other numbers:", d[1.5], d[4294967296], d[2 * 1])

let a = [1]
let b = [1]
d[a] = "array a"
print("arrays by identity:", d[a], d[b])

struct Point
    x
end
let p = Point { x = 1 }
d[p] = "point"
print("structs by identity:", d[p], d[Point { x = 1 }])

for k in dict.keys(d)
    print(type(k), k)
end

let total = 0
for k, v in &< 10 = "ten", 20 = "twenty" >
    total += k
end
print("number keys in a loop:", total)

print("has:", dict.has(d, 1), dict.has(d, "1"), dict.has(d, null))
print("get:", dict.get(d, 99, "default"), d[null], d[0 / 0])
print("delete:", dict.delete(d, 2), dict.has(d, 2), dict.len(d))
let copy = dict.clone(d)
print("clone:", copy[true], copy[a])

fn need(dict_value, key)
    return dict_value[key]?
end
let value, err = need(d, 99)
print("missing:", value, err.kind, err.message)
print("require:", dict.require(&< 5 = "five" >, 5))

let mixed = &< "1" = "string one", 1 = "number one" >
print("1 and \"1\":", mixed["1"], mixed[1], dict.len(mixed))
