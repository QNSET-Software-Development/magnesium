// -0.0 keeps its sign through immediates, constant folding and the constant table.
print(1 / -0.0)
print(0.0, -0.0)
let z = 0.0
print(1 / -z)
print(1 / (0.0 * -1))
print(-0.0 == 0.0)
