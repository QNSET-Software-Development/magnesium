let text = ""
for i in 0..30000
    text = text + "x"
end
print(len(text))

let count = 0
for i in 0..len(text)
    if text[i] == "x" then count = count + 1 end
end
print(count)
