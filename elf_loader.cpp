#include "arm_cpu.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static constexpr uint32_t HEAP_START = 0x01000000u;
static constexpr uint32_t HEAP_END   = 0x06800000u;

struct FreeBlock {
    uint32_t addr;
    uint32_t size;
};

static uint32_t g_heap_top = HEAP_START;
static std::vector<FreeBlock> g_free_list;
static std::vector<std::string> g_dynsym_names;

const char* elf_get_import_name(uint32_t sym_idx) {
    if (sym_idx < g_dynsym_names.size()) {
        return g_dynsym_names[sym_idx].c_str();
    }
    return "";
}

uint32_t guest_malloc(ArmCPU& cpu, uint32_t size) {
    if (size == 0) size = 4;
    uint32_t aligned = (size + 15u) & ~15u;

    // Search free list for best/first fit
    for (size_t i = 0; i < g_free_list.size(); ++i) {
        if (g_free_list[i].size >= aligned && g_free_list[i].size <= aligned * 2 + 64) {
            uint32_t addr = g_free_list[i].addr;
            g_free_list[i] = g_free_list.back();
            g_free_list.pop_back();
            std::memset(cpu.mem + addr, 0, aligned);
            return addr;
        }
    }

    if (g_heap_top + 16u + aligned > HEAP_END) {
        // Fallback: any block large enough in free list
        for (size_t i = 0; i < g_free_list.size(); ++i) {
            if (g_free_list[i].size >= aligned) {
                uint32_t addr = g_free_list[i].addr;
                g_free_list[i] = g_free_list.back();
                g_free_list.pop_back();
                std::memset(cpu.mem + addr, 0, aligned);
                return addr;
            }
        }
        std::fprintf(stderr, "[HEAP] Out of guest heap memory! size=%u\n", size);
        return 0;
    }

    uint32_t header_addr = g_heap_top;
    uint32_t payload_addr = header_addr + 16u;
    g_heap_top = payload_addr + aligned;

    cpu.write32(header_addr + 0, aligned);
    cpu.write32(header_addr + 4, 0xCAFEBABEu);
    std::memset(cpu.mem + payload_addr, 0, aligned);
    return payload_addr;
}

void guest_free(ArmCPU& cpu, uint32_t ptr) {
    if (ptr < HEAP_START + 16u || ptr >= g_heap_top) return;
    uint32_t header_addr = ptr - 16u;
    if (cpu.mem32(header_addr + 4) != 0xCAFEBABEu) return;
    uint32_t sz = cpu.mem32(header_addr + 0);
    g_free_list.push_back({ptr, sz});
}

uint32_t guest_strdup(ArmCPU& cpu, const char* s) {
    if (!s) s = "";
    uint32_t len = static_cast<uint32_t>(std::strlen(s));
    uint32_t ptr = guest_malloc(cpu, len + 1u);
    if (ptr) {
        std::memcpy(cpu.mem + ptr, s, len + 1u);
    }
    return ptr;
}

void arm_call_func(ArmCPU& cpu, uint32_t func_addr, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    uint32_t saved_r[16];
    std::memcpy(saved_r, cpu.r, sizeof(saved_r));
    uint32_t saved_sp = cpu.r[13];

    cpu.r[0]  = a0;
    cpu.r[1]  = a1;
    cpu.r[2]  = a2;
    cpu.r[3]  = a3;
    cpu.r[14] = RETURN_SENTINEL;
    cpu.r[15] = func_addr & ~3u;

    arm_run_until_return(cpu, RETURN_SENTINEL);

    uint32_t ret_r0 = cpu.r[0];
    uint32_t ret_r1 = cpu.r[1];
    std::memcpy(cpu.r, saved_r, sizeof(saved_r));
    cpu.r[0]  = ret_r0;
    cpu.r[1]  = ret_r1;
    cpu.r[13] = saved_sp;
}

