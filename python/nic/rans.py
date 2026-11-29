"""Reference rANS coder; the C port must match it byte for byte.

32-bit state, PRECISION-bit frequencies, byte-wise renormalisation (the
ryg_rans byte variant).  The stream starts with the final encoder state as
4 big-endian bytes, followed by the renormalisation bytes in decode order.

A CDF has n + 2 entries; symbol n is the escape.  An out-of-range value v is
coded as the escape, then u = zigzag overflow (v < 0: -2v-1, v >= n: 2(v-n))
as a nibble count minus one and that many nibbles, low nibble first, each a
uniform 4-bit bypass symbol.
"""

from __future__ import annotations

from bisect import bisect_right

PRECISION = 16
TOTAL = 1 << PRECISION
RANS_L = 1 << 23
BYPASS_BITS = 4
_BYPASS_FREQ = 1 << (PRECISION - BYPASS_BITS)


class RansEncoder:
    def __init__(self):
        self._syms = []

    def _put(self, start, freq):
        self._syms.append((start, freq))

    def _put_bypass(self, v):
        self._put(v * _BYPASS_FREQ, _BYPASS_FREQ)

    def encode(self, value, cdf):
        n = len(cdf) - 2
        if 0 <= value < n:
            self._put(cdf[value], cdf[value + 1] - cdf[value])
            return
        self._put(cdf[n], cdf[n + 1] - cdf[n])
        u = -2 * value - 1 if value < 0 else 2 * (value - n)
        nibbles = []
        while True:
            nibbles.append(u & 15)
            u >>= 4
            if not u:
                break
        if len(nibbles) > 16:
            raise ValueError("escaped value out of range")
        self._put_bypass(len(nibbles) - 1)
        for nb in nibbles:
            self._put_bypass(nb)

    def finish(self):
        x = RANS_L
        out = bytearray()
        for start, freq in reversed(self._syms):
            x_max = ((RANS_L >> PRECISION) << 8) * freq
            while x >= x_max:
                out.append(x & 0xFF)
                x >>= 8
            x = ((x // freq) << PRECISION) + (x % freq) + start
        for _ in range(4):
            out.append(x & 0xFF)
            x >>= 8
        out.reverse()
        return bytes(out)


class RansDecoder:
    def __init__(self, data):
        if len(data) < 4:
            raise ValueError("rANS stream shorter than its state")
        self._d = data
        self._p = 4
        self._x = int.from_bytes(data[:4], "big")

    def _advance(self, start, freq):
        x = freq * (self._x >> PRECISION) + (self._x & (TOTAL - 1)) - start
        while x < RANS_L:
            if self._p >= len(self._d):
                raise ValueError("rANS stream truncated")
            x = (x << 8) | self._d[self._p]
            self._p += 1
        self._x = x

    def _bypass(self):
        v = (self._x & (TOTAL - 1)) >> (PRECISION - BYPASS_BITS)
        self._advance(v * _BYPASS_FREQ, _BYPASS_FREQ)
        return v

    def decode(self, cdf):
        n = len(cdf) - 2
        s = self._x & (TOTAL - 1)
        sym = bisect_right(cdf, s) - 1
        self._advance(cdf[sym], cdf[sym + 1] - cdf[sym])
        if sym < n:
            return sym
        count = self._bypass() + 1
        u = 0
        for i in range(count):
            u |= self._bypass() << (4 * i)
        return -((u + 1) >> 1) if u & 1 else n + (u >> 1)
