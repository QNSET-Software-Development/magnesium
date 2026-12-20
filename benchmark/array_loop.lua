local items = {}
for i = 1, 3000000 do
    items[i] = i - 1
end

local total = 0
for i = 1, 3000000 do
    total = total + items[i]
end
print(total)
