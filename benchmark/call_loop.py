def mix(a, b, c):
    scaled = b * 2
    return a + scaled - c

def main():
    total = 0
    for i in range(10000000):
        total = total + mix(i, 3, 1)
    print(total)

main()
