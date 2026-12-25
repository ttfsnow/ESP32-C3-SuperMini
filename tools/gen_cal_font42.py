"""Generate host/ble/cal_font42.js.

The 4.2" J-Calendar page in the BLE web host must use exactly the same dot
matrix glyphs and solar-term table as the firmware, so this script decodes the
u8g2 fonts in components/calendar/fonts/ (wqy16 / wqy12 GB2312) and re-emits
the glyphs needed by that page as JavaScript, plus the 24 solar term tables
from Lunar.c.

Usage:  python tools/gen_cal_font42.py
"""
import io
import os
import re

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FONTS = os.path.join(ROOT, "components", "calendar", "fonts")
LUNAR_C = os.path.join(ROOT, "components", "calendar", "Lunar.c")
OUT = os.path.join(ROOT, "host", "ble", "cal_font42.js")

# Characters the 4.2" page can draw with the dot matrix: everything else falls
# back to the browser font at runtime.
CHARS = (
    "星期一二三四五六七八九十第周距还有天今日号节早晚自习上午下"
    "晴多云阴小雨中大雨雪雷阵冰雹雾霾沙尘扬风级温湿高低东西南北偏转"
    "语文数学英体育美术科学综合德法心理音乐信息劳动书写作地理历史政治物化生"
    "℃度个倒计"
)


def load_font(path):
    """Decode a generated u8g2 font .c file into raw font bytes."""
    src = io.open(path, encoding="utf-8", errors="replace").read()
    body = src[src.index("="):]
    out = bytearray()
    for lit in re.findall(r'"((?:[^"\\]|\\.)*)"', body):
        i = 0
        while i < len(lit):
            c = lit[i]
            if c == "\\":
                nxt = lit[i + 1]
                if nxt in "01234567":
                    j = i + 1
                    d = ""
                    while j < len(lit) and len(d) < 3 and lit[j] in "01234567":
                        d += lit[j]
                        j += 1
                    out.append(int(d, 8) & 0xFF)
                    i = j
                    continue
                out.append({"n": 10, "r": 13, "t": 9, "\\": 92, '"': 34}.get(nxt, ord(nxt)))
                i += 2
                continue
            out.append(ord(c))
            i += 1
    return bytes(out)


class Font:
    def __init__(self, path):
        self.d = load_font(path)
        h = self.d
        self.b0, self.b1 = h[2], h[3]
        self.bpcw, self.bpch = h[4], h[5]
        self.bpcx, self.bpcy = h[6], h[7]
        self.bpcd = h[8]
        self.up = (h[17] << 8) | h[18]
        self.low = (h[19] << 8) | h[20]
        self.uni = (h[21] << 8) | h[22]

    def _bits(self, pos, cnt):
        idx, bit = pos
        val = 0
        for k in range(cnt):
            b = (self.d[idx] >> bit) & 1
            val |= b << k
            bit += 1
            if bit == 8:
                bit = 0
                idx += 1
        return val, (idx, bit)

    def _signed(self, pos, cnt):
        v, pos = self._bits(pos, cnt)
        return v - (1 << (cnt - 1)), pos

    def _word(self, off):
        return (self.d[off] << 8) | self.d[off + 1]

    def glyph_data(self, enc):
        base = 23
        if enc <= 255:
            if enc >= ord("a"):
                base += self.low
            elif enc >= ord("A"):
                base += self.up
            while True:
                if self.d[base + 1] == 0:
                    return None
                if self.d[base] == enc:
                    return base + 2
                base += self.d[base + 1]
        base += self.uni
        table = base
        while True:
            base += self._word(table)
            e = self._word(table + 2)
            table += 4
            if e >= enc:
                break
        while True:
            e = (self.d[base] << 8) | self.d[base + 1]
            if e == 0:
                return None
            if e == enc:
                return base + 3
            base += self.d[base + 2]

    def glyph(self, ch):
        """Return {w,h,x,y,dx,bitmap-hex} or None.

        The u8g2 RLE stores a (bg, fg) pair, then a 1 bit per repetition of the
        same pair; a 0 bit ends the run and the next pair is read.
        """
        g = self.glyph_data(ord(ch))
        if g is None:
            return None
        pos = (g, 0)
        w, pos = self._bits(pos, self.bpcw)
        h, pos = self._bits(pos, self.bpch)
        x, pos = self._signed(pos, self.bpcx)
        y, pos = self._signed(pos, self.bpcy)
        dx, pos = self._signed(pos, self.bpcd)
        bm = [[0] * w for _ in range(h)]
        cx = cy = 0

        def paint(cnt, val):
            nonlocal cx, cy
            rest = cnt
            while rest > 0:
                rem = w - cx
                cur = min(rem, rest)
                for k in range(cur):
                    if 0 <= cy < h and 0 <= cx + k < w:
                        bm[cy][cx + k] = val
                cx += cur
                rest -= cur
                if cx >= w:
                    cx = 0
                    cy += 1

        if w > 0 and h > 0:
            for _ in range(4000):
                a, pos = self._bits(pos, self.b0)
                b, pos = self._bits(pos, self.b1)
                while True:
                    paint(a, 0)
                    paint(b, 1)
                    term, pos = self._bits(pos, 1)
                    if term == 0:
                        break
                if cy >= h:
                    break
        stride = (w + 7) // 8
        data = bytearray(stride * h)
        for r in range(h):
            for c in range(w):
                if bm[r][c]:
                    data[r * stride + (c >> 3)] |= 0x80 >> (c & 7)
        return {"w": w, "h": h, "x": x, "y": y, "dx": dx, "b": data.hex()}


