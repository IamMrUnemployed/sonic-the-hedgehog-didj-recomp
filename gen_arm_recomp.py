import os
import struct

ELF_PATH = os.environ["DIDJ_ELF_PATH"]
OUT_DIR = os.environ.get("DIDJ_GENERATED_DIR", "gen")

os.makedirs(OUT_DIR, exist_ok=True)

with open(ELF_PATH, "rb") as f:
    elf = f.read()

symtab = elf[0x0016d378:0x0016d378+0x0004af60]
strtab = elf[0x001b82d8:0x001b82d8+0x0001c8f8]

def get_str(off):
    return strtab[off:].split(b"\x00")[0].decode("ascii", errors="ignore")

PLT_START  = 0x0004e2ec
PLT_END    = 0x00050340
TEXT_START = 0x00050340
TEXT_END   = 0x00149224

# Map $a (ARM code) and $d (literal pool data) across .plt and .text
state_changes = {}
for i in range(0, len(symtab), 16):
    st_name, st_value, st_size, st_info, st_other, st_shndx = struct.unpack_from("<IIIBBH", symtab, i)
    name = get_str(st_name)
    if name in ("$a", "$d") and PLT_START <= st_value < TEXT_END:
        state_changes[st_value] = (name == "$a")

# In .plt, 0x0004e2fc is a data word, rest is code
state_changes[0x0004e2ec] = True
state_changes[0x0004e2fc] = False
state_changes[0x0004e300] = True

is_code = {}
cur_state = True
for addr in range(PLT_START, TEXT_END, 4):
    if addr in state_changes:
        cur_state = state_changes[addr]
    is_code[addr] = cur_state

COND_EXPR = {
    0x0: "cpu.Z",
    0x1: "!cpu.Z",
    0x2: "cpu.C",
    0x3: "!cpu.C",
    0x4: "cpu.N",
    0x5: "!cpu.N",
    0x6: "cpu.V",
    0x7: "!cpu.V",
    0x8: "(cpu.C && !cpu.Z)",
    0x9: "(!cpu.C || cpu.Z)",
    0xA: "(cpu.N == cpu.V)",
    0xB: "(cpu.N != cpu.V)",
    0xC: "(!cpu.Z && (cpu.N == cpu.V))",
    0xD: "(cpu.Z || (cpu.N != cpu.V))",
    0xE: None,
}

def reg_expr(r, pc_val):
    if r == 15:
        return f"0x{pc_val:08x}u"
    return f"cpu.r[{r}]"

