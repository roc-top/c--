#!/usr/bin/env python3
"""生成代码展开元数据回归。

三部分验证：
1. 交叉编译四个目标（macOS/Linux x x86_64/AArch64）的真实 C-- 程序为目标文件，
   用本脚本自带的 Mach-O/ELF 解析器检查 __eh_frame/.eh_frame、.rela.eh_frame
   和 CIE/FDE 指令；不依赖 otool/readelf/llvm-*。
2. 在当前 x86-64 宿主上把递归 C-- 程序与 C 探针链接，用 _Unwind_Backtrace
   实测逐帧计数；AArch64 上只做第 1 部分的对象 CFI 校验（系统栈切换不是
   标准 DWARF 展开边界，GCC 生成的运行时 CFI 使用 SP 相对 CFA，无法跨回
   语言栈）。
3. macOS 上额外用 lldb 在递归最深处断下并检查 bt 中出现完整调用链。

工具缺失或调试器权限受限时明确打印 SKIP；不会静默当成通过。
"""
import argparse
import os
import platform
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

# 日志可能含中文；Windows 控制台默认 cp1252。
if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
if hasattr(sys.stderr, "reconfigure"):
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")


class TestFailure(AssertionError):
    pass


def require(condition, message):
    if not condition:
        raise TestFailure(message)


def u16(data, at):
    return struct.unpack_from("<H", data, at)[0]


def u32(data, at):
    return struct.unpack_from("<I", data, at)[0]


def u64(data, at):
    return struct.unpack_from("<Q", data, at)[0]


def s32(data, at):
    return struct.unpack_from("<i", data, at)[0]


def read_uleb(data, at):
    value = 0
    shift = 0
    while True:
        require(at < len(data), "ULEB128 越界")
        byte = data[at]
        at += 1
        value |= (byte & 0x7F) << shift
        if not (byte & 0x80):
            return value, at
        shift += 7
        require(shift <= 63, "ULEB128 过长")


def read_sleb(data, at):
    value = 0
    shift = 0
    while True:
        require(at < len(data), "SLEB128 越界")
        byte = data[at]
        at += 1
        value |= (byte & 0x7F) << shift
        shift += 7
        if not (byte & 0x80):
            break
        require(shift <= 63, "SLEB128 过长")
    if shift < 64 and (byte & 0x40):
        value -= 1 << shift
    return value, at


def read_cstring(data, at):
    end = data.find(b"\0", at)
    require(end >= 0, "字符串未以 NUL 结束")
    return data[at:end].decode("utf-8", "replace")


# ---------------------------------------------------------------------------
# DWARF CFI 解析
# ---------------------------------------------------------------------------
def parse_cfi_ops(data):
    ops = []
    at = 0
    while at < len(data):
        op = data[at]
        at += 1
        high = op & 0xC0
        if high == 0x40:  # DW_CFA_advance_loc
            _, at = read_uleb(data, at)
            continue
        if high == 0x80:  # DW_CFA_offset
            reg = op & 0x3F
            factor, at = read_uleb(data, at)
            ops.append(("offset", reg, factor))
            continue
        if high == 0xC0:  # DW_CFA_restore
            continue
        if op == 0x00:  # nop
            continue
        if op == 0x0C:  # def_cfa
            reg, at = read_uleb(data, at)
            off, at = read_uleb(data, at)
            ops.append(("def_cfa", reg, off))
            continue
        if op == 0x05:  # offset_extended
            reg, at = read_uleb(data, at)
            factor, at = read_uleb(data, at)
            ops.append(("offset_extended", reg, factor))
            continue
        if op == 0x02:
            at += 1
            continue
        if op == 0x03:
            at += 2
            continue
        if op == 0x04:
            at += 4
            continue
        if op in (0x08, 0x0D):  # same_value / def_cfa_register
            _, at = read_uleb(data, at)
            continue
        if op == 0x0E:  # def_cfa_offset
            _, at = read_uleb(data, at)
            continue
        if op in (0x11, 0x12):  # offset_extended_sf / def_cfa_sf
            _, at = read_uleb(data, at)
            _, at = read_sleb(data, at)
            continue
        if op == 0x13:  # def_cfa_offset_sf
            _, at = read_sleb(data, at)
            continue
        raise TestFailure(f"未预期的 CFI 操作码 {op:#x}")
    return ops


