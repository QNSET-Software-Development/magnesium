// Words that start a function or a branch in other languages are ordinary
// names here.
let function = fn(x) return x * 10 end
let def = 1
let elif = function(2)
print(function(def), elif)
if elif then
    elif += 1
    print(elif)
end
let words = &< function = 1, def = 2, elif = 3 >
print(words.function, words.def, words.elif)
