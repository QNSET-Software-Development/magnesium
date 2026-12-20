// A string built piece by piece behaves like any other string, however many
// pieces it has.

let built = ""
let other = ""
for i in 0..60000
    built += "ab"
    if i % 2 == 0 then other += "abab" end
end

let prefixed = "x" + built
print(len(prefixed), prefixed[0], prefixed[1], prefixed[120000])
print(built == other, built != other + "a", "x" + other == prefixed)

let count = 0
for i in 0..len(built)
    if built[i] == "a" then count += 1 end
end
print(count)

count = 0
let again = other + ""
for i in 0..len(again)
    if string.at(again, i) == "b" and string.byte(again, i + 1) == 98 then count += 1 end
end
print(count)

// Reading between additions, from both ends and from the middle.
let grown = ""
let wrong = 0
for i in 0..3000
    grown += string.char(97 + i % 26)
    let middle = math.floor(i / 2)
    if grown[i] != string.char(97 + i % 26) or grown[0] != "a" then wrong += 1 end
    if string.byte(grown, middle + 1) != 97 + middle % 26 then wrong += 1 end
    if string.at(grown, i)? != grown[i]? or grown[i + 1] != null then wrong += 1 end
end
print(len(grown), wrong)

// As a dict key it finds the same entry as a plain string.
let key = ""
let twin = ""
for i in 0..300
    key += "k"
    twin = "k" + twin
end
let d = &< >
d[key] = "found"
print(d[twin], dict.has(d, string.repeat("k", 300)), d[key + "k"])
d[twin] = "changed"
print(dict.len(d), d[key])
print(dict.delete(d, twin), dict.len(d))

// Looked up after each addition, and stored on the way.
let path = ""
let seen = &< >
let missed = 0
for i in 0..500
    path += string.char(97 + i % 26)
    if dict.has(seen, path) then missed += 1 end
    if i % 7 == 0 then seen[path] = i end
    if i % 7 == 0 and seen["" + path] != i then missed += 1 end
end
let retold = ""
for i in 0..500
    retold = retold + string.char(97 + i % 26)
    if i % 7 == 0 and seen[string.sub(retold, 1, -1)] != i then missed += 1 end
end
print(dict.len(seen), missed)

// Joined in different places and compared again and again.
let n = "n"
let am = "am"
let long = string.repeat("am", 40)
let joins = [n + am, n + ("a" + string.char(109)), (n + "a") + string.char(109), "nam", n + "aM", am + n,
    n + long, (n + am) + string.repeat("am", 39), n + string.repeat("am", 39) + "aM"]
let same = 0
for round in 0..4
    for x in joins
        for y in joins
            if x == y then same += 1 end
        end
        if array.index_of(joins, x) == null then same += 1000 end
    end
end
print(same, array.contains(joins, "nam"), array.contains(joins, "Nam"), array.index_of(joins, n + long))

let short = "na" + "me"
print(&< name = 1 >[short], array.index_of(["x", "name"], short), &< name = short >)
print("" + "" == "", len("" + ""))
