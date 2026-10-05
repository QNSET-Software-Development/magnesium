// Keeps every string it makes, so a memory limit stops it.
let kept = []
let i = 0
loop
    push(kept, "item " + tostring(i))
    i = i + 1
end
