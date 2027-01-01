!strict
import "modules/exports" as shapes

// `export let a, b` exports both names, and an exported struct has its methods.
print(shapes.first, shapes.second)
let p = shapes.make()
print(p.length(), shapes.Point(1, 2).y)

let names: [string] = dict.keys(shapes)
print(len(names), names[0], names[7])

// A module is a dict. A file can add names to it, and use them from then on.
shapes.extra = fn(n) return n + 1 end
shapes["other"] = 3
print(shapes.extra(1), shapes.other)
shapes.first = "one"
print(shapes.first)
math.twice = fn(n) return n * 2 end
print(math.twice(4))

// The types that the module writes are known here.
let total: number = shapes.area(2, 3) + shapes.size + shapes.limit + shapes.Color.Green
print(total)
let key = "size"
print(shapes[key])
let all: &<string, any> = shapes
print(type(all))
