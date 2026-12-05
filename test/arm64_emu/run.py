#!/usr/bin/env python3
"""在 Unicorn(AArch64 模拟器)里运行 linux-arm64 目标文件，验证 arm64 代码生成的语义。

用法: run.py <prog.o> <prog.expect>
  .expect 第一行是退出码，其余是标准输出(与 e2e 测试同格式)。

运行时函数(cm_*)由 Python 桩实现：没有 GC、没有任务(go/await)；异常用一个全局 pending 槽实现。
这是 x86-64 主机上能做到的、对 arm64 机器码"真正执行"的最大验证。
"""
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE, UC_PROT_ALL
from unicorn.arm64_const import (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_X3,
                                 UC_ARM64_REG_X30, UC_ARM64_REG_SP, UC_ARM64_REG_PC, UC_ARM64_REG_D0,
                                 UC_ARM64_REG_Q0, UC_ARM64_REG_CPACR_EL1)

PAGE = 0x1000
STUB_BASE = 0x2000000
HEAP_BASE = 0x40000000
HEAP_SIZE = 64 << 20
STACK_TOP = 0x70000000
STACK_SIZE = 16 << 20
IMAGE_BASE = 0x100000


def align(v, a):
    return (v + a - 1) // a * a


class Elf:
    def __init__(self, data):
        self.data = data
        (self.shoff,) = struct.unpack_from('<Q', data, 0x28)
        self.shentsize, self.shnum, self.shstrndx = struct.unpack_from('<HHH', data, 0x3A)
        self.sections = []
        for i in range(self.shnum):
            off = self.shoff + i * self.shentsize
            name, typ, flags, addr, offset, size, link, info, addralign, entsize = struct.unpack_from(
                '<IIQQQQIIQQ', data, off)
            self.sections.append(dict(name=name, type=typ, flags=flags, offset=offset, size=size,
                                      link=link, info=info, align=addralign, entsize=entsize))
        shstr = self.sections[self.shstrndx]
        for s in self.sections:
            s['sname'] = self.cstr(shstr['offset'] + s['name'])
        self.symtab = next(s for s in self.sections if s['type'] == 2)
        strtab = self.sections[self.symtab['link']]
        self.symbols = []
        for i in range(self.symtab['size'] // 24):
            name, info, other, shndx, value, size = struct.unpack_from(
                '<IBBHQQ', data, self.symtab['offset'] + i * 24)
            self.symbols.append(dict(name=self.cstr(strtab['offset'] + name), shndx=shndx, value=value,
                                     info=info))

    def cstr(self, off):
        end = self.data.index(b'\0', off)
        return self.data[off:end].decode()


class Emu:
    def __init__(self, path):
        self.out = bytearray()
        self.exit_code = None
        self.pending = 0
        self.cls_runtime = 0
        self.cls_cancelled = 0
        self.cls_timeout = 0
        self.defer_stack = []
        self.at_entry = True
        self.atomic_entered = False
        self.atomic_paths = set()
        elf = Elf(open(path, 'rb').read())
        self.uc = uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        # 打开 FP/SIMD
        uc.reg_write(UC_ARM64_REG_CPACR_EL1, 3 << 20)
        # 加载 ALLOC 段
        addr = IMAGE_BASE
        placed = {}
        for idx, s in enumerate(elf.sections):
            if not (s['flags'] & 2) or s['type'] not in (1, 8):
                continue
            addr = align(addr, max(s['align'], 16))
            placed[idx] = addr
            addr += s['size']
        total = align(addr - IMAGE_BASE, PAGE) + PAGE
        uc.mem_map(IMAGE_BASE, total, UC_PROT_ALL)
        for idx, base in placed.items():
            s = elf.sections[idx]
            if s['type'] == 1 and s['size']:
                uc.mem_write(base, elf.data[s['offset']:s['offset'] + s['size']])
        self.stubs = {}
        sym_addr = {}
        stub_next = STUB_BASE
        uc.mem_map(STUB_BASE, PAGE * 4, UC_PROT_ALL)
        self.stub_names = {}
        # Poll reads a data symbol, not a callable runtime stub. Single-threaded
        # emulation has no request producers: epoch 1 exercises first poll slow
        # path and subsequent unchanged-epoch fast paths.
        poll_address = STUB_BASE + PAGE * 4
        uc.mem_map(poll_address, PAGE, UC_PROT_ALL)
        self.poll_address = poll_address
        uc.mem_write(poll_address, struct.pack('<Q', 1))
        for i, sym in enumerate(elf.symbols):
            if i == 0:
                continue
            if sym['shndx'] == 0:
                if not sym['name']:
                    continue
                if sym['name'] == 'cm_poll_epoch':
                    sym_addr[i] = poll_address
                    continue
                self.stub_names[stub_next] = sym['name']
                sym_addr[i] = stub_next
                stub_next += 16
            elif sym['shndx'] in placed:
                sym_addr[i] = placed[sym['shndx']] + sym['value']
        # 应用重定位
        for s in elf.sections:
            if s['type'] != 4:
                continue
            target = s['info']
            if target not in placed:
                continue
            for k in range(s['size'] // 24):
                off, info, addend = struct.unpack_from('<QQq', elf.data, s['offset'] + k * 24)
                typ, symi = info & 0xFFFFFFFF, info >> 32
                P = placed[target] + off
                S = sym_addr[symi]
                A = addend
                cur = struct.unpack('<I', bytes(uc.mem_read(P, 4)))[0]
                if typ == 257:      # ABS64
                    uc.mem_write(P, struct.pack('<Q', (S + A) & (2**64 - 1)))
                elif typ in (282, 283):  # JUMP26 / CALL26
                    d = (S + A - P) >> 2
                    assert -(1 << 25) <= d < (1 << 25)
                    uc.mem_write(P, struct.pack('<I', cur | (d & 0x3FFFFFF)))
                elif typ == 275:    # ADR_PREL_PG_HI21
                    d = ((S + A) >> 12) - (P >> 12)
                    assert -(1 << 20) <= d < (1 << 20)
                    cur |= ((d & 3) << 29) | (((d >> 2) & 0x7FFFF) << 5)
                    uc.mem_write(P, struct.pack('<I', cur))
                elif typ == 277:    # ADD_ABS_LO12_NC
                    cur |= (((S + A) & 0xFFF) << 10)
                    uc.mem_write(P, struct.pack('<I', cur))
                else:
                    raise SystemExit('unsupported relocation %d' % typ)
        self.entry = next(sym_addr[i] for i, sym in enumerate(elf.symbols) if sym['name'] == 'cm_main')
        uc.mem_map(HEAP_BASE, HEAP_SIZE, UC_PROT_ALL)
        self.heap_next = HEAP_BASE
        uc.mem_map(STACK_TOP - STACK_SIZE, STACK_SIZE, UC_PROT_ALL)
        uc.hook_add(UC_HOOK_CODE, self.on_code, begin=STUB_BASE, end=STUB_BASE + PAGE * 4)

    # --- 内存辅助 ---
    def rd(self, addr, n):
        return bytes(self.uc.mem_read(addr, n))

    def u64(self, addr):
        return struct.unpack('<Q', self.rd(addr, 8))[0]

    def s64(self, addr):
        return struct.unpack('<q', self.rd(addr, 8))[0]

    def alloc(self, size):
        size = align(max(size, 1), 16)
        p = self.heap_next
        self.heap_next += size
        assert self.heap_next < HEAP_BASE + HEAP_SIZE, 'heap exhausted'
        return p

    def put_str(self, out, data):
        p = self.alloc(len(data) + 1)
        self.uc.mem_write(p, data + b'\0')
        self.uc.mem_write(out, struct.pack('<Qq', p, len(data)))

    def make_err(self, cls_addr, text):
        if not cls_addr:
            return 1
        obj = self.alloc(24)
        p = self.alloc(len(text) + 1) if text else 0
        if text:
            self.uc.mem_write(p, text + b'\0')
        self.uc.mem_write(obj, struct.pack('<QQq', cls_addr, p, len(text)))
        return obj

    def reg(self, r):
        return self.uc.reg_read(r)

    def dbl(self):
        raw = self.uc.reg_read(UC_ARM64_REG_Q0)
        return struct.unpack('<d', struct.pack('<Q', raw & (2**64 - 1)))[0]

    # --- 运行时桩 ---
    def on_code(self, uc, address, size, user):
        name = self.stub_names.get(address)
        if name is None:
            return
        x = [self.reg(UC_ARM64_REG_X0 + i) for i in range(6)]
        for i in range(6):
            pass
        ret = 0
        sx = lambda v: v - (1 << 64) if v >= (1 << 63) else v
        if name in ('cm_function_enter', 'cm_stack_check', 'cm_safepoint', 'cm_frame_pop', 'cm_print_nl', 'cm_exc_caught',
                    'cm_task_join_implicit'):
            if name == 'cm_print_nl':
                self.out += b'\n'
        elif name == 'cm_rt_set_exceptions':
            self.cls_runtime, self.cls_cancelled, self.cls_timeout = x[0], x[1], x[2]
        elif name == 'cm_task_claim_entry':
            ret = 1 if self.at_entry else 0
            self.at_entry = False
        elif name == 'cm_defer_enter':
            self.defer_stack.append(self.pending)
            self.pending = 0
        elif name == 'cm_defer_leave':
            cleanup_exc = self.pending
            saved_exc = self.defer_stack.pop() if self.defer_stack else 0
            self.pending = saved_exc if saved_exc else cleanup_exc
        elif name == 'cm_poll_address':
            ret = self.poll_address
        elif name == 'cm_frame_push':
            ret = 0
        elif name == 'cm_exc_pending':
            ret = self.pending
        elif name == 'cm_throw':
            self.pending = x[0] if x[0] else self.make_err(self.cls_runtime, b'null exception')
        elif name == 'cm_exc_take':
            ret, self.pending = self.pending, 0
        elif name == 'cm_exc_restore':
            self.pending = x[0]
        elif name == 'cm_exc_trace':
            pass
        elif name == 'cm_catch_match':
            cls = self.u64(x[0])
            while cls:
                if cls == x[1]:
                    ret = 1
                    break
                cls = self.u64(cls + 16)
        elif name == 'cm_print_str':
            self.out += self.rd(x[0], x[1])
        elif name == 'cm_str_from_i64':
            self.put_str(x[0], str(sx(x[1])).encode())
        elif name == 'cm_str_from_u64':
            self.put_str(x[0], str(x[1]).encode())
        elif name == 'cm_str_from_bool':
            self.put_str(x[0], b'true' if (x[1] & 0xFFFFFFFF) else b'false')
        elif name == 'cm_str_from_wchar':
            self.put_str(x[0], chr(x[1] & 0xFFFFFFFF).encode())
        elif name == 'cm_str_from_f64':
            self.put_str(x[0], fmt_double(self.dbl()).encode())
        elif name == 'cm_str_concat':
            self.put_str(x[0], self.rd(x[1], x[2]) + self.rd(x[3], x[4]))
        elif name == 'cm_str_eq':
            ret = int(self.rd(x[0], x[1]) == self.rd(x[2], x[3]))
        elif name == 'cm_str_cmp':
            a, b = self.rd(x[0], x[1]), self.rd(x[2], x[3])
            ret = (a > b) - (a < b) & (2**64 - 1)
        elif name == 'cm_str_length':
            ret = len(self.rd(x[0], x[1]).decode('utf-8', 'replace'))
        elif name == 'cm_str_at':
            text = self.rd(x[0], x[1]).decode('utf-8', 'replace')
            ret = ord(text[sx(x[2])]) if 0 <= sx(x[2]) < len(text) else 0
        elif name == 'cm_alloc':
            ret = self.alloc(x[0])
        elif name == 'cm_alloc_array':
            ret = self.alloc(x[0] * x[1])
        elif name == 'cm_root_register':
            pass
        elif name == 'cm_str_slice':
            raw = self.rd(x[1], x[2])
            lo, hi = max(sx(x[3]), 0), max(sx(x[4]), 0)
            chars = [i for i, c in enumerate(raw) if (c & 0xC0) != 0x80] + [len(raw)]
            a, b = min(lo, len(chars) - 1), min(hi, len(chars) - 1)
            self.put_str(x[0], raw[chars[a]:chars[b]] if hi > lo and b > a else b'')
        elif name == 'cm_str_dup':
            self.put_str(x[0], self.rd(x[1], x[2]) if sx(x[2]) > 0 else b'')
        elif name in ('cm_array_dup', 'cm_array_concat'):
            # {data, length, capacity}；元素是按字节拷贝的(引用也只是地址，模拟器里没有 GC)。
            if name == 'cm_array_dup':
                left, right, size = x[0], 0, x[1]
            else:
                left, right, size = x[0], x[1], x[2]
            parts = []
            for arr in (left, right):
                if arr:
                    length = self.s64(arr + 8)
                    parts.append(self.rd(self.u64(arr), length * size) if length else b'')
                else:
                    parts.append(b'')
            data = parts[0] + parts[1]
            count = len(data) // size if size else 0
            header = self.alloc(24)
            block = self.alloc(len(data))
            self.uc.mem_write(block, data if data else b'\0')
            self.uc.mem_write(header, struct.pack('<Qqq', block, count, count))
            ret = header
        elif name == 'cm_store_ref':
            uc.mem_write(x[0], struct.pack('<Q', x[1]))
        elif name == 'cm_load_ref':
            ret = self.u64(x[0])
        elif name == 'cm_cast_check':
            ret = x[0]
            if x[0] != 0:
                cls = self.u64(x[0])
                ok = False
                while cls:
                    if cls == x[1]:
                        ok = True
                        break
                    cls = self.u64(cls + 16)
                if not ok:
                    if self.cls_runtime:
                        self.pending = self.make_err(self.cls_runtime, b'invalid cast')
                        ret = 0
                    else:
                        sys.stderr.write('cast failed\n')
                        self.exit_code = 1
                        uc.emu_stop()
        elif name == 'cm_panic':
            if x[0] != 4 and self.cls_runtime:
                # 与 runtime_cabi.cpp 的 errorName 保持一致。
                names = {
                    1: 'array index out of range',
                    2: 'integer division by zero',
                    3: 'null reference',
                    5: 'invalid cast',
                    6: 'negative array length',
                    7: '浮点数超出整数范围',
                    8: '整数不是合法的 Unicode 标量',
                }
                text = names.get(x[0], 'runtime error %d' % x[0])
                self.pending = self.make_err(self.cls_runtime, text.encode('utf-8'))
            else:
                sys.stderr.write('panic kind %d\n' % x[0])
                self.exit_code = 1
                uc.emu_stop()
        elif name == 'cm_atomic_begin':
            self.atomic_entered = False
            self.atomic_paths.clear()
        elif name == 'cm_atomic_check_obj':
            if x[0] == 0:
                self.pending = self.make_err(self.cls_runtime, b'null atomic target')
                ret = 0
            else:
                ret = x[0]
        elif name == 'cm_atomic_load_path':
            val = self.u64(x[0])
            if val == 0:
                self.pending = self.make_err(self.cls_runtime, b'null atomic target')
                ret = 0
            else:
                self.atomic_paths.add(x[0])
                ret = val
        elif name == 'cm_atomic_target_scalar':
            pass
        elif name == 'cm_atomic_target_array':
            if x[0] == 0:
                self.pending = self.make_err(self.cls_runtime, b'null atomic array target')
        elif name == 'cm_atomic_target_array_slot':
            val = self.u64(x[0])
            if val == 0:
                self.pending = self.make_err(self.cls_runtime, b'null atomic target')
            else:
                self.atomic_paths.add(x[0])
        elif name == 'cm_atomic_enter':
            self.atomic_entered = True
            ret = 1
        elif name == 'cm_atomic_leave':
            self.atomic_entered = False
            self.atomic_paths.clear()
        elif name == 'cm_shared_read':
            uc.mem_write(x[1], self.rd(x[0], x[2]))
        elif name == 'cm_shared_write':
            if self.atomic_entered and x[0] in self.atomic_paths:
                self.pending = self.make_err(self.cls_runtime, b'cannot modify atomic target path')
            else:
                uc.mem_write(x[0], self.rd(x[1], x[2]))
        elif name == 'cm_shared_array_len':
            if x[0] == 0:
                self.pending = self.make_err(self.cls_runtime, b'null reference')
            else:
                ret = self.u64(x[0] + (16 if x[1] else 8))
        elif name == 'cm_shared_array_read':
            if x[0] == 0:
                self.pending = self.make_err(self.cls_runtime, b'null reference')
            else:
                idx = sx(x[1])
                length = self.s64(x[0] + 8)
                if idx < 0 or idx >= length:
                    uc.mem_write(x[2], b'\0' * x[3])      # 越界读得到零值
                else:
                    elem_ptr = self.u64(x[0]) + idx * x[3]
                    uc.mem_write(x[2], self.rd(elem_ptr, x[3]))
        elif name == 'cm_shared_array_write':
            if x[0] == 0:
                self.pending = self.make_err(self.cls_runtime, b'null reference')
            else:
                idx = sx(x[1])
                cap = self.s64(x[0] + 16)
                if idx < 0 or idx >= cap:
                    self.pending = self.make_err(self.cls_runtime, b'array index out of range')
                else:
                    elem_ptr = self.u64(x[0]) + idx * x[3]
                    uc.mem_write(elem_ptr, self.rd(x[2], x[3]))
                    if idx >= self.s64(x[0] + 8):
                        uc.mem_write(x[0] + 8, struct.pack('<q', idx + 1))
        elif name == 'cm_array_append':
            arr, size = x[0], x[2]
            length, cap = self.s64(arr + 8), self.s64(arr + 16)
            if length >= cap:
                new_cap = cap if cap else 32
                while new_cap < length + 1:
                    new_cap *= 2
                block = self.alloc(new_cap * size)
                if length:
                    uc.mem_write(block, self.rd(self.u64(arr), length * size))
                uc.mem_write(arr, struct.pack('<Qqq', block, length, new_cap))
            uc.mem_write(self.u64(arr) + length * size, self.rd(x[1], size))
            uc.mem_write(arr + 8, struct.pack('<q', length + 1))
        elif name == 'cm_array_slice':
            arr, size = x[0], x[3]
            length = self.s64(arr + 8)
            lo, hi = max(sx(x[1]), 0), max(sx(x[2]), 0)
            lo, hi = min(lo, length), min(hi, length)
            hi = max(hi, lo)
            count = hi - lo
            block = self.alloc(count * size)
            if count:
                uc.mem_write(block, self.rd(self.u64(arr) + lo * size, count * size))
            header = self.alloc(24)
            uc.mem_write(header, struct.pack('<Qqq', block, count, count))
            ret = header
        elif name == 'cm_array_slice_assign':
            dst, src, size = x[0], x[3], x[4]
            length = self.s64(dst + 8)
            lo, hi = max(sx(x[1]), 0), max(sx(x[2]), 0)
            lo, hi = min(lo, length), min(hi, length)
            hi = max(hi, lo)
            count = hi - lo
            if self.s64(src + 8) != count:
                self.pending = self.make_err(self.cls_runtime, b'slice assignment length mismatch')
            elif count:
                data = self.rd(self.u64(src), count * size)
                uc.mem_write(self.u64(dst) + lo * size, data)
        elif name == 'cm_exit':
            self.exit_code = x[0] & 0xFFFFFFFF
            uc.emu_stop()
        else:
            raise SystemExit('unimplemented runtime stub: ' + name)
        uc.reg_write(UC_ARM64_REG_X0, ret)
        uc.reg_write(UC_ARM64_REG_PC, self.reg(UC_ARM64_REG_X30))

    def run(self):
        uc = self.uc
        uc.reg_write(UC_ARM64_REG_SP, STACK_TOP - 64)
        uc.reg_write(UC_ARM64_REG_X30, STUB_BASE + PAGE * 3)  # 返回地址：落在桩区之外的空闲页
        uc.mem_write(STUB_BASE + PAGE * 3, struct.pack('<I', 0xD503201F))
        self.done = STUB_BASE + PAGE * 3
        uc.emu_start(self.entry, self.done)
        if self.exit_code is None:
            self.exit_code = self.reg(UC_ARM64_REG_X0) & 0xFFFFFFFF
            if self.pending:
                sys.stderr.write('uncaught exception\n')
                self.exit_code = 1
        return self.exit_code, bytes(self.out)


def fmt_double(v):
    # 与运行时 cm_str_from_f64 一致：snprintf("%.17g")
    import math
    if math.isnan(v):
        return 'nan'
    if math.isinf(v):
        return 'inf' if v > 0 else '-inf'
    return '%.17g' % v


def main():
    obj, expect = sys.argv[1], sys.argv[2]
    lines = open(expect, 'rb').read().split(b'\n', 1)
    want_code = int(lines[0])
    want_out = lines[1] if len(lines) > 1 else b''
    code, out = Emu(obj).run()
    if code != want_code or out != want_out:
        sys.stderr.write('exit %d (want %d)\n--- got ---\n%s\n--- want ---\n%s\n' % (
            code, want_code, out.decode(errors='replace'), want_out.decode(errors='replace')))
        return 1
    print('ok', obj)
    return 0


if __name__ == '__main__':
    sys.exit(main())
