local text = ""
for i = 0, 29999 do
    text = text .. "x"
end
print(#text)

local count = 0
for i = 1, #text do
    if string.sub(text, i, i) == "x" then count = count + 1 end
end
print(count)
