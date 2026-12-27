#pragma once
#include <cstdint>
#include <cstring>

static constexpr uint32_t GUEST_MEM_SIZE = 128u * 1024u * 1024u; // 128 MB
static constexpr uint32_t GUEST_MEM_MASK = GUEST_MEM_SIZE - 1u;
static constexpr uint32_t HLE_TRAP_BASE  = 0xFFFF0000u;
static constexpr uint32_t RETURN_SENTINEL = 0xFFFFF000u;

struct ArmCPU {
    uint32_t r[16];
    uint32_t N, Z, C, V;
    uint8_t* mem;
    bool halted;
    uint64_t step_count;

    inline uint32_t mem32(uint32_t addr) const {
        uint32_t v;
        std::memcpy(&v, mem + (addr & GUEST_MEM_MASK), 4);
        return v;
    }
    inline uint16_t mem16(uint32_t addr) const {
        uint16_t v;
        std::memcpy(&v, mem + (addr & GUEST_MEM_MASK), 2);
        return v;
    }
    inline int16_t mems16(uint32_t addr) const {
        int16_t v;
        std::memcpy(&v, mem + (addr & GUEST_MEM_MASK), 2);
        return v;
    }
    inline uint8_t mem8(uint32_t addr) const {
        return mem[addr & GUEST_MEM_MASK];
    }
    inline int8_t mems8(uint32_t addr) const {
        return static_cast<int8_t>(mem[addr & GUEST_MEM_MASK]);
    }
    inline void write32(uint32_t addr, uint32_t val) {
        std::memcpy(mem + (addr & GUEST_MEM_MASK), &val, 4);
    }
    inline void write16(uint32_t addr, uint16_t val) {
        std::memcpy(mem + (addr & GUEST_MEM_MASK), &val, 2);
    }
    inline void write8(uint32_t addr, uint8_t val) {
        mem[addr & GUEST_MEM_MASK] = val;
    }

    inline void set_nz(uint32_t res) {
        N = (res >> 31) & 1u;
        Z = (res == 0u) ? 1u : 0u;
    }
    inline void set_nzc(uint32_t res, uint32_t carry) {
        N = (res >> 31) & 1u;
        Z = (res == 0u) ? 1u : 0u;
        C = carry & 1u;
    }

    inline uint32_t add_s(uint32_t a, uint32_t b) {
        uint64_t sum = static_cast<uint64_t>(a) + static_cast<uint64_t>(b);
        uint32_t res = static_cast<uint32_t>(sum);
        N = (res >> 31) & 1u;
        Z = (res == 0u) ? 1u : 0u;
        C = static_cast<uint32_t>((sum >> 32) & 1u);
        V = ((~(a ^ b) & (a ^ res)) >> 31) & 1u;
        return res;
    }

    inline uint32_t sub_s(uint32_t a, uint32_t b) {
        uint32_t res = a - b;
        N = (res >> 31) & 1u;
        Z = (res == 0u) ? 1u : 0u;
        C = (a >= b) ? 1u : 0u;
        V = (((a ^ b) & (a ^ res)) >> 31) & 1u;
        return res;
    }

    inline uint32_t adc_s(uint32_t a, uint32_t b) {
        uint64_t sum = static_cast<uint64_t>(a) + static_cast<uint64_t>(b) + static_cast<uint64_t>(C);
        uint32_t res = static_cast<uint32_t>(sum);
        N = (res >> 31) & 1u;
        Z = (res == 0u) ? 1u : 0u;
        C = static_cast<uint32_t>((sum >> 32) & 1u);
        V = ((~(a ^ b) & (a ^ res)) >> 31) & 1u;
        return res;
    }

    inline uint32_t sbc_s(uint32_t a, uint32_t b) {
        uint64_t borrow = 1u - C;
        uint64_t diff = static_cast<uint64_t>(a) - static_cast<uint64_t>(b) - borrow;
        uint32_t res = static_cast<uint32_t>(diff);
        N = (res >> 31) & 1u;
        Z = (res == 0u) ? 1u : 0u;
        C = (static_cast<uint64_t>(a) >= static_cast<uint64_t>(b) + borrow) ? 1u : 0u;
        V = (((a ^ b) & (a ^ res)) >> 31) & 1u;
        return res;
    }