def emit_insn(addr, insn):
    if addr == 0x0013acac:
        return "{ cpu.r[15] = 0xFFFF8000u; return; }", True
    pc_val = (addr + 8) & 0xFFFFFFFF
    next_pc = (addr + 4) & 0xFFFFFFFF
    cond = (insn >> 28) & 0xF
    cond_str = COND_EXPR[cond]

    b27_25 = (insn >> 25) & 7
    body = []
    branches_uncond = False

    if b27_25 == 0b101:
        # B / BL
        L = (insn >> 24) & 1
        off = insn & 0xFFFFFF
        if off & 0x800000:
            off -= 0x1000000
        target = (pc_val + (off << 2)) & 0xFFFFFFFF
        if L:
            body.append(f"cpu.r[14] = 0x{next_pc:08x}u;")
        body.append(f"cpu.r[15] = 0x{target:08x}u; return;")
        if cond == 0xE:
            branches_uncond = True

    elif b27_25 == 0b100:
        # LDM / STM
        P = (insn >> 24) & 1
        U = (insn >> 23) & 1
        W = (insn >> 21) & 1
        L = (insn >> 20) & 1
        rn = (insn >> 16) & 0xF
        mask = insn & 0xFFFF
        regs = [i for i in range(16) if (mask >> i) & 1]
        n = len(regs)
        body.append(f"uint32_t base = {reg_expr(rn, pc_val)};")
        if not P and U:      # IA
            start_off = 0
            wb_off = 4 * n
        elif P and U:        # IB
            start_off = 4
            wb_off = 4 * n
        elif not P and not U:# DA
            start_off = -4 * n + 4
            wb_off = -4 * n
        else:                # DB
            start_off = -4 * n
            wb_off = -4 * n

        if L:
            if W and (rn not in regs):
                if wb_off >= 0:
                    body.append(f"cpu.r[{rn}] = base + 0x{wb_off:x}u;")
                else:
                    body.append(f"cpu.r[{rn}] = base - 0x{-wb_off:x}u;")
            for idx, r in enumerate(regs):
                off = start_off + idx * 4
                ea = f"base + 0x{off:x}u" if off >= 0 else f"base - 0x{-off:x}u"
                if r == 15:
                    body.append(f"cpu.r[15] = cpu.mem32({ea}) & ~3u; return;")
                    if cond == 0xE:
                        branches_uncond = True
                else:
                    body.append(f"cpu.r[{r}] = cpu.mem32({ea});")
        else:
            for idx, r in enumerate(regs):
                off = start_off + idx * 4
                ea = f"base + 0x{off:x}u" if off >= 0 else f"base - 0x{-off:x}u"
                body.append(f"cpu.write32({ea}, {reg_expr(r, pc_val)});")
            if W:
                if wb_off >= 0:
                    body.append(f"cpu.r[{rn}] = base + 0x{wb_off:x}u;")
                else:
                    body.append(f"cpu.r[{rn}] = base - 0x{-wb_off:x}u;")

    elif b27_25 in (0b010, 0b011):
        # LDR / STR / LDRB / STRB
        I = (insn >> 25) & 1
        P = (insn >> 24) & 1
        U = (insn >> 23) & 1
        B = (insn >> 22) & 1
        W = (insn >> 21) & 1
        L = (insn >> 20) & 1
        rn = (insn >> 16) & 0xF
        rd = (insn >> 12) & 0xF

        if I == 0:
            imm12 = insn & 0xFFF
            off_expr = f"0x{imm12:x}u"
        else:
            rm = insn & 0xF
            sh_type = (insn >> 5) & 3
            sh_imm = (insn >> 7) & 0x1F
            rm_s = reg_expr(rm, pc_val)
            body.append("uint32_t dummy_c;")
            if sh_type == 0:
                off_expr = rm_s if sh_imm == 0 else f"({rm_s} << {sh_imm})"
            elif sh_type == 1:
                off_expr = f"cpu.sh_lsr_imm({rm_s}, {sh_imm}, dummy_c)"
            elif sh_type == 2:
                off_expr = f"cpu.sh_asr_imm({rm_s}, {sh_imm}, dummy_c)"
            else:
                off_expr = f"cpu.sh_ror_imm({rm_s}, {sh_imm}, dummy_c)"

        if rn == 15 and I == 0 and P == 1 and W == 0:
            lit_addr = (pc_val + (imm12 if U else -imm12)) & 0xFFFFFFFF
            ea_expr = f"0x{lit_addr:08x}u"
            wb_stmt = None
        else:
            body.append(f"uint32_t base = {reg_expr(rn, pc_val)};")
            comb = f"(base + {off_expr})" if U else f"(base - {off_expr})"
            if P:
                body.append(f"uint32_t ea = {comb};")
                ea_expr = "ea"
                wb_stmt = f"cpu.r[{rn}] = ea;" if W else None
            else:
                ea_expr = "base"
                wb_stmt = f"cpu.r[{rn}] = {comb};"

        if L:
            val_expr = f"cpu.mem8({ea_expr})" if B else f"cpu.mem32({ea_expr})"
            if rd == 15:
                if wb_stmt and rn != 15:
                    body.append(wb_stmt)
                body.append(f"cpu.r[15] = ({val_expr}) & ~3u; return;")
                if cond == 0xE:
                    branches_uncond = True
            else:
                body.append(f"uint32_t val = {val_expr};")
                if wb_stmt:
                    body.append(wb_stmt)
                body.append(f"cpu.r[{rd}] = val;")
        else:
            rd_s = reg_expr(rd, (addr + 12) & 0xFFFFFFFF if rd == 15 else pc_val)
            if B:
                body.append(f"cpu.write8({ea_expr}, static_cast<uint8_t>({rd_s}));")
            else:
                body.append(f"cpu.write32({ea_expr}, {rd_s});")
            if wb_stmt:
                body.append(wb_stmt)

    elif b27_25 in (0b000, 0b001):
        I = (insn >> 25) & 1
        if not I and (insn & 0x0FFFFFF0) == 0x012FFF10:
            # BX
            rm = insn & 0xF
            body.append(f"cpu.r[15] = {reg_expr(rm, pc_val)} & ~3u; return;")
            if cond == 0xE:
                branches_uncond = True
        elif not I and (insn & 0x0FFFFFF0) == 0x012FFF30:
            # BLX reg
            rm = insn & 0xF
            body.append(f"uint32_t t = {reg_expr(rm, pc_val)} & ~3u;")
            body.append(f"cpu.r[14] = 0x{next_pc:08x}u;")
            body.append("cpu.r[15] = t; return;")
            if cond == 0xE:
                branches_uncond = True
        elif not I and (insn & 0x0FFF0FF0) == 0x016F0F10:
            # CLZ
            rd = (insn >> 12) & 0xF
            rm = insn & 0xF
            rm_s = reg_expr(rm, pc_val)
            body.append(f"cpu.r[{rd}] = {rm_s} ? static_cast<uint32_t>(__builtin_clz({rm_s})) : 32u;")
        elif not I and (insn & 0x0FC000F0) == 0x00000090:
            # MUL / MLA
            A = (insn >> 21) & 1
            S = (insn >> 20) & 1
            rd = (insn >> 16) & 0xF
            rn = (insn >> 12) & 0xF
            rs = (insn >> 8) & 0xF
            rm = insn & 0xF
            if A:
                body.append(f"uint32_t res = {reg_expr(rm, pc_val)} * {reg_expr(rs, pc_val)} + {reg_expr(rn, pc_val)};")
            else:
                body.append(f"uint32_t res = {reg_expr(rm, pc_val)} * {reg_expr(rs, pc_val)};")
            body.append(f"cpu.r[{rd}] = res;")
            if S:
                body.append("cpu.set_nz(res);")
        elif not I and (insn & 0x0F8000F0) == 0x00800090:
            # UMULL / UMLAL / SMULL / SMLAL
            U = (insn >> 22) & 1
            A = (insn >> 21) & 1
            S = (insn >> 20) & 1
            rdhi = (insn >> 16) & 0xF
            rdlo = (insn >> 12) & 0xF
            rs = (insn >> 8) & 0xF
            rm = insn & 0xF
            if U:
                prod = f"(static_cast<int64_t>(static_cast<int32_t>({reg_expr(rm, pc_val)})) * static_cast<int64_t>(static_cast<int32_t>({reg_expr(rs, pc_val)})))"
                if A:
                    acc = f"static_cast<int64_t>((static_cast<uint64_t>({reg_expr(rdhi, pc_val)}) << 32) | {reg_expr(rdlo, pc_val)})"
                    body.append(f"uint64_t res = static_cast<uint64_t>({prod} + {acc});")
                else:
                    body.append(f"uint64_t res = static_cast<uint64_t>({prod});")
            else:
                prod = f"(static_cast<uint64_t>({reg_expr(rm, pc_val)}) * static_cast<uint64_t>({reg_expr(rs, pc_val)}))"
                if A:
                    acc = f"((static_cast<uint64_t>({reg_expr(rdhi, pc_val)}) << 32) | {reg_expr(rdlo, pc_val)})"
                    body.append(f"uint64_t res = {prod} + {acc};")
                else:
                    body.append(f"uint64_t res = {prod};")
            body.append(f"cpu.r[{rdlo}] = static_cast<uint32_t>(res);")
            body.append(f"cpu.r[{rdhi}] = static_cast<uint32_t>(res >> 32);")
            if S:
                body.append("cpu.N = static_cast<uint32_t>((res >> 63) & 1u); cpu.Z = (res == 0u) ? 1u : 0u;")
        elif not I and (insn & 0x90) == 0x90 and ((insn >> 5) & 3) != 0:
            # Misc load/store: STRH, LDRD, STRD, LDRH, LDRSB, LDRSH
            P = (insn >> 24) & 1
            U = (insn >> 23) & 1
            I_misc = (insn >> 22) & 1
            W = (insn >> 21) & 1
            L = (insn >> 20) & 1
            rn = (insn >> 16) & 0xF
            rd = (insn >> 12) & 0xF
            sh = (insn >> 5) & 3
            if I_misc:
                imm8 = ((insn >> 4) & 0xF0) | (insn & 0xF)
                off_expr = f"0x{imm8:x}u"
            else:
                rm = insn & 0xF
                off_expr = reg_expr(rm, pc_val)
            body.append(f"uint32_t base = {reg_expr(rn, pc_val)};")
            comb = f"(base + {off_expr})" if U else f"(base - {off_expr})"
            if P:
                body.append(f"uint32_t ea = {comb};")
                ea_expr = "ea"
                wb_stmt = f"cpu.r[{rn}] = ea;" if W else None
            else:
                ea_expr = "base"
                wb_stmt = f"cpu.r[{rn}] = {comb};"

            if L == 0 and sh == 1: # STRH
                body.append(f"cpu.write16({ea_expr}, static_cast<uint16_t>({reg_expr(rd, pc_val)}));")
                if wb_stmt: body.append(wb_stmt)
            elif L == 0 and sh == 2: # LDRD
                body.append(f"uint32_t v0 = cpu.mem32({ea_expr}); uint32_t v1 = cpu.mem32({ea_expr} + 4u);")
                if wb_stmt: body.append(wb_stmt)
                body.append(f"cpu.r[{rd}] = v0; cpu.r[{rd + 1}] = v1;")
            elif L == 0 and sh == 3: # STRD
                body.append(f"cpu.write32({ea_expr}, {reg_expr(rd, pc_val)}); cpu.write32({ea_expr} + 4u, {reg_expr(rd + 1, pc_val)});")
                if wb_stmt: body.append(wb_stmt)
            elif L == 1 and sh == 1: # LDRH
                body.append(f"uint32_t val = cpu.mem16({ea_expr});")
                if wb_stmt: body.append(wb_stmt)
                body.append(f"cpu.r[{rd}] = val;")
            elif L == 1 and sh == 2: # LDRSB
                body.append(f"uint32_t val = static_cast<uint32_t>(static_cast<int32_t>(cpu.mems8({ea_expr})));")
                if wb_stmt: body.append(wb_stmt)
                body.append(f"cpu.r[{rd}] = val;")
            elif L == 1 and sh == 3: # LDRSH
                body.append(f"uint32_t val = static_cast<uint32_t>(static_cast<int32_t>(cpu.mems16({ea_expr})));")
                if wb_stmt: body.append(wb_stmt)
                body.append(f"cpu.r[{rd}] = val;")
        else:
            # Standard Data Processing
            op = (insn >> 21) & 0xF
            S  = (insn >> 20) & 1
            rn = (insn >> 16) & 0xF
            rd = (insn >> 12) & 0xF
            is_logical = op in (0, 1, 8, 9, 12, 13, 14, 15)
            need_cout  = (S == 1) and is_logical

            # Note: If I==0 and bit 4==1 (register-specified shift), PC reads as addr + 12
            pc_for_dp = (addr + 12) & 0xFFFFFFFF if (not I and ((insn >> 4) & 1)) else pc_val

            if I:
                rot = ((insn >> 8) & 0xF) * 2
                imm8 = insn & 0xFF
                imm_val = ((imm8 >> rot) | (imm8 << (32 - rot))) & 0xFFFFFFFF if rot else imm8
                op2_expr = f"0x{imm_val:08x}u"
                if need_cout:
                    cout_expr = "cpu.C" if rot == 0 else f"{(imm_val >> 31) & 1}u"
            else:
                rm = insn & 0xF
                rm_s = reg_expr(rm, pc_for_dp)
                sh_type = (insn >> 5) & 3
                if (insn >> 4) & 1:
                    rs = (insn >> 8) & 0xF
                    rs_s = reg_expr(rs, pc_val)
                    body.append("uint32_t sc;")
                    fn = ["sh_lsl_reg", "sh_lsr_reg", "sh_asr_reg", "sh_ror_reg"][sh_type]
                    body.append(f"uint32_t op2 = cpu.{fn}({rm_s}, {rs_s}, sc);")
                    op2_expr = "op2"
                    cout_expr = "sc"
                else:
                    sh_imm = (insn >> 7) & 0x1F
                    if sh_type == 0 and sh_imm == 0:
                        op2_expr = rm_s
                        cout_expr = "cpu.C"
                    else:
                        body.append("uint32_t sc;")
                        fn = ["sh_lsl_imm", "sh_lsr_imm", "sh_asr_imm", "sh_ror_imm"][sh_type]
                        body.append(f"uint32_t op2 = cpu.{fn}({rm_s}, {sh_imm}, sc);")
                        op2_expr = "op2"
                        cout_expr = "sc"

            rn_s = reg_expr(rn, pc_for_dp)
            if op in (8, 9, 10, 11):
                # TST, TEQ, CMP, CMN (no rd write)
                if op == 8:    # TST
                    body.append(f"cpu.set_nzc({rn_s} & {op2_expr}, {cout_expr});")
                elif op == 9:  # TEQ
                    body.append(f"cpu.set_nzc({rn_s} ^ {op2_expr}, {cout_expr});")
                elif op == 10: # CMP
                    body.append(f"(void)cpu.sub_s({rn_s}, {op2_expr});")
                elif op == 11: # CMN
                    body.append(f"(void)cpu.add_s({rn_s}, {op2_expr});")
            else:
                if S:
                    if op == 0:    res_e = f"{rn_s} & {op2_expr}"
                    elif op == 1:  res_e = f"{rn_s} ^ {op2_expr}"
                    elif op == 2:  res_e = f"cpu.sub_s({rn_s}, {op2_expr})"
                    elif op == 3:  res_e = f"cpu.sub_s({op2_expr}, {rn_s})"
                    elif op == 4:  res_e = f"cpu.add_s({rn_s}, {op2_expr})"
                    elif op == 5:  res_e = f"cpu.adc_s({rn_s}, {op2_expr})"
                    elif op == 6:  res_e = f"cpu.sbc_s({rn_s}, {op2_expr})"
                    elif op == 7:  res_e = f"cpu.sbc_s({op2_expr}, {rn_s})"
                    elif op == 12: res_e = f"{rn_s} | {op2_expr}"
                    elif op == 13: res_e = f"{op2_expr}"
                    elif op == 14: res_e = f"{rn_s} & ~({op2_expr})"
                    elif op == 15: res_e = f"~({op2_expr})"
                    body.append(f"uint32_t res = {res_e};")
                    if is_logical:
                        body.append(f"cpu.set_nzc(res, {cout_expr});")
                else:
                    if op == 0:    res_e = f"{rn_s} & {op2_expr}"
                    elif op == 1:  res_e = f"{rn_s} ^ {op2_expr}"
                    elif op == 2:  res_e = f"{rn_s} - {op2_expr}"
                    elif op == 3:  res_e = f"{op2_expr} - {rn_s}"
                    elif op == 4:  res_e = f"{rn_s} + {op2_expr}"
                    elif op == 5:  res_e = f"{rn_s} + {op2_expr} + cpu.C"
                    elif op == 6:  res_e = f"{rn_s} - {op2_expr} - (1u - cpu.C)"
                    elif op == 7:  res_e = f"{op2_expr} - {rn_s} - (1u - cpu.C)"
                    elif op == 12: res_e = f"{rn_s} | {op2_expr}"
                    elif op == 13: res_e = f"{op2_expr}"
                    elif op == 14: res_e = f"{rn_s} & ~({op2_expr})"
                    elif op == 15: res_e = f"~({op2_expr})"
                    body.append(f"uint32_t res = {res_e};")

                if rd == 15:
                    body.append("cpu.r[15] = res & ~3u; return;")
                    if cond == 0xE:
                        branches_uncond = True
                else:
                    body.append(f"cpu.r[{rd}] = res;")
    else:
        raise RuntimeError(f"Unhandled instruction at 0x{addr:08x}: 0x{insn:08x}")

    inner = " ".join(body)
    if cond_str:
        stmt = f"if ({cond_str}) {{ {inner} }}"
    else:
        stmt = f"{{ {inner} }}"
    return stmt, branches_uncond

