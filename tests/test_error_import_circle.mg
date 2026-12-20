// Files that import each other in a circle are an error in each of them.
import "tests/modules/circle_a"
print("not reached")
