import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import re
import xml.etree.ElementTree as ET

binary, base = sys.argv[1:]
def wait_for(check, timeout=5):
    end=time.monotonic()+timeout
    while time.monotonic()<end:
        result=check()
        if result:
            return result
        time.sleep(.01)
    raise AssertionError('condition timed out')

def receive(sock, size):
    data=b''
    while len(data)<size:
        part=sock.recv(size-len(data))
        if not part:
            raise EOFError()
        data+=part
    return data

def request(index, channel, payload):
    return struct.pack('!IIHHHHI',0x04ccf0ff,4+len(payload),0,index,0,0,channel)+payload

def records(suffix):
    try:
        data=open(base+suffix,'rb').read()
    except FileNotFoundError:
        return []
    result=[]
    while len(data)>=4:
        size=struct.unpack('=I',data[:4])[0]
        if len(data)<4+size:
            break
        result.append(data[4:4+size])
        data=data[4+size:]
    return result

class Downlink:
    def __init__(self, port):
        self.sock=socket.create_connection(('127.0.0.1',port),timeout=5)
        self.reports=[]
        self.errors=[]
        self.closed=False
        def reader():
            try:
                while True:
                    head=struct.unpack('!IIHHHH',receive(self.sock,16))
                    assert head[:2]==(0x05ccf0ff,400) and head[3]==1, head
                    body=receive(self.sock,400)
                    report=[struct.unpack_from('!BIIIIII',body,i*25) for i in range(16)]
                    assert [r[0] for r in report]==list(range(16))
                    assert all(r[1:4]==(0,0,0) for r in report)
                    assert all(r[4]==report[0][4] for r in report)
                    assert [r[5] for r in report]==[0x4000000-i*4 for i in range(16)]
                    assert all(0 <= r[6] <= 2048 and r[6] % 512 == 0 for r in report)
                    self.reports.append(report)
            except (EOFError,OSError):
                pass
            except Exception as error:
                self.errors.append(error)
            finally:
                self.closed=True
        self.reader=threading.Thread(target=reader,daemon=True)
        self.reader.start()
    def close(self):
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.sock.close()
        self.reader.join(2)
        assert not self.reader.is_alive()
        assert not self.errors,self.errors