# Group pages (4 KB per page: page_idx = addr >> 12, from 0x04e to 0x149)
FIRST_PAGE = PLT_START >> 12   # 0x04e
LAST_PAGE  = (TEXT_END - 1) >> 12 # 0x149
NUM_CHUNKS = 16

pages_per_chunk = (LAST_PAGE - FIRST_PAGE + 1 + NUM_CHUNKS - 1) // NUM_CHUNKS

all_page_ids = list(range(FIRST_PAGE, LAST_PAGE + 1))

for chunk_idx in range(NUM_CHUNKS):
    c_pages = all_page_ids[chunk_idx * pages_per_chunk : (chunk_idx + 1) * pages_per_chunk]
    lines = ['#include "../runtime/arm_cpu.h"\n']
    for p in c_pages:
        p_start = max(p << 12, PLT_START)
        p_end   = min((p + 1) << 12, TEXT_END)
        lines.append(f"void arm_page_{p:03x}(ArmCPU& cpu) {{")
        lines.append("    switch (cpu.r[15]) {")
        prev_terminated = True
        for addr in range(p_start, p_end, 4):
            if not is_code.get(addr, False):
                if not prev_terminated:
                    lines.append(f"        cpu.r[15] = 0x{addr:08x}u; return;")
                    prev_terminated = True
                continue
            insn = struct.unpack_from("<I", elf, addr)[0]
            stmt, branches_uncond = emit_insn(addr, insn)
            lines.append(f"    case 0x{addr:08x}u: {stmt}")
            prev_terminated = branches_uncond
        if not prev_terminated:
            lines.append(f"        cpu.r[15] = 0x{p_end:08x}u; return;")
        lines.append("    default: return;")
        lines.append("    }")
        lines.append("}\n")

    chunk_path = os.path.join(OUT_DIR, f"arm_chunk_{chunk_idx:02d}.cpp")
    with open(chunk_path, "w") as f:
        f.write("\n".join(lines))

