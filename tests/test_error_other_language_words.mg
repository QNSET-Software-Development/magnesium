// Words that other languages use for 'fn' and 'elseif' are reported by name,
// and the rest of the file is still checked.
function add(a, b)
    return a + b
end
let double = function(x)
    return x * 2
end
let list = [1, function(x) return x end]
let n = 1
if n == 1 then
    print("one")
elif n == 2 then
    print("two")
else
    print("more")
end
let = 3
