// The enum's dict is read-only at run time too, so it always agrees with the
// numbers the compiler put in the code. A write through a dict function is a
// runtime error.
enum Color { Red, Green, Blue }

print(Color)
dict.set(Color, "Red", 7)
print("not reached")
