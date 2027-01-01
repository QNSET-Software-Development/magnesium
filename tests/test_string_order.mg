// Strings compare byte by byte.
print("a" < "b", "b" < "a", "a" < "a", "a" <= "a", "b" > "a", "a" >= "b")
print("Z" < "a", "" < "a", "" < "", "ab" < "abc", "abc" <= "ab", "10" < "9")
print("a\0b" < "a\0c", "~" < string.char(195, 169), string.char(255) > string.char(1))

fn earlier(a, b)
    if a < b then return a end
    if not (a <= b) then return b end
    return "same"
end
print(earlier("pear", "apple"), earlier("fig", "kiwi"), earlier("fig", "fig"))

// Joined strings
let long = "x"
for i in 0..2000
    long = long + "y"
end
print(long < long + "a", long + "a" < long + "b", long + "b" <= long + "a", long <= long)

let count = 0
let word = "a"
while word < "aaaaaa"
    word = word + "a"
    count += 1
end
print(count, word)

fn attempt(code)
    let value, err = coroutine.resume(coroutine.create(code))
    print(err.message)
end
attempt(fn() return "1" < 2 end)
attempt(fn() return 1 <= "2" end)
attempt(fn() if "a" < null then return 1 end end)
attempt(fn() return [1] < [2] end)
