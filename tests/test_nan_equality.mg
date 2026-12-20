// NaN equals nothing, itself included, as in IEEE 754.

let n = 0 / 0
let same = n
print("n == n:", n == same, "n != n:", n != same)
print("n == 0 / 0:", n == 0 / 0)
print("in arrays:", array.contains([n], n), array.index_of([1, n], n))
print("other values:", 1 == 1.0, 0 == -0, "a" == "a", null == null)
