// bit: operations on the unsigned 32-bit pattern of whole numbers.
print("band:", bit.band(0xFF, 0x0F), bit.band(0xFFFF0000, 0x00FFFF00), bit.band(5))
print("bor:", bit.bor(0xFF000000, 0x00FF00FF), bit.bor(1, 2, 4))
print("bxor:", bit.bxor(0xF0, 0xFF), bit.bxor(1, 2, 4))
print("bnot:", bit.bnot(0), bit.bnot(0xFFFFFFFF), bit.bnot(-1))
print("lshift:", bit.lshift(1, 31), bit.lshift(1, 32), bit.lshift(0xFF, 4), bit.lshift(16, -2))
print("rshift:", bit.rshift(0x80000000, 31), bit.rshift(-1, 28), bit.rshift(1, 32))
print("arshift:", bit.arshift(0x80000000, 1), bit.arshift(-16, 2), bit.arshift(0x40000000, 1), bit.arshift(0x80000000, 40))
let r, g, b = 0x12, 0x34, 0x56
let rgb = bit.bor(bit.lshift(r, 16), bit.lshift(g, 8), b)
print("color:", rgb, bit.band(bit.rshift(rgb, 8), 0xFF))
print("wrap:", bit.band(0x1_0000_0001, 0xFFFFFFFF), bit.band(-1, 0xFF))
