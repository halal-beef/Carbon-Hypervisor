#!/usr/bin/env python3
"""Isolated native ARM EL2/EL1 USB-UART fixture, never boots or patches ROM.

Usage: QEMU ROM HYP_ELF HYP_BIN. Requires clang and llvm tools. Uses only
private sockets and disposable RAM; no host USB attachment or physical device.
"""
import argparse
import json
from pathlib import Path
import signal
import socket
import struct
import subprocess
import tempfile
import time


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('qemu'); parser.add_argument('rom')
    parser.add_argument('elf'); parser.add_argument('binary')
    args=parser.parse_args()
    symbols={p[-1]:int(p[0],16) for line in subprocess.check_output(
        ['llvm-nm','--defined-only',args.elf],text=True).splitlines() if len(p:=line.split())>=3}
    hyp=0x90000000; boot=0x91000000; state=0x92000000; data=state+0x1000
    asm=f'''
.text
.global _start
_start:
 ldr x0, =0x531
 msr scr_el3, x0
 ldr x0, =0x80080000
 msr hcr_el2, x0
 ldr x0, ={hyp+symbols['__stack_top']}
 msr sp_el2, x0
 ldr x0, ={hyp+symbols['el2_vector_table']}
 msr vbar_el2, x0
 adr x0, enter_el2
 msr elr_el3, x0
 mov x0, #0x3c9
 msr spsr_el3, x0
 isb
 eret
enter_el2:
 adr x0, smc_args
 ldr x16, ={hyp+symbols['smc_handler']}
 blr x16
 ldr x0, =0x30d00800
 msr sctlr_el1, x0
 ldr x0, ={state+0x8000}
 msr sp_el1, x0
 adr x0, guest
 msr elr_el2, x0
 mov x0, #0x3c5
 msr spsr_el2, x0
 eret
.balign 8
smc_args:
 .quad 0xc200ca01
 .zero 30*8
guest:
 ldr x20, ={state}
 ldr x21, =0x1fff0000
 mov w0, #0x1234
 str w0, [x20, #12]
idle:
 ldr w0, [x20]
 cmp w0, #1
 b.eq transmit
 cmp w0, #2
 b.eq receive
 cmp w0, #3
 b.eq registers
 cmp w0, #4
 b.eq stats
 wfi
 b idle
transmit:
 ldr w23, [x20, #4]
 ldr x22, ={data}
 mov w24, wzr
tx_next:
 cbz w23, complete
 ldr w0, [x21, #20]
 tbz w0, #5, tx_next
 ldrb w0, [x22], #1
 str w0, [x21]
 add w24, w24, #1
 sub w23, w23, #1
 b tx_next
receive:
 ldr w23, [x20, #4]
 ldr x22, ={data}
 mov w24, wzr
rx_next:
 cbz w23, complete
 ldr w0, [x21, #20]
 tbz w0, #0, rx_next
 ldr w0, [x21]
 strb w0, [x22], #1
 add w24, w24, #1
 sub w23, w23, #1
 b rx_next
stats:
 mov x0, #0xca08
 movk x0, #0xc200, lsl #16
 smc #0
 ldr x22, ={data}
 stp x0, x1, [x22]
 stp x2, x3, [x22, #16]
 stp x4, x5, [x22, #32]
 stp x6, x7, [x22, #48]
 mov w24, #4
 b complete
registers:
 mov w0, #0xa5
 strb w0, [x21, #28]
 ldrsb x0, [x21, #28]
 str x0, [x20, #16]
 ldr x1, =0x123020fc
 ldr w0, [x1]
 str w0, [x20, #24]
 ldr x1, =0x1360c120
 ldr w0, [x1]
 str w0, [x20, #28]
 mov w24, #3
complete:
 str w24, [x20, #8]
 str wzr, [x20]
 b idle
'''
    signal.alarm(90)
    with tempfile.TemporaryDirectory(prefix='carbon-usb-uart-') as tmp:
        tmp=Path(tmp)
        (tmp/'boot.S').write_text(asm)
        subprocess.run(['clang','--target=aarch64-linux-gnu','-nostdlib','-static','-fuse-ld=lld',
            '-Wl,--build-id=none',f'-Wl,-Ttext={boot}',str(tmp/'boot.S'),'-o',str(tmp/'boot.elf')],check=True)
        subprocess.run(['llvm-objcopy','-O','binary',str(tmp/'boot.elf'),str(tmp/'boot.bin')],check=True)
        debug,dc=socket.socketpair(); control,cc=socket.socketpair(); host,hc=socket.socketpair()
        for s in (debug,control,host): s.settimeout(5)
        p=subprocess.Popen([args.qemu,'-M','exynos7885','-bios',args.rom,'-S','-smp','8',
            '-display','none','-serial','none','-monitor','none','-qtest','stdio',
            '-qtest-log','/dev/null',
            '-D',str(tmp/'qemu.log'),'-d','guest_errors,unimp',
            '-chardev',f'socket,id=debug,fd={dc.fileno()}','-gdb','chardev:debug',
            '-chardev',f'socket,id=qmp,fd={cc.fileno()}','-mon','chardev=qmp,mode=control',
            '-chardev',f'socket,id=usb,fd={hc.fileno()}','-global','exynos7885-usb.chardev=usb'],
            pass_fds=(dc.fileno(),cc.fileno(),hc.fileno()),stdin=subprocess.PIPE,stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,text=True)
        dc.close();cc.close();hc.close();qmp=control.makefile('rw')
        seq=0
        def command(name):
            qmp.write(json.dumps({'execute':name})+'\n');qmp.flush()
            while True:
                r=json.loads(qmp.readline()); assert 'error' not in r,r
                if 'return' in r:return r['return']
        def qt(cmd):
            p.stdin.write(cmd+'\n');p.stdin.flush()
            r=p.stdout.readline().split();assert r and r[0]=='OK',r
            return r[1] if len(r)>1 else None
        def put(a,b): qt(f'write {a:#x} {len(b)} 0x{b.hex()}')
        def get(a,n):return bytes.fromhex(qt(f'read {a:#x} {n}')[2:])
        def word(a):return int(qt(f'readl {a:#x}'),16)
        def pkt(cmd):
            b=cmd.encode();debug.sendall(b'$'+b+b'#'+f'{sum(b)&255:02x}'.encode())
            while debug.recv(1)!=b'$':pass
            b=b''
            while (c:=debug.recv(1))!=b'#':b+=c
            checksum=b''
            while len(checksum)<2:checksum+=debug.recv(2-len(checksum))
            assert sum(b)&255==int(checksum,16)
            debug.sendall(b'+');return b.decode()
        def wait(test,timeout=8):
            end=time.monotonic()+timeout
            while not test():
                if time.monotonic()>end: raise AssertionError('guest progress timeout')
                time.sleep(.005)
        def io(op,n=0,data=b'',capacity=0):
            nonlocal seq
            seq+=1
            host.sendall(struct.pack('<8I',0x42535545,seq,op,n,len(data),0,capacity,0)+data)
            def exact(n):
                b=b''
                while len(b)<n:b+=host.recv(n-len(b))
                return b
            h=struct.unpack('<8I',exact(32));assert h[0]==0x42535545 and h[1]==seq,h
            payload=exact(h[4]);assert h[5]==0,h
            return payload
        def statistics():
            put(state,struct.pack('<III',4,0,0))
            wait(lambda:word(state)==0)
            return struct.unpack('<8Q',get(data,64))
        def control_in(request,value=0,index=0,length=255,bm=0x80):
            io(3,data=struct.pack('<BBHHH',bm,request,value,index,length))
            payload=io(5,1,capacity=length)
            io(4)
            return payload
        def control_out(request,value=0,index=0,payload=b'',bm=0):
            io(3,data=struct.pack('<BBHHH',bm,request,value,index,len(payload)))
            if payload:io(4,data=payload)
            io(5,1)
        try:
            assert 'QMP' in json.loads(qmp.readline());command('qmp_capabilities')
            for address,binary in [(hyp,Path(args.binary).read_bytes()),(boot,(tmp/'boot.bin').read_bytes())]:
                for offset in range(0,len(binary),2048):put(address+offset,binary[offset:offset+2048])
            assert pkt('Hg5')=='OK'
            assert pkt(f'P20={boot.to_bytes(8,"little").hex()}')=='OK'
            command('cont');wait(lambda:word(state+12)==0x1234)
            print('PASS: native EL3 fixture enters Carbon EL2 and EL1 with stage-2 enabled',flush=True)
            put(state,struct.pack('<III',3,0,0));wait(lambda:word(state)==0)
            assert get(state+16,8)==(-91).to_bytes(8,'little',signed=True)
            assert word(state+28)==0,'guest must not own physical DWC3'
            print('PASS: real MMIO aborts, signed byte access, GIC pass-through, exclusive DWC3',flush=True)
            io(1)
            time.sleep(.025)
            wait(lambda:word(0x1360c40c)==0)
            descriptor=control_in(6,0x100,length=64);assert len(descriptor)==18 and descriptor[0]==18 and descriptor[4]==0xef,descriptor
            assert control_in(6,0x300,length=4)==b'\x04\x03\x09\x04'
            cfg=control_in(6,0x200,length=255);assert len(cfg)==141 and cfg[4]==4,cfg
            control_out(5,7);control_out(9,1)
            coding=b'\x00\xc2\x01\x00\x00\x00\x08'
            for interface in (0,2):
                control_out(0x20,index=interface,payload=coding,bm=0x21)
                assert control_in(0x21,index=interface,length=7,bm=0xa1)==coding
                control_out(0x22,3,index=interface,bm=0x21)
            snapshot=statistics()
            assert snapshot[0]&7==5,snapshot  # running, configured, no failure
            assert snapshot[1]>0 and snapshot[2]>0,snapshot
            assert snapshot[5]>>32==0,snapshot
            print('PASS: short device-descriptor response, two CDC functions, class requests and register-only USB statistics',flush=True)
            diagnostics=io(5,5,capacity=512);assert b'Carbon:' in diagnostics,diagnostics
            payload=bytes(range(256))*11+b'KD-END'
            put(data,payload);put(state,struct.pack('<III',1,len(payload),0))
            actual=b''
            while len(actual)<len(payload):actual+=io(5,9,capacity=512)
            wait(lambda:word(state)==0);assert actual==payload
            reply=bytes(reversed(range(256)))*9+b'BREAKIN'
            put(state,struct.pack('<III',2,len(reply),0))
            for off in range(0,len(reply),512):io(4,8,reply[off:off+512])
            wait(lambda:word(state)==0);assert get(data,len(reply))==reply
            io(4,4,b'?');assert b'alive' in io(5,5,capacity=512)
            print('PASS: binary-clean bidirectional UART and independent Carbon diagnostics',flush=True)
            # Reset and re-enumerate while the guest is idle in trapped WFI.
            io(2)
            time.sleep(.025)
            wait(lambda:word(0x1360c40c)==0)
            assert control_in(6,0x100,length=18)==descriptor
            control_out(9,1)
            print('PASS: bus reset and enumeration progress with only WFI polling',flush=True)
        except BaseException:
            command('stop')
            try:
                print('REGS',pkt('g'),flush=True)
                print('STATE',get(state,64).hex(),flush=True)
                print('FAULT', [hex(x) for x in struct.unpack('<8Q',get(hyp+symbols['carbon_debug_fault_record'],64))],flush=True)
                print('HYP START',get(boot,256).hex(),flush=True)
                print((tmp/'qemu.log').read_text()[-5000:],flush=True)
            except Exception as exc: print('diagnostic failure',exc,flush=True)
            raise
        finally:
            p.terminate();p.wait(timeout=5)
            if p.stderr: print(p.stderr.read()[-500:],end='')
            debug.close();qmp.close();control.close();host.close()

if __name__=='__main__':main()
