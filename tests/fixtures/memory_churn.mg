// Allocates far more than a small memory limit, but keeps little of it, so
// the limit never stops it.
let total = 0
for i in 0..200000
    let parts = [tostring(i), "x", "y"]
    total = total + len(parts[0] + parts[1] + parts[2])
end
print(total)
