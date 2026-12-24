#!/usr/bin/env python3
"""Check the board tool and the FIT-contained rootfs without extracting files.

检查板端工具与 FIT 内的根文件系统，不将归档解压到磁盘。
"""
import ctypes
import gzip
import hashlib
import pathlib
import struct
import subprocess
import sys


def main():
    if len(sys.argv) not in (3, 4):
        raise ValueError("Usage: verify_flash_rootfs.py IMAGES_DIR PETALINUX_DIR [BASELINE_MANIFEST]")
    images = pathlib.Path(sys.argv[1])
    install = pathlib.Path(sys.argv[2])
    if len(sys.argv) == 4 and pathlib.Path(sys.argv[3]).is_file():
        def packages(path):
            return {line.split()[0] for line in path.read_text().splitlines() if line.strip()}
        before = packages(pathlib.Path(sys.argv[3]))
        after = packages(images / "rootfs.manifest")
        removed = sorted(before - after)
        if removed:
            raise ValueError("Existing packages removed: " + ", ".join(removed))
        print("PASS: all {} existing runtime packages retained".format(len(before)))
        print("Added packages: " + ", ".join(sorted(after - before)))
    archive = (images / "rootfs.cpio").read_bytes()
    result = subprocess.run(["cpio", "-i", "--to-stdout", "--quiet", "usr/bin/dumpimage"],
                            input=archive, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, check=True)
    tool = result.stdout
    if (len(tool) < 20 or tool[:6] != b"\x7fELF\x01\x01"
            or struct.unpack_from("<H", tool, 18)[0] != 40):
        raise ValueError("rootfs dumpimage is missing or is not a little-endian ARM32 ELF")
    fit = (images / "image.ub").read_bytes()
    if not 0 < len(fit) <= 16 * 1024 * 1024:
        raise ValueError("image.ub does not fit the existing 16 MiB kernel partition")
    library = install / "components/yocto/source/arm/buildtools/sysroots/x86_64-petalinux-linux/usr/lib/libfdt.so.1"
    lib = ctypes.CDLL(str(library))
    lib.fdt_check_header.argtypes = [ctypes.c_void_p]
    lib.fdt_path_offset.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    lib.fdt_first_subnode.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.fdt_next_subnode.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.fdt_getprop.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_char_p,
                              ctypes.POINTER(ctypes.c_int)]
    lib.fdt_getprop.restype = ctypes.c_void_p
    buf = ctypes.create_string_buffer(fit)
    if lib.fdt_check_header(buf) != 0:
        raise ValueError("Invalid FIT header")

    def prop(node, name):
        size = ctypes.c_int()
        ptr = lib.fdt_getprop(buf, node, name.encode(), ctypes.byref(size))
        return ctypes.string_at(ptr, size.value) if ptr and size.value >= 0 else None

    parent = lib.fdt_path_offset(buf, b"/images")
    if parent < 0:
        raise ValueError("FIT /images not found")
    node = lib.fdt_first_subnode(buf, parent)
    matched = False
    while node >= 0:
        if prop(node, "type") == b"ramdisk\0":
            if prop(node, "compression") != b"gzip\0":
                raise ValueError("Unexpected ramdisk compression")
            if gzip.decompress(prop(node, "data")) != archive:
                raise ValueError("FIT ramdisk does not match rootfs.cpio")
            matched = True
        node = lib.fdt_next_subnode(buf, node)
    if not matched:
        raise ValueError("FIT has no ramdisk")
    print("PASS: /usr/bin/dumpimage is an ARM32 executable in rootfs.cpio")
    print("PASS: image.ub contains exactly this rootfs and fits the 16 MiB partition")
    print("image.ub bytes: {}".format(len(fit)))
    print("image.ub sha256: {}".format(hashlib.sha256(fit).hexdigest()))


if __name__ == "__main__":
    main()
