"""将完整节点排入 4 KiB NOR 块。 Preserve whole nodes and check their CRCs."""
from pathlib import Path
import struct
import sys
import zlib

BLOCK = 4096
SIZE = 15 * 1024 * 1024
MARKER = bytes.fromhex("851903200c000000b1b01ee4")


def crc(data):
    return zlib.crc32(data, 0xffffffff) ^ 0xffffffff


def nodes(data, block):
    for start in range(0, len(data), block):
        page = data[start:start + block]
        if not page.startswith(MARKER):
            raise ValueError(f"missing cleanmarker at {start:#x}")
        pos = len(MARKER)
        while pos < len(page):
            if page[pos:] == b"\xff" * (len(page) - pos):
                break
            magic, kind, size, check = struct.unpack_from("<HHII", page, pos)
            node = page[pos:pos + size]
            if magic != 0x1985 or len(node) != size or crc(node[:8]) != check:
                raise ValueError(f"bad header at {start + pos:#x}")
            if kind == 0xe002:
                body, payload = node[:60], node[68:]
                data_crc, node_crc = struct.unpack_from("<II", node, 60)
            elif kind == 0xe001:
                body, payload = node[:32], node[40:]
                node_crc, data_crc = struct.unpack_from("<II", node, 32)
            else:
                raise ValueError(f"unexpected node {kind:#x}")
            if crc(body) != node_crc or crc(payload) != data_crc:
                raise ValueError(f"bad CRC at {start + pos:#x}")
            yield node
            pos += (size + 3) & ~3


def verify_files(image, root):
    names = {1: root}
    files = {}
    for node in nodes(image, BLOCK):
        if node[2:4] == b"\x01\xe0":
            parent, _, ino = struct.unpack_from("<III", node, 12)
            names[ino] = names[parent] / node[40:].decode()
            continue
        ino = struct.unpack_from("<I", node, 12)[0]
        path = names[ino]
        if path.is_dir():
            continue
        offset, packed, size, compression = struct.unpack_from("<IIIB", node, 44)
        content = files.setdefault(path, bytearray())
        if compression or packed != size or size != len(node) - 68 or offset != len(content):
            raise ValueError(f"invalid file fragment: {path} at {offset}")
        content.extend(node[68:])
    if set(files) != {p for p in root.rglob("*") if p.is_file()}:
        raise ValueError("file list mismatch")
    for path, content in files.items():
        if path.read_bytes() != content:
            raise ValueError(f"file content mismatch: {path}")
    print(f"Verified {len(files)} files, {len(image)} bytes")


def main(source, dest, root):
    original = list(nodes(Path(source).read_bytes(), 8192))
    image = bytearray((MARKER + b"\xff" * (BLOCK - len(MARKER))) * (SIZE // BLOCK))
    pos = len(MARKER)
    for node in original:
        if pos % BLOCK == 0 or pos % BLOCK + len(node) > BLOCK:
            pos = ((pos + BLOCK - 1) // BLOCK) * BLOCK + len(MARKER)
        if len(node) > BLOCK - len(MARKER) or pos + len(node) > SIZE - 8 * BLOCK:
            raise ValueError("insufficient NOR space")
        image[pos:pos + len(node)] = node
        pos += (len(node) + 3) & ~3
    if not original or list(nodes(image, BLOCK)) != original:
        raise ValueError("JFFS2 verification failed")
    Path(dest).write_bytes(image)
    verify_files(Path(dest).read_bytes(), Path(root))


if __name__ == "__main__":
    main(*sys.argv[1:])