def parse_eh_frame(data):
    at = 0
    cie = None
    fdes = []
    while at + 4 <= len(data):
        entry_start = at
        length = u32(data, at)
        at += 4
        if length == 0:
            break
        entry_end = at + length
        require(entry_end <= len(data), "FDE/CIE 长度越过 .eh_frame")
        cie_pointer_field = at
        ident = u32(data, at)
        at += 4
        if ident == 0:
            require(cie is None, "出现多个 CIE")
            version = data[at]
            at += 1
            aug = bytearray()
            while at < entry_end:
                byte = data[at]
                at += 1
                if byte == 0:
                    break
                aug.append(byte)
            code_align, at = read_uleb(data, at)
            data_align, at = read_sleb(data, at)
            return_reg, at = read_uleb(data, at)
            aug_len, at = read_uleb(data, at)
            aug_data = bytes(data[at:at + aug_len])
            at += aug_len
            require(len(aug_data) == 1, "CIE augmentation data 长度不符")
            cie = {
                "version": version,
                "augmentation": bytes(aug),
                "code_align": code_align,
                "data_align": data_align,
                "return_reg": return_reg,
                "fde_encoding": aug_data[0],
                "instructions": bytes(data[at:entry_end]),
            }
        else:
            require(cie is not None, "FDE 出现在 CIE 之前")
            cie_start = cie_pointer_field - ident
            require(cie_start == 0, f"FDE 的 CIE 指针应指向偏移 0，实际 {cie_start}")
            pc_begin_field = at
            pc_begin = u32(data, at)
            at += 4
            pc_range = u32(data, at)
            at += 4
            aug_len, at = read_uleb(data, at)
            require(aug_len == 0, "FDE augmentation length 应为 0")
            fdes.append({
                "pc_begin_field": pc_begin_field,
                "pc_begin": pc_begin,
                "pc_range": pc_range,
                "instructions": bytes(data[at:entry_end]),
            })
        at = entry_end
    require(cie is not None, ".eh_frame 缺少 CIE")
    require(fdes, ".eh_frame 缺少 FDE")
    return cie, fdes


# ---------------------------------------------------------------------------
# Mach-O / ELF 读取
# ---------------------------------------------------------------------------
def raw_name(blob):
    return blob.split(b"\0", 1)[0].decode("utf-8", "replace")


def parse_macho(data):
    require(data[:4] == b"\xcf\xfa\xed\xfe", "不是 64 位小端 Mach-O")
    cputype = u32(data, 4)
    ncmds = u32(data, 16)
    at = 32
    sections = []
    symtab = None
    for _ in range(ncmds):
        cmd = u32(data, at)
        cmdsize = u32(data, at + 4)
        if cmd == 0x19:  # LC_SEGMENT_64
            nsects = u32(data, at + 64)
            so = at + 72
            for _ in range(nsects):
                name = raw_name(data[so:so + 16])
                segname = raw_name(data[so + 16:so + 32])
                addr = u64(data, so + 32)
                size = u64(data, so + 40)
                fileoff = u32(data, so + 48)
                align = u32(data, so + 52)
                nreloc = u32(data, so + 60)
                require(fileoff + size <= len(data), f"Mach-O 段 {name} 越界")
                sections.append({
                    "index": len(sections) + 1,
                    "name": name,
                    "segname": segname,
                    "addr": addr,
                    "size": size,
                    "fileoff": fileoff,
                    "align": align,
                    "nreloc": nreloc,
                    "bytes": data[fileoff:fileoff + size],
                })
                so += 80
        elif cmd == 0x02:  # LC_SYMTAB
            symtab = (u32(data, at + 8), u32(data, at + 12),
                      u32(data, at + 16), u32(data, at + 20))
        at += cmdsize
    return {"cputype": cputype, "sections": sections, "symtab": symtab}


