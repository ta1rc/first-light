"""The chip's arithmetic written a second time, a whole picture at once, to compare the Verilog against."""

import numpy as np

from chip.gamma import TABLE

IDENTITY = [256, 0, 0, 0, 256, 0, 0, 0, 256]


def develop(raw, black=64, gains=(256, 256, 256), matrix=IDENTITY, linear=False):
    """Raw RGGB, 10 bits, to the two NV12 planes."""
    h, w = raw.shape
    yy, xx = np.mgrid[:h, :w]
    red, blue = (yy % 2 == 0) & (xx % 2 == 0), (yy % 2 == 1) & (xx % 2 == 1)
    gain = np.where(red, gains[0], np.where(blue, gains[2], gains[1]))
    p = np.minimum(np.maximum(raw.astype(int) - black, 0) * gain >> 8, 1023)

    e = np.pad(p, 1, mode="reflect")
    n, s, west, east = e[:-2, 1:-1], e[2:, 1:-1], e[1:-1, :-2], e[1:-1, 2:]
    row, col = (west + east + 1) >> 1, (n + s + 1) >> 1
    cross = (n + s + west + east + 2) >> 2
    diag = (e[:-2, :-2] + e[:-2, 2:] + e[2:, :-2] + e[2:, 2:] + 2) >> 2
    even_row = yy % 2 == 0
    r = np.select([red, blue, even_row], [p, diag, row], col)
    g = np.where(red | blue, cross, p)
    b = np.select([blue, red, even_row], [p, diag, col], row)

    m = np.array(matrix).reshape(3, 3)
    rgb = np.clip((np.stack([r, g, b], -1) @ m.T + 128) >> 8, 0, 1023)
    r, g, b = np.moveaxis(rgb >> 2 if linear else np.array(TABLE)[rgb], -1, 0)
    luma = (66 * r + 129 * g + 25 * b + 4224) >> 8
    cb = (112 * b - 74 * g - 38 * r + 32896) >> 8
    cr = (112 * r - 94 * g - 18 * b + 32896) >> 8

    def quarter(c):
        return (c[::2, ::2] + c[::2, 1::2] + c[1::2, ::2] + c[1::2, 1::2] + 2) >> 2

    return luma.astype(np.uint8), np.stack([quarter(cb), quarter(cr)], -1).reshape(h // 2, w).astype(np.uint8)
