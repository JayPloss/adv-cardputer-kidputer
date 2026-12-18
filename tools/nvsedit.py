"""Minimal ESP-IDF NVS (v2 pages) reader and string/u8 appender. Prints keys and sizes, never values of
strings unless asked by key name. Usage:
  nvsedit.py list <in.bin>
  nvsedit.py add <in.bin> <out.bin> <namespace> <json-file of {"set_u8": {k: v}, "set_str": {k: v}}>
"""
import json, struct, sys, zlib

PAGE = 4096
ENTRIES = 126
EMPTY, WRITTEN, ERASED = 3, 2, 0
T_U8, T_STR = 0x01, 0x21
ACTIVE, FULL = 0xFFFFFFFE, 0xFFFFFFFC


def crc(data):
    return zlib.crc32(data, 0xFFFFFFFF)  # = esp_rom_crc32_le(0xffffffff, ...)


def entry_crc(e):
    return crc(e[0:4] + e[8:32])


class Page:
    def __init__(self, buf, off):
        self.buf, self.off = buf, off

    @property
    def state(self):
        return struct.unpack_from("<I", self.buf, self.off)[0]

    @property
    def seq(self):
        return struct.unpack_from("<I", self.buf, self.off + 4)[0]

    def bit(self, i):
        b = self.buf[self.off + 32 + i // 4]
        return (b >> ((i % 4) * 2)) & 3

    def setbit(self, i, v):
        p = self.off + 32 + i // 4
        sh = (i % 4) * 2
        self.buf[p] = (self.buf[p] & ~(3 << sh)) | (v << sh)

    def entry(self, i):
        o = self.off + 64 + 32 * i
        return self.buf[o:o + 32]

    def put(self, i, data):
        o = self.off + 64 + 32 * i
        self.buf[o:o + 32] = data


def items(buf):
    out = []
    for p in range(len(buf) // PAGE):
        page = Page(buf, p * PAGE)
        if page.state in (0xFFFFFFFF,):
            continue
        i = 0
        while i < ENTRIES:
            if page.bit(i) != WRITTEN:
                i += 1
                continue
            e = bytes(page.entry(i))
            ns, typ, span, chunk = e[0], e[1], e[2], e[3]
            stored = struct.unpack_from("<I", e, 4)[0]
            key = e[8:24].split(b"\0")[0].decode(errors="replace")
            ok = stored == entry_crc(e)
            val = None
            if typ == T_STR:
                size, _, dcrc = struct.unpack_from("<HHI", e, 24)
                raw = b"".join(bytes(page.entry(i + k)) for k in range(1, span))[:size]
                ok = ok and crc(raw) == dcrc
                val = raw
            elif typ in (0x01, 0x11):
                val = e[24]
            elif typ in (0x02, 0x12):
                val = struct.unpack_from("<H", e, 24)[0]
            elif typ in (0x04, 0x14):
                val = struct.unpack_from("<I", e, 24)[0]
            out.append(dict(page=p, idx=i, ns=ns, type=typ, span=max(span, 1), key=key, ok=ok, val=val))
            i += max(span, 1)
    return out


def ns_index(its, name):
    for it in its:
        if it["ns"] == 0 and it["key"] == name:
            return it["val"]
    raise SystemExit(f"namespace {name} not found")


def make_entry(ns, typ, span, key, data8):
    e = bytearray(b"\xff" * 32)
    e[0], e[1], e[2], e[3] = ns, typ, span, 0xFF
    k = key.encode()
    assert len(k) < 16
    e[8:24] = k + b"\0" * (16 - len(k))
    e[24:32] = data8
    struct.pack_into("<I", e, 4, entry_crc(bytes(e)))
    return bytes(e)


def active_page(buf):
    pages = [Page(buf, p * PAGE) for p in range(len(buf) // PAGE)]
    act = [pg for pg in pages if pg.state == ACTIVE]
    if len(act) != 1:
        raise SystemExit(f"expected one active page, found {len(act)}")
    return act[0]


def first_free(page):
    # Entries are written in order; free space is the tail after the last non-empty slot.
    last = -1
    for i in range(ENTRIES):
        if page.bit(i) != EMPTY:
            last = i
    return last + 1


def write_items(buf, page, slot, entries):
    for e in entries:
        page.put(slot, e)
        page.setbit(slot, WRITTEN)
        slot += 1
    return slot


def main():
    cmd = sys.argv[1]
    buf = bytearray(open(sys.argv[2], "rb").read())
    if cmd == "list":
        its = items(buf)
        for it in its:
            show = it["val"] if it["type"] != T_STR else f"<{len(it['val'])} bytes>"
            if it["type"] == T_STR and it["key"].startswith("ssid"):
                show = it["val"].rstrip(b"\0").decode(errors="replace")
            print(f"p{it['page']} #{it['idx']:3} ns={it['ns']} t={it['type']:#04x} {it['key']:16} ok={it['ok']} {show}")
        page = active_page(buf)
        print("active page seq", page.seq, "free slots", ENTRIES - first_free(page))
        return
    out_path, nsname, spec = sys.argv[3], sys.argv[4], json.load(open(sys.argv[5]))
    its = items(buf)
    ns = ns_index(its, nsname)
    page = active_page(buf)
    slot = first_free(page)
    need = len(spec.get("set_u8", {})) + sum(1 + (len(v.encode()) + 1 + 31) // 32 for v in spec.get("set_str", {}).values())
    if slot + need > ENTRIES:
        raise SystemExit(f"not enough room in the active page: {ENTRIES - slot} free, {need} needed")
    def erase_old(key):
        for it in its:
            if it["ns"] == ns and it["key"] == key:
                pg = Page(buf, it["page"] * PAGE)
                for k in range(it["span"]):
                    pg.setbit(it["idx"] + k, ERASED)
    for key, value in spec.get("set_str", {}).items():
        raw = value.encode() + b"\0"
        span = 1 + (len(raw) + 31) // 32
        head = make_entry(ns, T_STR, span, key, struct.pack("<HHI", len(raw), 0xFFFF, crc(raw)))
        body = raw + b"\xff" * ((span - 1) * 32 - len(raw))
        new = [head] + [body[k * 32:(k + 1) * 32] for k in range(span - 1)]
        erase_old(key)
        slot = write_items(buf, page, slot, new)
    for key, value in spec.get("set_u8", {}).items():
        erase_old(key)
        slot = write_items(buf, page, slot, [make_entry(ns, T_U8, 1, key, bytes([value]) + b"\xff" * 7)])
    open(out_path, "wb").write(buf)


main()
