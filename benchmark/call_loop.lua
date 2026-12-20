local function mix(a, b, c)
    local scaled = b * 2
    return a + scaled - c
end

local total = 0
for i = 0, 9999999 do
    total = total + mix(i, 3, 1)
end
print(total)