bool elf_load_app_so(ArmCPU& cpu, const char* app_so_path) {
    FILE* f = std::fopen(app_so_path, "rb");
    if (!f) {
        std::fprintf(stderr, "[ELF] Failed to open %s\n", app_so_path);
        return false;
    }
    std::fseek(f, 0, SEEK_END);
    size_t file_size = static_cast<size_t>(std::ftell(f));
    std::fseek(f, 0, SEEK_SET);

    std::vector<uint8_t> elf(file_size);
    if (std::fread(elf.data(), 1, file_size, f) != file_size) {
        std::fclose(f);
        return false;
    }
    std::fclose(f);

    // Allocate 128 MB guest memory
    if (!cpu.mem) {
        cpu.mem = static_cast<uint8_t*>(std::calloc(1, GUEST_MEM_SIZE));
    } else {
        std::memset(cpu.mem, 0, GUEST_MEM_SIZE);
    }
    std::memset(cpu.r, 0, sizeof(cpu.r));
    cpu.N = cpu.Z = cpu.C = cpu.V = 0;
    cpu.halted = false;
    cpu.step_count = 0;
    cpu.r[13] = 0x07F00000u; // Initial SP
    g_heap_top = HEAP_START;
    g_free_list.clear();

    // Load PT_LOAD Segment 0: vaddr=0x00000000, offset=0x00000000, filesz=0x0016b344
    std::memcpy(cpu.mem + 0x00000000u, elf.data() + 0x00000000u, 0x0016b344u);
    // Load PT_LOAD Segment 1: vaddr=0x00173344, offset=0x0016b344, filesz=0x00001034, memsz=0x00012aa0
    std::memcpy(cpu.mem + 0x00173344u, elf.data() + 0x0016b344u, 0x00001034u);

    // Parse .dynsym (0x00004a64, size 0x0000a5d0) and .dynstr (0x0000f034, size 0x000163c4)
    const uint8_t* dynsym = elf.data() + 0x00004a64u;
    const char*    dynstr = reinterpret_cast<const char*>(elf.data() + 0x0000f034u);
    size_t num_dynsym = 0x0000a5d0u / 16u;
    g_dynsym_names.resize(num_dynsym);

    for (size_t i = 0; i < num_dynsym; ++i) {
        uint32_t st_name;
        std::memcpy(&st_name, dynsym + i * 16u, 4);
        g_dynsym_names[i] = std::string(dynstr + st_name);
    }

    auto apply_rel_section = [&](uint32_t sec_off, uint32_t sec_size) {
        for (uint32_t off = 0; off < sec_size; off += 8u) {
            uint32_t r_offset, r_info;
            std::memcpy(&r_offset, elf.data() + sec_off + off, 4);
            std::memcpy(&r_info,   elf.data() + sec_off + off + 4u, 4);
            uint32_t r_type  = r_info & 0xFFu;
            uint32_t sym_idx = r_info >> 8;

            if (r_type == 23u) {
                // R_ARM_RELATIVE: base_addr == 0, in-place addend is already the final address
                continue;
            }
            if (r_type == 2u || r_type == 21u || r_type == 22u) {
                uint32_t st_value = 0;
                uint16_t st_shndx = 0;
                std::memcpy(&st_value, dynsym + sym_idx * 16u + 4u, 4);
                std::memcpy(&st_shndx, dynsym + sym_idx * 16u + 14u, 2);

                uint32_t sym_addr = (st_shndx != 0) ? st_value : (HLE_TRAP_BASE + sym_idx * 4u);
                if (r_type == 2u) {
                    // R_ARM_ABS32: add in-place addend
                    cpu.write32(r_offset, cpu.mem32(r_offset) + sym_addr);
                } else {
                    // R_ARM_GLOB_DAT / R_ARM_JUMP_SLOT
                    cpu.write32(r_offset, sym_addr);
                }
            }
        }
    };

    // Apply .rel.dyn (0x00026904, size 0x00026460) and .rel.plt (0x0004cd64, size 0x00001580)
    apply_rel_section(0x00026904u, 0x00026460u);
    apply_rel_section(0x0004cd64u, 0x00001580u);

    // Initialize fixed HLE singletons in 0x00190000..0x00191000
    // CAppManager singleton at 0x00190100: +0x0c points to CLogFile singleton at 0x00190200
    cpu.write32(0x00190100u + 0x0cu, 0x00190200u);
    // Dummy ICoreMPI vtable at 0x00190400: all entries point to trap 0xFFFF8004 (returns 1 / true)
    for (uint32_t i = 0; i < 16u; ++i) {
        cpu.write32(0x00190400u + i * 4u, 0xFFFF8004u);
    }

    // Execute all 102 .init_array constructors (0x00173344 .. 0x001734dc)
    for (uint32_t a = 0x00173344u; a < 0x001734dcu; a += 4u) {
        uint32_t ctor = cpu.mem32(a);
        if (ctor && ctor < HLE_TRAP_BASE) {
            arm_call_func(cpu, ctor);
        }
    }

    return true;
}
