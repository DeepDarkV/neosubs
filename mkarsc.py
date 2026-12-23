#!/usr/bin/env python3
"""生成最小 resources.arsc（两个字符串资源：app_name / app_description）。

不依赖 aapt2：手工拼 ResTable，供 manifest 的 android:label / android:description 引用。
资源 id：0x7f010000 = app_name，0x7f010001 = app_description。
"""
import struct
import sys

TYPE_STRING = 0x03


def u16(v):
    return struct.pack("<H", v & 0xFFFF)


def u32(v):
    return struct.pack("<I", v & 0xFFFFFFFF)


def str_pool(strings, utf8=True):
    """ResStringPool（UTF-8 编码）。"""
    data = b""
    offsets = []
    for s in strings:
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
    count = len(strings)
    strings_start = 28 + 4 * count
    body = b"".join(u32(o) for o in offsets) + data
    size = 28 + len(body)
    pad = (-size) % 4
    header = (u16(0x0001) + u16(28) + u32(size + pad) +
              u32(count) + u32(0) + u32(0x00000100) +
              u32(strings_start) + u32(0))
    return header + body + b"\x00" * pad


def config():
    """ResTable_config：默认配置，size=64。"""
    return u32(64) + b"\x00" * 60


def type_spec(type_id, entry_count):
    return (u16(0x0202) + u16(16) + u32(16 + 4 * entry_count) +
            bytes([type_id, 0]) + u16(0) + u32(entry_count) +
            b"".join(u32(0) for _ in range(entry_count)))


def type_chunk(type_id, key_indices, value_indices):
    count = len(key_indices)
    cfg = config()
    header_size = 20 + len(cfg)  # 8 + id/res0/res1 + count + start + config
    offsets = b"".join(u32(i * 16) for i in range(count))
    entries_start = header_size + 4 * count
    entries = b""
    for i in range(count):
        entries += u16(8) + u16(0) + u32(key_indices[i])          # ResTable_entry
        entries += u16(8) + bytes([0, TYPE_STRING]) + u32(value_indices[i])  # Res_value
    size = header_size + 4 * count + len(entries)
    return (u16(0x0201) + u16(header_size) + u32(size) +
            bytes([type_id, 0]) + u16(0) + u32(count) + u32(entries_start) +
            cfg + offsets + entries)


def build(app_name, description, pkg="com.eta.neosubs"):
    values = [app_name, description]
    value_pool = str_pool(values)
    type_pool = str_pool(["string"])
    key_pool = str_pool(["app_name", "app_description"])

    body = type_pool + key_pool
    body += type_spec(1, 2)
    body += type_chunk(1, [0, 1], [0, 1])

    pkg_header = (u16(0x0200) + u16(0x120) + u32(0x120 + len(body)) +
                  u32(0x7F) +
                  pkg.encode("utf-16-le").ljust(256, b"\x00")[:256] +
                  u32(0x120) +              # typeStrings
                  u32(1) +                  # lastPublicType
                  u32(0x120 + len(type_pool)) +  # keyStrings
                  u32(2) +                  # lastPublicKey
                  u32(0))                   # typeIdOffset
    package = pkg_header + body
    total = 12 + len(package) + len(value_pool)
    header = u16(0x0002) + u16(12) + u32(total) + u32(1)
    return header + package + value_pool


def main(out):
    name = "NeoPlayer 内嵌字幕翻译"
    desc = "让 NeoPlayer 的翻译当前字幕支持内嵌文本字幕（提取为临时 SRT 后交给应用自身翻译）"
    data = build(name, desc)
    with open(out, "wb") as f:
        f.write(data)
    print("wrote", out, len(data), "bytes")


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "resources.arsc")
