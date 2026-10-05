// tonumber reads decimal numbers the way tostring writes them, with '.'
// whatever the host's C locale: an optional sign, digits with an optional
// fraction and exponent, or inf / nan, with spaces around allowed.

let accepted = ["42", " 7 ", "\t-3.5\n", "+2", "0.125", "5.", ".5", "1e3", "1E-2",
                "2.5e+2", "inf", "-inf", "Inf", "nan", "NaN"]
for text in accepted
    print(tonumber(text))
end

// Everything else is null, including hexadecimal and the other forms the
// C library would read.
let rejected = ["", "   ", "abc", "12abc", "1,5", "0x10", "0X1F", "infinity",
                "nan(1)", "1e", "e3", "--1", "+-1", "1.2.3", ".", "-", "1e+"]
for text in rejected
    print(tonumber(text))
end

// What tostring prints reads back as the same number.
let values = [0.1, -2.75, 1000000000000000000000, 0.0000001, 1 / 3, math.huge, -math.huge]
for value in values
    print(tonumber(tostring(value)) == value)
end
print(tonumber(tostring(0 / 0)))

// Numbers and other values.
print(tonumber(12))
print(tonumber(true))
print(tonumber(null))
