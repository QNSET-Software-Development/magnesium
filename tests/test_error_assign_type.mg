!strict

// Strict mode checks what an assignment stores, one target or several.
let count: number = 1
let label: string = "a"
count = "two"
count, label = label, count
