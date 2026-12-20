// math.random is xoshiro256** seeded through SplitMix64, with per-VM state, so
// these values are the same on every platform.

print("default seed:", math.random(), math.random())

math.randomseed(42)
let a = math.random()
let b = math.random()
print("seed 42:", a, b)

math.randomseed(42)
print("same seed, same sequence:", math.random() == a and math.random() == b)

math.randomseed(-7)
let dice = []
for i in 0..10
    push(dice, math.random(6))
end
print("dice:", dice)

math.randomseed(3)
let picks = []
for i in 0..6
    push(picks, math.random(10, 12))
end
print("range picks:", picks)

// Zero and negative zero are the same seed; fractions, numbers beyond the
// int64 range, infinity and NaN are valid seeds too.
math.randomseed(0)
let zero = math.random()
math.randomseed(-0.0)
print("0 and -0:", zero == math.random())
for seed in [0.5, math.pow(2, 70), 1 / 0, 0 / 0]
    math.randomseed(seed)
    print("seed", seed, math.random())
end

// 100000 fractions from a 53-bit generator do not repeat.
math.randomseed(1)
let seen = &< >
let distinct = 0
for i in 0..100000
    let key = tostring(math.random())
    if not dict.has(seen, key) then
        dict.set(seen, key, true)
        distinct += 1
    end
end
print("distinct fractions:", distinct)

// A spawned VM keeps its own state: seeding here does not change the child's
// sequence, and the child's draws do not change this VM's sequence.
math.randomseed(42)
let handle = vm.spawn("tests/fixtures/random_child.mg")
vm.join(handle)
print("parent first value after spawn:", math.random() == a)
