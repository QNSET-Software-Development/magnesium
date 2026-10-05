// print, tostring and interpolation share one value format.
struct Point
    x
    y
end
struct Tag
end
fn Point.norm(self)
    return self.x
end
fn named(a)
    return a
end

let p = Point { x = 1, y = -2.5 }
print([1, "a", null, true, [2, [3]], []])
print(&< name = "Ada", age = 36 >, &<>)
print(p, Tag {})
print(Point, named, fn() return 1 end, print, math.sqrt)

// Strings are quoted and escaped only inside collections.
let text = "say \"hi\"\tnow\n"
print(text)
print([text, "back\\slash", "nul\0"])

// Dict keys print bare when they are plain identifiers.
let keys = &< plain = 1, _under = 2, "with space" = 3 >
keys<"if"> = 4
keys<"9lives"> = 5
keys<""> = 6
print(keys)
dict.delete(keys, "plain")
keys<"plain"> = 7
print(keys)

// A container that contains itself prints a placeholder.
let ring = [1]
push(ring, ring)
print(ring)
let self_dict = &< name = "d" >
self_dict<"me"> = self_dict
print(self_dict)
let q = Point { x = 0, y = 0 }
q.x = q
print(q)
let shared = [1]
print([shared, shared])

// Deep nesting is cut off.
let deep = [0]
for i in 0..40
    deep = [deep]
end
let deep_text = tostring(deep)
print(len(deep_text), string.sub(deep_text, 30, 40))

// tostring and interpolation match print.
let values = [1, "two", &< three = 3 >]
print(tostring(values))
print(_"values: {values} point: {p}")
print(tostring("raw"), [tostring([1])])
print([0.5, -0.0, 1 / 0, 7])
// NaN prints as nan on every platform, whatever its sign bit.
print(0 / 0, -(0 / 0), 5 % 0, [0 / 0], tostring(0 / 0))

// Errors print their report on their own, and one line inside a collection.
let err = Err("ParseError", "bad input", "check the file")
print(err)
print(tostring(err) == err.report)
print([err])
