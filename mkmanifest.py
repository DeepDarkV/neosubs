#!/usr/bin/env python3
"""生成模块 APK 需要的二进制 AndroidManifest.xml（AXML），不依赖 aapt2。"""
import struct
import sys

ANDROID_NS = "http://schemas.android.com/apk/res/android"
PREFIX = "android"

RES = {
    "name": 0x01010003,
    "label": 0x01010001,
    "value": 0x01010024,
    "versionCode": 0x0101021b,
    "versionName": 0x0101021c,
    "minSdkVersion": 0x0101020c,
    "targetSdkVersion": 0x01010270,
    "hasCode": 0x0101000c,
    "extractNativeLibs": 0x010104ea,
    "exported": 0x01010010,
    "description": 0x01010020,
}

TYPE_STRING = 0x03
TYPE_REF = 0x01
TYPE_INT_DEC = 0x10
NO_ENTRY = 0xFFFFFFFF


def u16(v):
    return struct.pack("<H", v & 0xFFFF)


def u32(v):
    return struct.pack("<I", v & 0xFFFFFFFF)


class Pool:
    def __init__(self):
        self.items = []
        self.index = {}
        self.ids = []

    def add(self, s, rid=0):
        if s in self.index:
            i = self.index[s]
            if rid and not self.ids[i]:
                self.ids[i] = rid
            return i
        i = len(self.items)
        self.items.append(s)
        self.index[s] = i
        self.ids.append(rid)
        return i

    def encode(self):
        data = b""
        offsets = []
        for s in self.items:
            raw = s.encode("utf-8")
            utf16_len = len(s.encode("utf-16-le")) // 2
            offsets.append(len(data))
            if utf16_len > 0x7FFF:
                data += u16(0x8000 | (utf16_len >> 16)) + u16(utf16_len & 0xFFFF)
            else:
                data += bytes([utf16_len])
            if len(raw) > 0x7F:
                data += bytes([0x80 | (len(raw) >> 8), len(raw) & 0xFF])
            else:
                data += bytes([len(raw)])
            data += raw + b"\x00"
        count = len(self.items)
        strings_start = 28 + 4 * count
        body = b"".join(u32(o) for o in offsets) + data
        size = 28 + len(body)
        pad = (-size) % 4
        header = (u16(0x0001) + u16(28) + u32(size + pad) +
                  u32(count) + u32(0) + u32(0x00000100) +
                  u32(strings_start) + u32(0))
        return header + body + b"\x00" * pad

    def resmap(self):
        count = len(self.items)
        out = u16(0x0180) + u16(8) + u32(8 + 4 * count)
        out += b"".join(u32(i) for i in self.ids)
        return out


class Axml:
    def __init__(self):
        self.pool = Pool()
        self.chunks = []

    def ns_start(self, prefix, uri):
        self.chunks.append(u16(0x0100) + u16(16) + u32(24) + u32(1) + u32(NO_ENTRY) +
                           u32(self.pool.add(prefix)) + u32(self.pool.add(uri)))

    def ns_end(self, prefix, uri):
        self.chunks.append(u16(0x0101) + u16(16) + u32(24) + u32(1) + u32(NO_ENTRY) +
                           u32(self.pool.add(prefix)) + u32(self.pool.add(uri)))

    def start(self, name, attrs, ns=None):
        """attrs: list of (ns_uri_or_None, attr_name, kind, value)"""
        name_i = self.pool.add(name)
        ns_i = self.pool.add(ns) if ns else NO_ENTRY
        encoded = []
        for (ans, aname, kind, value) in attrs:
            ans_i = self.pool.add(ans) if ans else NO_ENTRY
            aname_i = self.pool.add(aname, RES.get(aname, 0))
            if kind == "s":
                val_i = self.pool.add(value)
                encoded.append((ans_i, aname_i, val_i, TYPE_STRING, val_i))
            elif kind == "ref":
                encoded.append((ans_i, aname_i, NO_ENTRY, TYPE_REF, int(value)))
            else:
                encoded.append((ans_i, aname_i, NO_ENTRY, TYPE_INT_DEC, int(value)))
        size = 16 + 20 + 20 * len(encoded)
        body = u32(ns_i) + u32(name_i)
        body += u16(20) + u16(20) + u16(len(encoded)) + u16(0) + u16(0) + u16(0)
        for (ans_i, aname_i, raw_i, dtype, data) in encoded:
            body += u32(ans_i) + u32(aname_i) + u32(raw_i)
            body += u16(8) + bytes([0, dtype]) + u32(data)
        self.chunks.append(u16(0x0102) + u16(16) + u32(size) + u32(1) + u32(NO_ENTRY) + body)

    def end(self, name, ns=None):
        name_i = self.pool.add(name)
        ns_i = self.pool.add(ns) if ns else NO_ENTRY
        self.chunks.append(u16(0x0103) + u16(16) + u32(24) + u32(1) + u32(NO_ENTRY) +
                           u32(ns_i) + u32(name_i))

    def build(self):
        # 先填充 pool，再编码；chunks 中的索引在 start/end 时已固定
        pool = self.pool.encode()
        resmap = self.pool.resmap()
        body = pool + resmap + b"".join(self.chunks)
        return u16(0x0003) + u16(8) + u32(8 + len(body)) + body


def main(out):
    pkg = "com.eta.neosubs"
    desc = ("让 NeoPlayer 的“翻译当前字幕”支持视频内嵌文本字幕：点击翻译时用应用自带的 libffmpeg "
            "把内嵌字幕提取为临时 SRT，再交给应用本身的翻译流程。仅作用于 live.alist.mpv.gp。")
    a = Axml()
    a.ns_start(PREFIX, ANDROID_NS)
    a.start("manifest", [
        (None, "package", "s", pkg),
        (ANDROID_NS, "versionCode", "i", 10002),
        (ANDROID_NS, "versionName", "s", "1.00.02"),
    ])
    a.start("uses-sdk", [
        (ANDROID_NS, "minSdkVersion", "i", 29),
        (ANDROID_NS, "targetSdkVersion", "i", 36),
    ])
    a.end("uses-sdk")
    a.start("application", [
        (ANDROID_NS, "label", "ref", 0x7f010000),
        (ANDROID_NS, "description", "ref", 0x7f010001),
        (ANDROID_NS, "hasCode", "i", 1),
        (ANDROID_NS, "extractNativeLibs", "i", 1),
    ])
    for name, value in [
        ("xposedmodule", "true"),
        ("xposeddescription", desc),
        ("xposedminversion", "93"),
        ("xposedscope", "live.alist.mpv.gp"),
    ]:
        a.start("meta-data", [
            (ANDROID_NS, "name", "s", name),
            (ANDROID_NS, "value", "s", value),
        ])
        a.end("meta-data")
    a.end("application")
    a.end("manifest")
    a.ns_end(PREFIX, ANDROID_NS)
    data = a.build()
    with open(out, "wb") as f:
        f.write(data)
    print("wrote", out, len(data), "bytes")

if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "/workspace/ns/AndroidManifest.xml")
