local total = 0
for i = 1, 50000 do
    local row = {}
    for j = 1, 50 do
        row[j] = i + j
    end
    total = total + #row
end
print(total)