    // Immediate shifts (imm in 0..31)
    inline uint32_t sh_lsl_imm(uint32_t val, uint32_t imm, uint32_t& cout) const {
        if (imm == 0u) { cout = C; return val; }
        cout = (val >> (32u - imm)) & 1u;
        return val << imm;
    }
    inline uint32_t sh_lsr_imm(uint32_t val, uint32_t imm, uint32_t& cout) const {
        if (imm == 0u) { cout = (val >> 31) & 1u; return 0u; }
        cout = (val >> (imm - 1u)) & 1u;
        return val >> imm;
    }
    inline uint32_t sh_asr_imm(uint32_t val, uint32_t imm, uint32_t& cout) const {
        if (imm == 0u) {
            uint32_t s = (val >> 31) & 1u;
            cout = s;
            return s ? 0xFFFFFFFFu : 0u;
        }
        cout = (val >> (imm - 1u)) & 1u;
        return static_cast<uint32_t>(static_cast<int32_t>(val) >> imm);
    }
    inline uint32_t sh_ror_imm(uint32_t val, uint32_t imm, uint32_t& cout) const {
        if (imm == 0u) { // RRX
            cout = val & 1u;
            return (C << 31) | (val >> 1);
        }
        cout = (val >> (imm - 1u)) & 1u;
        return (val >> imm) | (val << (32u - imm));
    }

    // Register shifts (rs = bottom 8 bits of register)
    inline uint32_t sh_lsl_reg(uint32_t val, uint32_t rs, uint32_t& cout) const {
        uint32_t s = rs & 0xFFu;
        if (s == 0u) { cout = C; return val; }
        if (s < 32u) { cout = (val >> (32u - s)) & 1u; return val << s; }
        if (s == 32u) { cout = val & 1u; return 0u; }
        cout = 0u;
        return 0u;
    }
    inline uint32_t sh_lsr_reg(uint32_t val, uint32_t rs, uint32_t& cout) const {
        uint32_t s = rs & 0xFFu;
        if (s == 0u) { cout = C; return val; }
        if (s < 32u) { cout = (val >> (s - 1u)) & 1u; return val >> s; }
        if (s == 32u) { cout = (val >> 31) & 1u; return 0u; }
        cout = 0u;
        return 0u;
    }
    inline uint32_t sh_asr_reg(uint32_t val, uint32_t rs, uint32_t& cout) const {
        uint32_t s = rs & 0xFFu;
        if (s == 0u) { cout = C; return val; }
        if (s < 32u) {
            cout = (val >> (s - 1u)) & 1u;
            return static_cast<uint32_t>(static_cast<int32_t>(val) >> s);
        }
        uint32_t sign = (val >> 31) & 1u;
        cout = sign;
        return sign ? 0xFFFFFFFFu : 0u;
    }
    inline uint32_t sh_ror_reg(uint32_t val, uint32_t rs, uint32_t& cout) const {
        uint32_t s = rs & 0xFFu;
        if (s == 0u) { cout = C; return val; }
        uint32_t r = s & 31u;
        if (r == 0u) { cout = (val >> 31) & 1u; return val; }
        cout = (val >> (r - 1u)) & 1u;
        return (val >> r) | (val << (32u - r));
    }
};

// Runtime & HLE declarations
void arm_dispatch_hle(ArmCPU& cpu, uint32_t trap_addr);
void arm_run_until_return(ArmCPU& cpu, uint32_t target_pc);
void arm_call_func(ArmCPU& cpu, uint32_t func_addr, uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0, uint32_t a3 = 0);
uint32_t guest_malloc(ArmCPU& cpu, uint32_t size);
void guest_free(ArmCPU& cpu, uint32_t ptr);
uint32_t guest_strdup(ArmCPU& cpu, const char* s);
