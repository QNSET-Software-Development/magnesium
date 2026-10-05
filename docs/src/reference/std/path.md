# path

Path manipulation without touching the filesystem.

## path.join(...)

Join path segments with `/`, on every platform. Windows accepts `/` as well.

```magnesium
let file = path.join("assets", "sprites", "player.png")
print(file)  // assets/sprites/player.png
```

## path.basename(p)

Return the file name from a path.

```magnesium
print(path.basename("assets/player.png"))  // player.png
```

## path.dirname(p)

Return the directory portion of a path, or `.` for a bare file name.

```magnesium
print(path.dirname("assets/player.png"))  // assets
print(path.dirname("player.png"))         // .
```

## path.ext(p)

Return the file extension, including the dot, or `""` when there is none.

```magnesium
print(path.ext("player.png"))      // .png
print(path.ext("archive.tar.gz"))  // .gz
print(path.ext("README"))          // (empty string)
```
