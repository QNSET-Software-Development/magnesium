// `expr<KEY>` is a dict lookup exactly when KEY is one operand followed by `>`.
let d = &< k = 7, name = "Ada", hp = 90 >
let a = 1
let b = 2

// A comparison that ends a line does not swallow a lookup on the next line.
let ok = a < b
let v = d<"k">
print(ok, v)

// Operand forms
let key = "name"
print(d<key>)
let @settings = &< mode = "fast" >
let mode_key = "mode"
print(@settings<mode_key>)
let keys = ["hp", "k"]
print(d<keys[0]>)
fn pick() return "name" end
print(d<pick()>)
struct Holder
    field
end
let h = Holder { field = "hp" }
print(d<h.field>)
let inner = &< which = "k" >
print(d<inner<"which">>)
print(d<("na" + "me")>)
print(d < "k" >)

// Lookups followed by operators and postfixes
print(d<"k"> > 3, d<"hp"> - 1)
let nested = &< player = &< hp = 5 > >
print(nested<"player"><"hp">)
d<"k"> = 8
print(d<"k">)

// Comparisons stay comparisons
let i = 3
let n = 5
if i<n then print("i<n") end
if a < b and n > i then print("and") end
print(a < -1, a < b + 1)
let lo = 0
let hi = 10
print(lo < i, i < hi)
print(a < b, b < a)
