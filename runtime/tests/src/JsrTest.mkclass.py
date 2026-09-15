#!/usr/bin/env python3
"""Hand-assemble JsrTest.class — jsr / ret bytecode.

No compiler available to us emits jsr/ret any more: javac dropped it in Java 6
and refuses --release below 7. But it is how every pre-Java-6 javac compiled
`finally`, so J2ME jars are full of it, and the interpreter needs to run it.
This builds the smallest class that exercises the whole sequence:

    x = 0
    jsr SUB          ; pushes returnAddress, branches
    if x != 5 -> FAIL
    throw ArithmeticException      ; PASS marker
  FAIL:
    throw IllegalStateException    ; FAIL marker
  SUB:
    astore_2         ; store the returnAddress in a local
    x = 5
    ret 2            ; jump back through it

The two marker classes are never defined: the VM stubs unknown classes, and
athrow reports the throwable's runtime type, so the class name is the signal.
Class file version 49 (Java 5) — the last before StackMapTable is expected,
and jsr is still legal there.
"""
import struct

cp = []
def utf8(s):   cp.append(b'\x01' + struct.pack('>H', len(s)) + s.encode()); return len(cp)
def klass(i):  cp.append(b'\x07' + struct.pack('>H', i));                   return len(cp)
def nat(n,d):  cp.append(b'\x0c' + struct.pack('>HH', n, d));               return len(cp)
def mref(c,n): cp.append(b'\x0a' + struct.pack('>HH', c, n));               return len(cp)

u_this   = utf8("JsrTest");                     c_this   = klass(u_this)
u_obj    = utf8("java/lang/Object");            c_obj    = klass(u_obj)
u_init   = utf8("<init>")
u_void   = utf8("()V")
nt_init  = nat(u_init, u_void)
m_objini = mref(c_obj, nt_init)
u_code   = utf8("Code")
u_start  = utf8("startApp")
u_pass   = utf8("java/lang/ArithmeticException"); c_pass = klass(u_pass)
m_pass   = mref(c_pass, nt_init)
u_fail   = utf8("java/lang/IllegalStateException"); c_fail = klass(u_fail)
m_fail   = mref(c_fail, nt_init)

SUB, FAIL = 26, 18
code = bytes([
    0x03,                                   # 0  iconst_0
    0x3c,                                   # 1  istore_1
    0xa8, *struct.pack('>h', SUB - 2),      # 2  jsr SUB
    0x1b,                                   # 5  iload_1
    0x08,                                   # 6  iconst_5
    0xa0, *struct.pack('>h', FAIL - 7),     # 7  if_icmpne FAIL
    0xbb, *struct.pack('>H', c_pass),       # 10 new ArithmeticException
    0x59,                                   # 13 dup
    0xb7, *struct.pack('>H', m_pass),       # 14 invokespecial <init>
    0xbf,                                   # 17 athrow
    0xbb, *struct.pack('>H', c_fail),       # 18 new IllegalStateException
    0x59,                                   # 21 dup
    0xb7, *struct.pack('>H', m_fail),       # 22 invokespecial <init>
    0xbf,                                   # 25 athrow
    0x4d,                                   # 26 astore_2   <- SUB
    0x08,                                   # 27 iconst_5
    0x3c,                                   # 28 istore_1
    0xa9, 0x02,                             # 29 ret 2
])
assert len(code) == 31, len(code)

init = bytes([0x2a, 0xb7, *struct.pack('>H', m_objini), 0xb1])

def method(acc, name_i, desc_i, max_stack, max_locals, body):
    attr = (struct.pack('>HH', max_stack, max_locals) +
            struct.pack('>I', len(body)) + body +
            struct.pack('>HH', 0, 0))
    return (struct.pack('>HHHH', acc, name_i, desc_i, 1) +
            struct.pack('>HI', u_code, len(attr)) + attr)

out  = b'\xca\xfe\xba\xbe' + struct.pack('>HH', 0, 49)
out += struct.pack('>H', len(cp) + 1) + b''.join(cp)
out += struct.pack('>HHHH', 0x0021, c_this, c_obj, 0)   # access, this, super, ifaces
out += struct.pack('>H', 0)                              # fields
out += struct.pack('>H', 2)
out += method(0x0001, u_init,  u_void, 1, 1, init)
out += method(0x0001, u_start, u_void, 2, 3, code)
out += struct.pack('>H', 0)                              # class attributes

open('JsrTest.class', 'wb').write(out)
print("wrote JsrTest.class (%d bytes)" % len(out))
