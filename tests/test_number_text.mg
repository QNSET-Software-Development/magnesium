// Text made from numbers, and other text made while running, is the same as
// text written in the code: equal, the same dict key, and good for every
// string function.

let d = &< >
for i in 262100..262200
    d[tostring(i)] = i
end
print(dict.len(d), d["262143"], d["262144"], d[tostring(262199)], d["262200"])
for i in 262100..262200
    d[tostring(i)] += 1
end
print(dict.len(d), d["262100"], dict.has(d, tostring(262150)), dict.has(d, tostring(5)))
print(dict.delete(d, tostring(262150)), dict.has(d, "262150"), dict.len(d))
d["262150"] = "back"
print(d[tostring(262150)], dict.len(d))

let big = 1234567
print(tostring(big) == "1234567", tostring(big) == tostring(big), tostring(big) != "1234568")
print(tostring(-big) == "-1234567", tostring(0.5) == "0.5", tostring(big / 2) == "617283.5")
print(array.index_of(["a", "1234567"], tostring(big)), array.contains([tostring(0.25)], "0.25"))

let text = tostring(big)
print(len(text), text[0], text[6], text[7], string.sub(text, 2, 3), string.byte(text, 1))
print(string.find(text, "456"), string.replace(text, "234", "-"), string.reverse(text))
print("n" + text + "!" == "n1234567!", _"{big}" == text, _"<{big}>" == "<" + text + ">")
print(&< "1234567" = "found" >[text], &< text = 1 >)

// Short and long results of the string functions.
for count in [1, 15, 16, 200]
    let made = string.repeat("12345678", count)
    let same = ""
    for i in 0..count same += "12345678" end
    let k = &< >
    k[made] = count
    print(len(made), made == same, k[same], k[same + "x"])
end
let swapped = string.replace(string.repeat("ab", 100), "b", "cc")
print(len(swapped), string.ends_with(swapped, "acc"), swapped == string.repeat("acc", 100))
print(tostring([1, "a"]) == "[1, " + tostring("a") + "]", len(tostring([1, 2, 3])))

// Many texts at once, with the collector running.
let kept = []
for i in 0..60000
    let t = tostring(i * 1000 + 300000)
    if i % 100 == 0 then push(kept, t) end
end
let wrong = 0
for i in 0..len(kept)
    if kept[i] != tostring(i * 100000 + 300000) then wrong += 1 end
end
print(len(kept), wrong, kept[599])
