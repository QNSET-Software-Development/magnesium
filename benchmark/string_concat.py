def main():
    text = ""
    for i in range(30000):
        text = text + "x"
    print(len(text))

    count = 0
    for char in text:
        if char == "x":
            count = count + 1
    print(count)

main()
