// Inside try, an assignment whose `?` fails leaves the variable as it was:
// catch never sees a half-done update. `total = total + d<"k">?` is compiled
// to one fused instruction that writes only on success; an update with an
// earlier term is computed first and assigned at the end.

let d = &< a = 1 >

let direct = 10
try
    direct = d<"missing">? + 1
catch e
    print("direct:", direct)
end

let first = 10
try
    first = first + d<"missing">?
catch e
    print("first term:", first)
end

let later = 10
let step = 5
try
    later = later + step + d<"missing">?
catch e
    print("later term:", later)
end

let compound = 10
try
    compound += d<"a">?
    compound -= d<"missing">?
catch e
    print("compound:", compound, e.kind)
end

// The same updates succeed normally.
let sum = 0
try
    sum = sum + d<"a">?
    sum = sum + step + d<"a">?
    sum -= d<"a">?
catch e
    print("not reached", e.kind)
end
print("sum:", sum)
