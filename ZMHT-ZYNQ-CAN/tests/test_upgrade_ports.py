"""Independent V0.1 wire client for the local, no-hardware C fixture."""
import hashlib
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from contextlib import ExitStack

HOST = '127.0.0.1'
U32 = struct.Struct('>I')
ZERO = U32.pack(0)
BIT = (Path(os.environ['ZMHT_TEST_BIT']).read_bytes() if 'ZMHT_TEST_BIT' in os.environ
       else bytes.fromhex('00090ff00ff00ff00ff0000001') +
       b'a\x00\x01x' + b'b\x00\x057z045' + b'c\x00\x01x' + b'd\x00\x01x' +
       b'e' + U32.pack(4096) + bytes(range(256))*16)


def frame(cmd, body=b'', counter=1, sync=0x03ccf0ff):
    h = struct.pack('>IIHH', sync, len(body), counter, cmd)
    return h + bytes(h[i] ^ h[i+4] ^ h[i+8] for i in range(4)) + body


def exact(sock, n):
    data = bytearray()
    while len(data) < n:
        part = sock.recv(n-len(data))
        assert part
        data.extend(part)
    return bytes(data)


def response(sock, cmd, counter=1, length=36):
    data = exact(sock, 16+length)
    body = data[16:]
    assert data == frame(cmd, body, counter, 0x05ccf0ff)
    if length == 4:
        return U32.unpack(body)[0]
    return struct.unpack_from('>9I', body), body[36:]


def run(mode):
    fail = mode == "conflict"
    with tempfile.TemporaryDirectory() as root, ExitStack() as stack:
        program = [str(Path(sys.argv[1]).resolve())] + [mode]
        proc = stack.enter_context(subprocess.Popen(program, stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, cwd=root))
        udp, *ports = map(int, proc.stdout.readline().split())

        def connect(port, source=HOST):
            s = socket.create_connection((HOST, ports[port-9005]), 3, (source, 0))
            return stack.enter_context(s)

        discovery = stack.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
        discovery.settimeout(3)
        discovery.sendto(struct.pack('>IHHI', 0x5a4d4854, 1, 1, 42), (HOST, udp))
        data = discovery.recv(128)
        assert len(data) == 116 and data[:12] == struct.pack('>IHHI', 0x5a4d4854, 1, 2, 42)
        assert struct.unpack_from('>4H', data, 84) == (9005,9006,9007,9008)
        assert U32.unpack_from(data, 96)[0] & 1 == (not fail)
        can_rx, can_tx = connect(9010), connect(9009)

        def can_version():
            can_tx.sendall(frame(0xff05, U32.pack(0xaa), 9))
            assert response(can_rx, 0xff05, 9, 4) == 0x20260701

        time.sleep(.05)
        can_version()
        if not fail:
            rx, tx = connect(9006), connect(9005)
            event = connect(9007)
            status = frame(0x205, ZERO)
            assert status[:16].hex() == '03ccf0ff000000040001020503cdf2fe'
            tx.sendall(b'junk'+status[:12]+bytes(4)+frame(0x200, counter=65535)[:6])
            time.sleep(.01)
            tx.sendall(frame(0x200, counter=65535)[6:]+status)
            fields, ext = response(rx, 0x200, 65535, 88)
            assert fields == (0,)*9 and U32.unpack_from(ext)[0] == 1
            assert ext[4:36] == data[12:28]+data[100:116] and U32.unpack_from(ext,40)[0] == 2048
            assert response(rx, 0x205)[0] == (0,)*9
            # A second host cannot displace the active pair.
            assert connect(9006, '127.0.0.2').recv(1) == b''
            tx.sendall(frame(0xff05, U32.pack(0xaa)))
            assert response(rx, 0xff05)[0][7] == 4
            begin = frame(0x201, struct.pack('>III',1,len(BIT),2048)+hashlib.sha256(BIT).digest())
            can_tx.sendall(begin)
            can_version()
            tx.sendall(begin)
            fields, _ = response(rx, 0x201)
            sid = fields[0]
            assert sid and fields[1:3] == (0,1)
            for offset in range(0,len(BIT),2048):
                buf = BIT[offset:offset+2048]
                packet = frame(0x202, struct.pack('>4I',sid,offset,len(buf),zlib.crc32(buf))+buf, 0)
                if not offset:
                    tx.sendall(packet)
                    assert response(rx, 0x202, 0)[0][4] == 2048
                    tx.sendall(packet[:31])
                    tx.close()
                    rx.close()
                    rx, tx = connect(9006), connect(9005)
                    tx.sendall(status)
                    assert response(rx, 0x205)[0][4] == 2048
                    can_version()
                tx.sendall(packet)
                fields, _ = response(rx, 0x202, 0)
                assert fields[1] == 0 and fields[3] == fields[4] == offset+len(buf)
            tx.sendall(frame(0x203,U32.pack(sid)))
            assert response(rx, 0x203)[0][1] == 1
            for _ in range(300):
                tx.sendall(status)
                fields, _ = response(rx, 0x205)
                if fields[2] != 2:
                    break
                time.sleep(.01)
            assert fields[2] == 3 and fields[7] == 0
            assert next(Path(root,'stage').glob('input.*')).read_bytes() == BIT
            execute = frame(0x204, U32.pack(sid))
            tx.sendall(execute+execute+status)
            for cmd in (0x204,0x204,0x205):
                f = response(rx, cmd)[0]
                assert f[1] == (cmd == 0x204) and f[2] == 4
            can_version()
            for _ in range(300):
                tx.sendall(status)
                fields = response(rx, 0x205)[0]
                if fields[2] >= 10:
                    break
                time.sleep(.01)
            if mode == 'deny':
                assert fields[2] == 15 and fields[7] == 16
            else:
                assert fields[2] == 10 and fields[7] == 0
            tx.sendall(frame(0x207, U32.pack(sid)))
            assert response(rx, 0x207)[0][7] == (3 if mode == 'deny' else 0)
            assert not list(Path(root,'stage').glob('input.*'))
            can_version()
            event.close()
        proc.communicate(input=b'x',timeout=5)
        assert proc.returncode == 0


run("conflict")
run("deny")
run("success")
print('PASS isolated CAN, BIT READY, pause failure, duplicate APPLY, mock reboot ACK:',len(BIT))
