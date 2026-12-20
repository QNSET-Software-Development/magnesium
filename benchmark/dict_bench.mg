// Magnesium keeps the text of whole numbers below 262,144, so the keys start
// above that: every tostring here makes its text, as in the other languages.
let dict = &< >
print("Filling dict with 250,000 keys...")
for i in 1000000..1250000
    dict<tostring(i)> = i
end

let sum = 0
print("Accessing 250,000 keys...")
for i in 1000000..1250000
    sum = sum + dict<tostring(i)>
end
print("Sum:", sum)