def build(font, chars):
    out = []
    for ch in chars:
        g = font.glyph(ch)
        if not g:
            continue
        out.append('\t"%s": {"w":%d,"h":%d,"x":%d,"y":%d,"dx":%d,"b":"%s"}'
                   % (ch, g["w"], g["h"], g["x"], g["y"], g["dx"], g["b"]))
    return ",\n".join(out)


def parse_lunar_tables():
    src = io.open(LUNAR_C, encoding="utf-8", errors="replace").read()
    bits = src[src.index("YearMonthBit[160]"):]
    bits = bits[bits.index("{"):bits.index("};")]
    values = [int(v, 16) for v in re.findall(r"0x([0-9A-Fa-f]{2})", bits)]
    # 2000..2050 is 51 years * 3 bytes = 153 initialisers; the C compiler zero
    # pads the rest, mirror that here.
    while len(values) < 160:
        values.append(0)
    days = src[src.index("static const uint8_t days[24]"):]
    days = days[days.index("{"):days.index("};")]
    day_values = [int(v) for v in re.findall(r"\d+", days)]
    names = src[src.index("JieQiStr[24][7]"):]
    names = names[names.index("{"):names.index("};")]
    jq_names = re.findall(r'"([^"]+)"', names)
    assert len(values) == 160, len(values)
    assert len(day_values) == 24, len(day_values)
    assert len(jq_names) == 24, len(jq_names)
    return values, day_values, jq_names


def js_list(values):
    lines = []
    for i in range(0, len(values), 16):
        lines.append("  " + ",".join(str(v) for v in values[i:i + 16]) + ",")
    return "\n".join(lines)


def main():
    f16 = Font(os.path.join(FONTS, "u8g2_font_wqy16_t_gb2312.c"))
    f12 = Font(os.path.join(FONTS, "u8g2_font_wqy12_t_gb2312.c"))
    bits, days, jq_names = parse_lunar_tables()

    header = (
        "/* Extra WenQuanYi bitmap glyphs + solar term tables for the 4.2\" page.\n"
        " * Generated by tools/gen_cal_font42.py from the firmware fonts\n"
        " * (wqy16/wqy12 GB2312) and Lunar.c, so the browser preview uses exactly\n"
        " * the same dot matrix and 节气 data as the device. Do not edit by hand. */\n"
    )
    js = (header
          + "Object.assign(CAL_CJK, {\n" + build(f16, CHARS) + "\n});\n\n"
          + "Object.assign(CAL_CJK9, {\n" + build(f12, CHARS) + "\n});\n\n"
          + "const CAL42_JIEQI_NAMES = [" + ", ".join("'%s'" % n for n in jq_names) + "];\n\n"
          + "const CAL42_JIEQI_DAYS = [" + ", ".join(str(d) for d in days) + "];\n\n"
          + "/* 24 solar terms bit table, years 2000..2050 (Lunar.c YearMonthBit). */\n"
          + "const CAL42_JIEQI_BITS = [\n" + js_list(bits) + "\n];\n")
    io.open(OUT, "w", encoding="utf-8", newline="\n").write(js)
    print("wrote %s (%d bytes)" % (OUT, len(js)))


if __name__ == "__main__":
    main()
