// Something other than a name in a struct is reported where it stands,
// and the rest of the file adds no errors of its own.
struct Point
    x
    5
end
print("after")