def macho_text_symbols(data, macho, text_section):
    symtab = macho["symtab"]
    require(symtab is not None, "Mach-O 缺少 LC_SYMTAB")
    symoff, nsyms, stroff, strsize = symtab
    strtab = data[stroff:stroff + strsize]
    symbols = []
    for i in range(nsyms):
        at = symoff + i * 16
        strx = u32(data, at)
        n_type = data[at + 4]
        n_sect = data[at + 5]
        value = u64(data, at + 8)
        if (n_type & 0x0E) == 0x0E and n_sect == text_section["index"]:
            name = read_cstring(strtab, strx)
            if name.startswith("_"):
                name = name[1:]
            symbols.append({"name": name, "value": value})
    return symbols


def parse_elf(data):
    require(data[:4] == b"\x7fELF" and data[4] == 2 and data[5] == 1,
            "不是 64 位小端 ELF")
    e_machine = u16(data, 18)
    shoff = u64(data, 40)
    shentsize = u16(data, 58)
    shnum = u16(data, 60)
    shstrndx = u16(data, 62)
    headers = []
    for i in range(shnum):
        at = shoff + i * shentsize
        headers.append({
            "index": i,
            "name_off": u32(data, at),
            "type": u32(data, at + 4),
            "flags": u64(data, at + 8),
            "addr": u64(data, at + 16),
            "offset": u64(data, at + 24),
            "size": u64(data, at + 32),
            "link": u32(data, at + 40),
            "info": u32(data, at + 44),
            "align": u64(data, at + 48),
            "entsize": u64(data, at + 56),
        })
    shstr = headers[shstrndx]
    shstr_bytes = data[shstr["offset"]:shstr["offset"] + shstr["size"]]
    names = {}
    for h in headers:
        h["name"] = read_cstring(shstr_bytes, h["name_off"])
        h["bytes"] = data[h["offset"]:h["offset"] + h["size"]]
        names[h["name"]] = h
    text = names[".text"]
    eh = names[".eh_frame"]
    require(eh["flags"] & 0x2, ".eh_frame 应该带 SHF_ALLOC")
    require(eh["type"] == 1, ".eh_frame 应为 SHT_PROGBITS")
    require(eh["align"] >= 8, ".eh_frame 对齐应至少为 8")
    symtab = next(h for h in headers if h["type"] == 2)
    strtab = headers[symtab["link"]]
    strbytes = strtab["bytes"]
    symbols = []
    for i in range(symtab["size"] // 24):
        at = symtab["offset"] + i * 24
        name_off = u32(data, at)
        info = data[at + 4]
        shndx = u16(data, at + 6)
        value = u64(data, at + 8)
        size = u64(data, at + 16)
        symbols.append({
            "name": read_cstring(strbytes, name_off) if name_off else "",
            "type": info & 0xF,
            "bind": info >> 4,
            "shndx": shndx,
            "value": value,
            "size": size,
        })
    text_symbols = [
        s for s in symbols
        if s["shndx"] == text["index"] and s["type"] == 2
    ]
    rela = names.get(".rela.eh_frame")
    require(rela is not None, "ELF 缺少 .rela.eh_frame")
    require(rela["type"] == 4, ".rela.eh_frame 应为 SHT_RELA")
    require(rela["link"] == symtab["index"], ".rela.eh_frame 未链接 .symtab")
    require(rela["info"] == eh["index"], ".rela.eh_frame 未指向 .eh_frame")
    require(rela["entsize"] == 24, ".rela.eh_frame 的 entsize 应为 24")
    relocations = []
    for i in range(rela["size"] // 24):
        at = rela["offset"] + i * 24
        info = u64(data, at + 8)
        relocations.append({
            "offset": u64(data, at),
            "sym": info >> 32,
            "type": info & 0xFFFFFFFF,
            "addend": struct.unpack_from("<q", data, at + 16)[0],
        })
    return {
        "machine": e_machine,
        "text": text,
        "eh_frame": eh,
        "symbols": symbols,
        "text_symbols": text_symbols,
        "relocations": relocations,
        "rela": rela,
        "symtab": symtab,
    }


# ---------------------------------------------------------------------------
# 规则校验
# ---------------------------------------------------------------------------
def check_cie(cie, architecture):
    if architecture == "x86_64":
        require(cie["code_align"] == 1, "x86-64 CIE 的 code_align 应为 1")
        require(cie["return_reg"] == 16, "x86-64 CIE 的 return_reg 应为 16 (RIP)")
        expected_ra = ("offset", 16, 1)
    else:
        require(cie["code_align"] == 4, "AArch64 CIE 的 code_align 应为 4")
        require(cie["return_reg"] == 30, "AArch64 CIE 的 return_reg 应为 30 (x30)")
        expected_ra = ("offset", 30, 1)
    require(cie["version"] == 1, "CIE version 应为 1")
    require(cie["augmentation"] == b"zR", "CIE augmentation 应为 zR")
    require(cie["data_align"] == -8, "CIE data_align 应为 -8")
    require(cie["fde_encoding"] == 0x1B, "FDE 编码应为 DW_EH_PE_pcrel|sdata4")
    ops = parse_cfi_ops(cie["instructions"])
    require(ops == [expected_ra],
            f"CIE 初始指令应只有返回地址规则 {expected_ra}，实际 {ops}")


def saved_from_ops(ops):
    return [reg for kind, reg, _ in ops[2:]]


def check_fde_rules(ops, architecture, function_name):
    frame_reg = 6 if architecture == "x86_64" else 29
    require(ops and ops[0] == ("def_cfa", frame_reg, 16),
            f"{function_name}: FDE 应以 DW_CFA_def_cfa r{frame_reg},16 开头，实际 {ops[:1]}")
    require(len(ops) > 1 and ops[1] == ("offset", frame_reg, 2),
            f"{function_name}: FDE 应保存帧指针于 CFA-16，实际 {ops[1:2]}")
    allowed_gpr = {3, 12, 13, 14, 15} if architecture == "x86_64" else set(range(19, 29))
    cumulative = 0
    seen = set()
    for op in ops[2:]:
        kind, reg, factor = op
        require(reg not in seen, f"{function_name}: 寄存器 {reg} 的 CFI 规则重复")
        seen.add(reg)
        if kind == "offset":
            require(reg in allowed_gpr,
                    f"{function_name}: DW_CFA_offset 用了非 callee-saved 寄存器 {reg}")
            slot = 8
        else:
            require(kind == "offset_extended", f"{function_name}: 未知规则 {op}")
            require(architecture != "x86_64" and 72 <= reg <= 79,
                    f"{function_name}: offset_extended 应只用于 v8..v15(72..79)，实际 {reg}")
            slot = 16
        cumulative += slot
        expected = (16 + cumulative) // 8
        require(factor == expected,
                f"{function_name}: 寄存器 {reg} 的 CFA 槽因子应为 {expected}，实际 {factor}")
    return saved_from_ops(ops)


def validate_object(data, fmt, architecture, functions_seen):
    if fmt == "macho":
        macho = parse_macho(data)
        expected_cpu = 0x01000007 if architecture == "x86_64" else 0x0100000c
        require(macho["cputype"] == expected_cpu, "Mach-O cputype 与 --arch 不符")
        sections = {s["name"]: s for s in macho["sections"]}
        require("__text" in sections, "Mach-O 缺少 __text")
        require("__eh_frame" in sections, "Mach-O 缺少 __eh_frame")
        eh = sections["__eh_frame"]
        require(eh["segname"] == "__TEXT", "__eh_frame 应在 __TEXT 段")
        require(eh["nreloc"] == 0, "Mach-O __eh_frame 必须保持 nreloc=0 的直接 pcrel")
        text = sections["__text"]
        cie, fdes = parse_eh_frame(eh["bytes"])
        symbols = macho_text_symbols(data, macho, text)
        check_cie(cie, architecture)
        name_by_address = {}
        for sym in symbols:
            require(sym["value"] not in name_by_address,
                    f"Mach-O 文本符号地址重复: {sym['value']:#x}")
            name_by_address[sym["value"]] = sym["name"]
        require(len(fdes) == len(symbols),
                f"Mach-O FDE 数 {len(fdes)} 与函数符号数 {len(symbols)} 不符")
        seen_addresses = set()
        for fde in fdes:
            pc_raw = s32(eh["bytes"], fde["pc_begin_field"])
            target = eh["addr"] + fde["pc_begin_field"] + pc_raw
            require(target in name_by_address,
                    f"FDE 的 pc_begin 指向未知函数地址 {target:#x}")
            require(target not in seen_addresses,
                    f"FDE 重复覆盖函数 {name_by_address[target]}")
            seen_addresses.add(target)
            name = name_by_address[target]
            require(fde["pc_range"] > 0, f"{name}: FDE pc_range 为 0")
            relative = target - text["addr"]
            next_offsets = [
                address - text["addr"] for address in name_by_address
                if address > target
            ]
            limit = min(next_offsets) if next_offsets else text["size"]
            require(relative + fde["pc_range"] <= limit,
                    f"{name}: FDE pc_range 越过下一个函数/文本段末尾")
            saved = check_fde_rules(parse_cfi_ops(fde["instructions"]),
                                    architecture, name)
            functions_seen.append((name, saved))
        require(seen_addresses == set(name_by_address), "并非每个函数都有 FDE")
        return

    elf = parse_elf(data)
    expected_machine = 62 if architecture == "x86_64" else 183
    require(elf["machine"] == expected_machine, "ELF e_machine 与 --arch 不符")
    cie, fdes = parse_eh_frame(elf["eh_frame"]["bytes"])
    check_cie(cie, architecture)
    reloc_by_offset = {}
    for rel in elf["relocations"]:
        require(rel["offset"] not in reloc_by_offset,
                f".rela.eh_frame 在偏移 {rel['offset']:#x} 有重复重定位")
        reloc_by_offset[rel["offset"]] = rel
    require(len(reloc_by_offset) == len(fdes),
            f".rela.eh_frame 重定位数 {len(reloc_by_offset)} 与 FDE 数 {len(fdes)} 不符")
    name_by_offset = {}
    for sym in elf["text_symbols"]:
        require(sym["value"] not in name_by_offset,
                f"ELF 文本符号地址重复: {sym['value']:#x}")
        name_by_offset[sym["value"]] = sym["name"]
    require(len(fdes) == len(elf["text_symbols"]),
            f"ELF FDE 数 {len(fdes)} 与函数符号数 {len(elf['text_symbols'])} 不符")
    expected_type = 2 if architecture == "x86_64" else 261
    seen_offsets = set()
    for fde in fdes:
        require(fde["pc_begin"] == 0,
                "ELF 的 pc_begin 必须为 0 并由 .rela.eh_frame 填充")
        rel = reloc_by_offset.get(fde["pc_begin_field"])
        require(rel is not None,
                f"FDE 的 pc_begin 字段偏移 {fde['pc_begin_field']:#x} 缺少重定位")
        require(rel["type"] == expected_type,
                f".rela.eh_frame 重定位类型应为 {expected_type}，实际 {rel['type']}")
        require(rel["addend"] == 0,
                f".rela.eh_frame 重定位 addend 应为 0，实际 {rel['addend']}")
        require(0 < rel["sym"] < len(elf["symbols"]),
                "eh_frame 重定位引用了不存在的符号")
        sym = elf["symbols"][rel["sym"]]
        require(sym["shndx"] == elf["text"]["index"] and sym["type"] == 2,
                f"eh_frame 重定位目标不是文本函数: {sym['name']}")
        target = sym["value"]
        require(target in name_by_offset,
                f"eh_frame 重定位目标 {sym['name']} 不在文本函数表中")
        require(target not in seen_offsets,
                f"多个 FDE 覆盖同一函数 {sym['name']}")
        seen_offsets.add(target)
        name = name_by_offset[target]
        require(fde["pc_range"] > 0, f"{name}: FDE pc_range 为 0")
        next_offsets = [offset for offset in name_by_offset if offset > target]
        limit = min(next_offsets) if next_offsets else elf["text"]["size"]
        require(target + fde["pc_range"] <= limit,
                f"{name}: FDE pc_range 越过下一个函数/文本段末尾")
        saved = check_fde_rules(parse_cfi_ops(fde["instructions"]),
                                architecture, name)
        functions_seen.append((name, saved))
    require(seen_offsets == set(name_by_offset), "并非每个函数都有 FDE")


# ---------------------------------------------------------------------------
# 实际链接/展开验证
# ---------------------------------------------------------------------------
def run_command(command, timeout=120, **kwargs):
    try:
        return subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              timeout=timeout, text=True, encoding="utf-8",
                              errors="replace", **kwargs)
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(command, 124, "", "超时")


def find_cc(explicit):
    if explicit:
        return explicit
    for name in ("cc", "clang", "gcc"):
        found = shutil.which(name)
        if found:
            return found
    return None


def run_runtime(compiler, source, work, cc):
    if sys.platform.startswith("linux"):
        label = "Linux"
    elif sys.platform == "darwin":
        label = "macOS"
    else:
        print(f"SKIP: 实际展开测试不支持宿主平台 {sys.platform}")
        return None
    if not cc:
        print(f"SKIP: {label} 实际展开测试找不到 C 编译器")
        return None
    machine = platform.machine().lower()
    if sys.platform.startswith("linux") and machine in ("arm64", "aarch64"):
        print("SKIP: Linux AArch64 GCC 的 SP 相对 CFA 无法跨 FFI 系统栈；"
              "对象文件的 CIE/FDE 校验仍已覆盖")
        return None
    probe_obj = work / "probe.o"
    result = run_command([cc, "-c", str(source.parent / "probe.c"), "-o", str(probe_obj)])
    require(result.returncode == 0,
            f"编译展开探针失败:\n{result.stdout}{result.stderr}")
    exe = work / "unwind_probe"
    result = run_command([compiler, str(source), "--link=" + str(probe_obj), "-o", str(exe)])
    require(result.returncode == 0,
            f"编译展开测试程序失败:\n{result.stdout}{result.stderr}")
    result = run_command([str(exe)], timeout=60)
    require(result.returncode == 0,
            f"实际展开测试失败（退出码 {result.returncode}）:\n"
            f"{result.stdout}{result.stderr}")
    print(f"PASS: {label} _Unwind_Backtrace 多帧调用链（7 个 C-- 帧）")
    return exe


def run_lldb(exe):
    if sys.platform != "darwin":
        print("SKIP: lldb 实测只在 macOS 运行")
        return
    lldb = shutil.which("lldb") or ("/usr/bin/lldb" if os.path.exists("/usr/bin/lldb") else None)
    if not lldb:
        print("SKIP: 找不到 lldb")
        return
    command = [lldb, "-b",
               "-o", "breakpoint set -n eh_unwind_break",
               "-o", "run",
               "-o", "bt",
               "-o", "quit",
               str(exe)]
    result = run_command(command, timeout=90)
    output = result.stdout + result.stderr
    lower = output.lower()
    permission_markers = (
        "not allowed to attach", "unable to attach", "attach failed",
        "could not launch process", "process launch failed",
        "operation not permitted", "cannot launch", "failed to launch",
    )
    if result.returncode != 0 and any(marker in lower for marker in permission_markers):
        print("SKIP: lldb 启动/附加被环境拒绝（不是展开元数据失败）")
        return
    bt_index = output.find("(lldb) bt")
    require(bt_index >= 0, f"lldb 未执行 bt:\n{output}")
    bt = output[bt_index:]
    frames = [line for line in bt.splitlines()
              if "eh_recursive_walk" in line and "frame #" in line]
    require(len(frames) == 7,
            f"lldb bt 应出现 7 个 eh_recursive_walk 帧，实际 {len(frames)}:\n{bt}")
    require(result.returncode == 0 or "Process" in output,
            f"lldb 运行失败:\n{output}")
    print("PASS: macOS lldb bt 显示完整 7 帧 C-- 递归调用链")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--cc", default=None)
    args = parser.parse_args()
    compiler = str(Path(args.compiler).resolve())
    source = Path(__file__).resolve().parent / "recursion.c--"
    vector_source = Path(__file__).resolve().parent / "vector.c--"
    work = Path(tempfile.mkdtemp(prefix="cminus-eh-"))
    try:
        cases = [
            ("macos", "x86_64", "macho"),
            ("linux", "x86_64", "elf"),
            ("macos", "arm64", "macho"),
            ("linux", "arm64", "elf"),
        ]
        for platform_name, architecture, fmt in cases:
            target = f"{platform_name}-{architecture}"
            obj = work / (target + ".o")
            result = run_command([
                compiler, "--type=obj", "--platform=" + platform_name,
                "--arch=" + architecture, str(source), "-o", str(obj)])
            require(result.returncode == 0,
                    f"生成 {target} 目标文件失败:\n{result.stdout}{result.stderr}")
            functions_seen = []
            validate_object(obj.read_bytes(), fmt, architecture, functions_seen)
            recursive = [saved for name, saved in functions_seen
                         if name.endswith("eh_recursive_walk")]
            require(len(recursive) == 1,
                    f"{target}: 未找到唯一的 eh_recursive_walk FDE")
            require(recursive[0],
                    f"{target}: 递归函数的 FDE 未列出任何 callee-saved 寄存器")
            print(f"PASS: {target} .eh_frame CIE/FDE 规则与重定位")
        # 真实向量化函数必须让 AArch64 FDE 列出 v8..v15 的 16 字节槽。
        # 这覆盖 AArch64Lowering 的 32+reg 编码与 MCObject 的偏移映射。
        for platform_name in ("macos", "linux"):
            target = f"{platform_name}-arm64"
            obj = work / ("vector-" + target + ".o")
            result = run_command([
                compiler, "--type=obj", "--platform=" + platform_name,
                "--arch=arm64", str(vector_source), "-o", str(obj)])
            require(result.returncode == 0,
                    f"生成向量化 {target} 目标文件失败:\n{result.stdout}{result.stderr}")
            functions_seen = []
            validate_object(obj.read_bytes(), "macho" if platform_name == "macos"
                            else "elf", "arm64", functions_seen)
            vectors = sorted({reg for _, saved in functions_seen
                              for reg in saved if 72 <= reg <= 79})
            require(vectors,
                    f"{target}: 向量化函数的 FDE 未列出 v8..v15（实际 {vectors}）")
            print(f"PASS: {target} 向量寄存器 CFI（v{vectors[0] - 64}..v{vectors[-1] - 64}）")
        cc = find_cc(args.cc)
        exe = run_runtime(compiler, source, work, cc)
        if exe is not None:
            run_lldb(exe)
        print("eh_frame 回归通过")
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    try:
        main()
    except TestFailure as error:
        print(f"FAIL: {error}", file=sys.stderr)
        sys.exit(1)