# Generate arm_dispatch.cpp
disp_lines = [
    '#include "../runtime/arm_cpu.h"',
    '#include <cstdio>',
    '#include <cstdlib>',
    ''
]
for p in all_page_ids:
    disp_lines.append(f"void arm_page_{p:03x}(ArmCPU& cpu);")

disp_lines.append("")
disp_lines.append("void arm_run_until_return(ArmCPU& cpu, uint32_t stop_pc) {")
disp_lines.append("    while (!cpu.halted && cpu.r[15] != stop_pc) {")
disp_lines.append("        uint32_t pc = cpu.r[15];")
disp_lines.append("        if (pc >= HLE_TRAP_BASE) {")
disp_lines.append("            arm_dispatch_hle(cpu, pc);")
disp_lines.append("            continue;")
disp_lines.append("        }")
disp_lines.append("        switch (pc >> 12) {")
for p in all_page_ids:
    disp_lines.append(f"        case 0x{p:03x}u: arm_page_{p:03x}(cpu); break;")
disp_lines.append("        default:")
disp_lines.append('            std::fprintf(stderr, "[ARM] Wild PC=0x%08x (LR=0x%08x SP=0x%08x)\\n", pc, cpu.r[14], cpu.r[13]);')
disp_lines.append("            cpu.halted = true;")
disp_lines.append("            break;")
disp_lines.append("        }")
disp_lines.append("    }")
disp_lines.append("}")

with open(os.path.join(OUT_DIR, "arm_dispatch.cpp"), "w") as f:
    f.write("\n".join(disp_lines) + "\n")

print(f"Successfully generated {NUM_CHUNKS} chunks ({len(all_page_ids)} pages) in {OUT_DIR}")