with tempfile.TemporaryFile(mode='w+') as log:
    proc=subprocess.Popen([binary,base],stdin=subprocess.PIPE,stdout=log,stderr=log)
    def output():
        log.seek(0)
        return log.read()
    try:
        ready=wait_for(lambda: re.search(r'READY (\d+) (\d+) (\d+) (\d+)',output()))
        down_port,up_port,cmd_port,bus_port=map(int,ready.groups())
        def command(index, body=b'', code=0x03ccf0ff, length=None):
            if length is None: length=len(body)
            return struct.pack('!IIHHHH',code,length,0,index,0,0)+body
        def response(sock):
            head=struct.unpack('!IIHHHH',receive(sock,16))
            return head,receive(sock,head[1])
        # Both control services may initialize the shared event client at once.
        barrier=threading.Barrier(2)
        concurrent_errors=[]
        def concurrent_command(port):
            try:
                with socket.create_connection(('127.0.0.1',port),timeout=5) as sock:
                    sock.settimeout(5)
                    barrier.wait(timeout=5)
                    sock.sendall(command(0x0302))
                    head,body=response(sock)
                    assert head[3]==0x0302 and body==bytes(8)
                    # Concurrent reads and writes to the same simulated bus address.
                    for _ in range(12):
                        barrier.wait(timeout=5)
                        if port==cmd_port:
                            sock.sendall(command(0x0300,struct.pack('!IHB',0,1,123)))
                            assert response(sock)[1]==bytes(4)
                        else:
                            sock.sendall(command(0x0301,bytes(4)))
                            assert response(sock)[1]==bytes(128)
            except Exception as error:
                concurrent_errors.append(error)
        simultaneous=[threading.Thread(target=concurrent_command,args=(port,))
                      for port in (cmd_port,bus_port)]
        for worker in simultaneous: worker.start()
        for worker in simultaneous: worker.join(8)
        assert all(not worker.is_alive() for worker in simultaneous)
        assert not concurrent_errors,concurrent_errors
        # Replay the register templates through the host-only fake MMIO backend.
        # 仅在模拟寄存器测试中回放上位机的寄存器模板。
        for xml in filter(None, os.environ.get('RS422_TEST_XML','').split(os.pathsep)):
            tested=0
            with socket.create_connection(('127.0.0.1',cmd_port),timeout=5) as sock:
                root=ET.parse(xml).getroot()
                templates=root.findall('Fields')
                def encode_template(template):
                    wire=bytearray.fromhex(template.attrib['content'])
                    wire.extend(bytes(int(template.attrib['max_size'])-len(wire)))
                    assert len(wire)==16+int.from_bytes(wire[4:8],'big')
                    for field in template.findall('Field'):
                        start=int(field.attrib['offset'])
                        width=int(field.attrib['size'])
                        value=int(field.attrib['value'],0)
                        wire[start:start+width]=value.to_bytes(width,'big')
                    return wire

                # Replay init in host order, including both unsupported start requests.
                # 按上位机顺序回放初始化组，核对两条启用命令的失败应答。
                init=root.find("Group[@name='init']")
                by_name={t.get('name'):t for t in templates}
                assert init is not None and len(init)==68
                for count,item in enumerate(init.findall('Item')):
                    name=item.attrib['name']
                    wire=encode_template(by_name[name])
                    struct.pack_into('!H',wire,8,count)
                    index=(0x0201,0x0203)[count] if count<2 else 0xff00
                    assert int.from_bytes(wire[10:12],'big')==index,name
                    sock.sendall(wire)
                    head,payload=response(sock)
                    assert head[2:4]==(count,index),(name,head)
                    expected=b'\xff'*4 if count<2 else bytes(4)
                    assert payload==expected,(name,payload)
                print('PASS init: 2 expected errors, 66 register responses',xml)

                for template in templates:
                    index=int.from_bytes(bytes.fromhex(template.attrib['content'])[10:12],'big')
                    if index not in (0xff00,0xff01): continue
                    wire=encode_template(template)
                    sock.sendall(wire)
                    head,payload=response(sock)
                    assert head[3]==index and payload==bytes(4),template.attrib['name']
                    tested+=1
            assert tested==188,tested
            print('PASS XML register templates',xml,tested)
        with socket.create_connection(('127.0.0.1',cmd_port),timeout=5) as sock:
            for argument in (0,1):
                sock.sendall(command(0x0203,struct.pack('!I',argument)))
                head,body=response(sock)
                assert head[3]==0x0203 and body==bytes.fromhex('ffffffff')
        for port in (cmd_port,bus_port):
            # Reconnect while the previous peer is still holding half a request.
            with socket.create_connection(('127.0.0.1',port),timeout=5) as old:
                old.sendall(command(0x0302)[:7])
                time.sleep(.04)
                with socket.create_connection(('127.0.0.1',port),timeout=5) as new:
                    for index in (0x0302,0x0203,0x0302,0x0301,0xff00):
                        new.sendall(struct.pack('!IIHHHH',0x03ccf0ff,0,0x1234,index,0,0))
                        head,payload=response(new)
                        assert head[2:4]==(0x1234,index),head
                        assert payload==(bytes(8) if index==0x0302 else b'\xff'*4)
            for bad_length in (0xffffffff,0x80000000,1024*1024+1):
                with socket.create_connection(('127.0.0.1',port),timeout=5) as sock:
                    sock.sendall(command(0x0302,length=bad_length))
                    assert sock.recv(1)==b''
            with socket.create_connection(('127.0.0.1',port),timeout=5) as sock:
                sock.sendall(command(0x0302,code=0x12345678))
                assert sock.recv(1)==b''
            with socket.create_connection(('127.0.0.1',port),timeout=5) as sock:
                for index,body in ((0xff00,struct.pack('!III',1,0,123)),
                                   (0xff01,struct.pack('!II',1,0)),
                                   (0xff00,struct.pack('!III',0,3,123)),
                                   (0xff01,struct.pack('!II',0,1)),
                                   (0xff00,b'x'*11), (0xff01,b'x'*7),
                                   (0x0201,b'x'*7),
                                   (0x0201,struct.pack('!II',1,0xaa)),
                                   (0x0201,struct.pack('!II',0,0x12))):
                    sock.sendall(command(index,body))
                    head,payload=response(sock)
                    assert head[3]==index and payload==bytes.fromhex('ffffffff')
            for _ in range(8):
                with socket.create_connection(('127.0.0.1',port),timeout=5) as sock:
                    sock.sendall(command(0x0302))
                    head,body=response(sock)
                    assert head[0]==0x05ccf0ff and head[3]==0x0302 and body==bytes(8)
            # A valid large command used to leak the second allocation.
            with socket.create_connection(('127.0.0.1',port),timeout=5) as sock:
                sock.sendall(command(0x0302,b'x'*(1024*1024)))
                head,body=response(sock)
                assert head[3]==0x0302 and body==bytes(8)
            # Force failed response sends and confirm a later client still works.
            for _ in range(8):
                sock=socket.create_connection(('127.0.0.1',port),timeout=5)
                sock.setsockopt(socket.SOL_SOCKET,socket.SO_LINGER,struct.pack('ii',1,0))
                sock.sendall(command(0x0302))
                sock.close()
            with socket.create_connection(('127.0.0.1',port),timeout=5) as sock:
                sock.sendall(command(0x0302))
                head,body=response(sock)
                assert head[3]==0x0302 and body==bytes(8)
        # Mixed upload uses the production loop and wire format. A DMA transfer
        # is followed by one round across all active FIFO channels.
        with socket.create_connection(('127.0.0.1',up_port),timeout=5) as up:
            fifo=[[] for _ in range(16)]
            dma=[]
            dma_positions=[]
            for position in range(16*70+7):
                head=struct.unpack('!IIHHHH',receive(up,16))
                assert head[0]==0x01ccf0ff and head[2]==0 and head[4:]==(0,0),head
                assert 4 <= head[1] <= 4+1024*1024,head
                body=receive(up,head[1])
                channel=struct.unpack('!I',body[:4])[0]
                if head[3]==3:
                    assert channel==0
                    dma.append(body[4:]); dma_positions.append(position)
                else:
                    assert head[3]==6 and channel in range(16)
                    fifo[channel].append(body[4:])
            assert dma==[bytes([0xd0+i])*n for i,n in ((0,1048576),(0,1048576),(1,1024),(2,1),(3,1048576),(3,1048575),(4,960))]
            assert dma_positions==[0,17,34,51,68,85,102],dma_positions
            for ch in range(16):
                assert fifo[ch]==[bytes([(ch*100+i)&255])*17 for i in range(70)]
        # An idle disconnected upload client must not prevent the next client
        # from receiving newly produced data.
        old_upload=socket.create_connection(('127.0.0.1',up_port),timeout=5)
        time.sleep(.1)
        with socket.create_connection(('127.0.0.1',up_port),timeout=5) as up:
            assert old_upload.recv(1)==b''
            old_upload.close()
            open(base+'.upload_again','w').close()
            head=struct.unpack('!IIHHHH',receive(up,16))
            body=receive(up,head[1])
            assert head==(0x01ccf0ff,4+len(b'after-upload-reconnect'),0,6,0,0)
            assert body==struct.pack('!I',7)+b'after-upload-reconnect'
        old=Downlink(down_port)
        wait_for(lambda: old.reports)
        old.sock.sendall(request(6,2,b'abcd')[:5])
        down=Downlink(down_port)
        wait_for(lambda: down.reports and old.closed)
        old.close()
        assert down.reports[-1][0][4]==32768
        # Stop with an unfinished body; its tail must never mix into the next DMA block.
        previous=request(0x0204,0,b'X'*4096)
        down.sock.sendall(previous[:2068])
        wait_for(lambda: down.reports[-1][0][4]==32766)
        with socket.create_connection(('127.0.0.1',cmd_port),timeout=5) as control:
            for flag,available in ((0xbb,0),(0xaa,32768)):
                control.sendall(command(0x0201,struct.pack('!II',0,flag)))
                head,body=response(control)
                assert head[3]==0x0201 and body==bytes(4)
                wait_for(lambda: down.reports[-1][0][4]==available)
        down.sock.sendall(previous[2068:])
        assert [r[6] for r in down.reports[-1]]==[2048]*16
        # A partial DMA block survives interleaved FIFO requests.
        down.sock.sendall(request(0x0204,0,b'A'*123))
        wait_for(lambda: any(r[0][4]==32767 for r in down.reports))
        payload=bytes(range(251))*4+b'B'*96
        assert len(payload)==1100
        wire=request(6,0,payload)+request(6,1,b'channel-one')
        for left,right in [(0,3),(3,17),(17,19),(19,531),(531,len(wire))]:
            down.sock.sendall(wire[left:right]); time.sleep(.01)
        down.sock.sendall(request(0x0204,0,b'Z'*(2*1024*1024-123)))
        wait_for(lambda: len(records('.fifo0'))==3 and len(records('.fifo1'))==1 and records('.dma'))
        assert records('.fifo0')==[payload[:508],payload[508:1016],payload[1016:]]
        assert records('.fifo1')==[b'channel-one']
        assert records('.dma')==[b'A'*123+b'Z'*(2*1024*1024-123)]
        # No FIFO chunk is visible until the entire request has arrived.
        whole=bytes(range(256))*9
        wire=request(6,15,whole)
        down.sock.sendall(wire[:-1])
        time.sleep(.15)
        assert records('.fifo15')==[]
        down.sock.sendall(wire[-1:])
        wait_for(lambda: len(records('.fifo15'))==5)
        assert b''.join(records('.fifo15'))==whole
        for ch in range(2,15):
            down.sock.sendall(request(6,ch,bytes([ch])*19))
        wait_for(lambda: all(records('.fifo'+str(ch))==[bytes([ch])*19] for ch in range(2,15)))
        # An incomplete request larger than one chunk must publish nothing.
        down.sock.sendall(request(6,14,b'incomplete'*200)[:-1])
        time.sleep(.1)
        down.close()
        assert records('.fifo14')==[bytes([14])*19]
        down=Downlink(down_port)
        # Backpressure retains the pending FIFO chunk and reports a full queue.
        open(base+'.pause_fifo','w').close()
        start=len(down.reports)
        blocked=bytes([0x7d])*(5*508+37)
        down.sock.sendall(request(6,0,blocked))
        wait_for(lambda: any(r[0][6]==0 for r in down.reports[start:]))
        assert len(records('.fifo0'))==3
        # DMA passes a blocked FIFO. Stop still invalidates the partial next request.
        down.sock.sendall(request(0x0204,0,b'R'*1024))
        wait_for(lambda: len(records('.dma'))==2)
        assert records('.dma')[1]==b'R'*1024
        down.sock.sendall(request(6,0,b'next'))
        down.sock.sendall(request(0x0204,0,b'old'*1024)+request(6,9,b'fifo-retained'))
        time.sleep(.1)
        with socket.create_connection(('127.0.0.1',cmd_port),timeout=5) as control:
            for flag in (0xbb,0xaa):
                control.sendall(command(0x0201,struct.pack('!II',0,flag)))
                assert response(control)[1]==bytes(4)
        os.unlink(base+'.pause_fifo')
        wait_for(lambda: len(records('.fifo9'))==2)
        assert records('.fifo9')[-1]==b'fifo-retained'
        start=len(down.reports)
        wait_for(lambda: len(down.reports)>start)
        assert down.reports[-1][0][4]==32768
        wait_for(lambda: len(records('.fifo0'))==10)
        assert b''.join(records('.fifo0')[3:])==blocked+b'next'
        # Empty FIFO requests and a short incomplete request do not enter DMA.
        down.sock.sendall(request(6,1,b'')+request(6,1,b'x'*100)[:30])
        time.sleep(.1)
        down.close()
        assert len(records('.fifo1'))==1
        # Reject inactive FIFO channels/short metadata/unknown indexes, while
        # allowing the capacity thread to send safely during each disconnect.
        invalid=[request(6,16,b'bad'),request(6,0xffffffff,b'bad'),request(7,0,b'bad')]
        invalid.append(struct.pack('!IIHHHHI',0x12345678,4,0,6,0,0,0))
        invalid.append(struct.pack('!IIHHHH',0x04ccf0ff,8*1024*1024+5,0,6,0,0))
        invalid += [struct.pack('!IIHHHH',0x04ccf0ff,n,0,6,0,0)+b'x'*n for n in range(4)]
        for wire in invalid:
            client=Downlink(down_port)
            client.sock.sendall(wire)
            wait_for(lambda: client.closed)
            client.close()
        client=Downlink(down_port)
        wait_for(lambda: client.reports)
        client.sock.sendall(request(6,1,b'reconnected'))
        wait_for(lambda: len(records('.fifo1'))==2)
        assert records('.fifo1')[-1]==b'reconnected'
        client.close()
        # A disconnect while FIFO is full must unblock the receive loop and
        # release the shared socket safely for the capacity reporter.
        before=len(records('.fifo0'))
        open(base+'.pause_fifo','w').close()
        client=Downlink(down_port)
        client.sock.sendall(request(6,0,b'Q'*(6*508)))
        wait_for(lambda: any(r[0][6]==0 for r in client.reports))
        client.close()
        replacement=Downlink(down_port)
        wait_for(lambda: replacement.reports)
        assert replacement.reports[-1][0][6]==0
        os.unlink(base+'.pause_fifo')
        wait_for(lambda: len(records('.fifo0'))==before+4)
        replacement.sock.sendall(request(6,1,b'after-full-disconnect'))
        wait_for(lambda: len(records('.fifo1'))==3)
        assert records('.fifo1')[-1]==b'after-full-disconnect'
        replacement.close()
        assert len(records('.dma'))==2
        active=Downlink(down_port)
        wait_for(lambda: active.reports)
        # Aligned data inside a partial request must wait for its final bytes.
        tail=request(0x0204,0,b'T'*3072)
        active.sock.sendall(tail[:-1024])
        time.sleep(.1)
        assert len(records('.dma'))==2
        active.sock.sendall(tail[-1024:])
        wait_for(lambda: len(records('.dma'))==3)
        assert records('.dma')[2]==b'T'*3072
        # Host 9016 capture format. Verify all six embedded channel IDs and
        # a stalled last record while earlier records drain. / 六路混发与断包测试。
        def host_packet(ch):
            record=bytearray(1024)
            struct.pack_into('!II',record,0,0x499602d2,960)
            struct.pack_into('!HH',record,16,ch,ch)
            struct.pack_into('!I',record,60,0x499501d2)
            record[64:]=bytes([ch])*960
            return struct.pack('!IIHHHHI',0x04ccf0ff,1028,0,0x0204,0,0xaabb,0)+record

        samples=[host_packet(i) for i in range(6)]
        capture=os.environ.get('RS422_HOST_STREAM')
        if capture:
            with open(capture,'rb') as src:
                stream=src.read(4*1024*1024)
            start=stream.index(samples[0][:20])
            samples=[stream[i:i+1044] for i in range(start,len(stream)-1043,1044)]
            assert all(pkt[:20]==host_packet(0)[:20] for pkt in samples)
            assert {pkt[37] for pkt in samples}==set(range(6))
        expected=b''.join(pkt[20:] for pkt in samples)
        def uploaded():
            return b''.join(records('.dma')[3:])
        active.sock.sendall(b''.join(samples)+host_packet(0)[:137])
        wait_for(lambda: len(uploaded())>=len(expected))
        assert uploaded()==expected
        active.sock.sendall(host_packet(0)[137:703])
        time.sleep(.03)
        assert uploaded()==expected
        active.sock.sendall(host_packet(0)[703:]+request(6,3,b'q'*508)+host_packet(2)+host_packet(4)[:-1])
        expected+=host_packet(0)[20:]+host_packet(2)[20:]
        wait_for(lambda: len(uploaded())>=len(expected) and records('.fifo3')[-1:]==[b'q'*508])
        active.close()
        active=Downlink(down_port)
        wait_for(lambda: active.reports)
        active.sock.sendall(host_packet(5))
        expected+=host_packet(5)[20:]
        wait_for(lambda: len(uploaded())>=len(expected))
        assert uploaded()==expected
        print('PASS 9016: complete sync records, split reads, FIFO interleave, disconnect',len(samples))
        # Exercise both production TCP handlers and the FIFO workers, mocking only MMIO.
        open(base+'.loopback','w').close()
        wait_for(lambda: os.path.exists(base+'.loopback_ready'))
        with socket.create_connection(('127.0.0.1',up_port),timeout=5) as up:
            def check_loopback(lengths, start, sync=b''):
                expected = {ch: [] for ch in range(16)}
                packets = []
                for i,n in enumerate(lengths, start):
                    packets.append(sync)
                    for ch in range(16):
                        payload = (struct.pack('!II',ch,i)+bytes(range(256))*7)[:n]
                        packets.append(request(6,ch,payload))
                        expected[ch].append(payload)
                active.sock.sendall(b''.join(packets))
                for _ in range(len(lengths)*16):
                    head=struct.unpack('!IIHHHHI',receive(up,20))
                    ch=head[-1]
                    payload=expected[ch].pop(0)
                    assert head==(0x01ccf0ff,4+len(payload),0,6,0,0,ch),head
                    if ch == 15:  # test peripheral inverts bytes, no software echo
                        payload = bytes(b ^ 0xff for b in payload)
                    assert receive(up,len(payload))==payload
                assert not any(expected.values())

            check_loopback((545, 37, 508, 509, 1, 1600, 545, 64), 0)
            print('PASS 9016 -> UART -> 9014: 16 channels, one header per request including 545 bytes')
            if os.environ.get('RS422_UART_STRESS'):
                packets = [host_packet(ch) for ch in range(6)]
                full, tail = divmod(1024*1024, 545)
                lengths = [545]*full + [tail]
                for i in range(0,len(lengths),32):
                    check_loopback(lengths[i:i+32],i,b''.join(packets))
                expected += b''.join(p[20:] for p in packets)*len(lengths)
                wait_for(lambda: len(uploaded()) >= len(expected))
                assert uploaded() == expected
                print('PASS mixed downlink: 6 sync channels, 16 UART x 1 MiB, 545-byte packets and',tail,'byte tails')
        proc.stdin.write(b'x'); proc.stdin.flush()
        assert proc.wait(timeout=5) == 0
        active.close()
        assert 'STOPPED' in output()
        with socket.socket() as sock:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sock.bind(('127.0.0.1',down_port))
        print('Mixed tests passed: DMA/FIFO routing, wire formats, 16 channels, 1553 invalid requests, capacity reports, reconnect and active-client shutdown')
    except Exception:
        print(output())
        raise
    finally:
        proc.terminate()
        proc.wait(timeout=5)
