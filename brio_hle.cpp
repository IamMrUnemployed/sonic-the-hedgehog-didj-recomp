#include "arm_cpu.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <ctime>
#include <string>
#include <vector>
#include <dirent.h>
#include <sys/stat.h>
#include <direct.h>
#include <windows.h>

extern const char* elf_get_import_name(uint32_t sym_idx);
extern bool gles_handle_call(ArmCPU& cpu, const char* name);
extern bool audio_handle_call(ArmCPU& cpu, const char* name);

static std::string g_game_root = ".";
static FILE* g_files[256] = {nullptr};
static DIR*  g_dirs[64]   = {nullptr};
static FILE* g_ini_out_file = nullptr;
static uint32_t g_player_bitz = 0;
static bool g_bitz_loaded = false;
static DWORD g_start_tick = 0;
static uint32_t g_virtual_ms_offset = 0;

void hle_set_game_root(const char* root) {
    g_game_root = root ? root : ".";
    g_start_tick = GetTickCount();
}

void hle_advance_virtual_time(uint32_t ms) {
    g_virtual_ms_offset += ms;
}

std::string hle_resolve_path(const char* guest_path) {
    if (!guest_path || !guest_path[0]) return g_game_root;
    std::string p(guest_path);
    for (char& c : p) {
        if (c == '/') c = '\\';
    }
    while (!p.empty() && p[0] == '\\') p.erase(p.begin());
    if (p.size() >= 2 && p[0] == '.' && p[1] == '\\') p.erase(0, 2);
    if (p.empty()) return g_game_root;
    return g_game_root + "\\" + p;
}

static void ensure_profile_ini_exists() {
    std::string saves_dir = hle_resolve_path("Saves");
    _mkdir(saves_dir.c_str());
    std::string save_prof = hle_resolve_path("Saves/Profile.ini");
    FILE* f = std::fopen(save_prof.c_str(), "rb");
    if (f) {
        std::fclose(f);
        return;
    }
    std::string default_prof = hle_resolve_path("Profiles/Profile.ini");
    FILE* src = std::fopen(default_prof.c_str(), "rb");
    if (src) {
        std::fseek(src, 0, SEEK_END);
        long sz = std::ftell(src);
        std::fseek(src, 0, SEEK_SET);
        std::vector<char> buf(sz > 0 ? sz : 0);
        if (sz > 0) std::fread(buf.data(), 1, sz, src);
        std::fclose(src);
        FILE* dst = std::fopen(save_prof.c_str(), "wb");
        if (dst) {
            if (sz > 0) std::fwrite(buf.data(), 1, sz, dst);
            std::fclose(dst);
        }
    }
}

static std::vector<std::string> scan_micromods() {
    std::vector<std::string> mods;
    std::string root = hle_resolve_path("MicroMods");
    _mkdir(root.c_str());

    std::string pattern = root + "\\*";
    WIN32_FIND_DATAA fd;
    HANDLE hFind = FindFirstFileA(pattern.c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                std::strcmp(fd.cFileName, ".") != 0 &&
                std::strcmp(fd.cFileName, "..") != 0) {
                std::string ini = root + "\\" + fd.cFileName + "\\MenuInfo.ini";
                DWORD attr = GetFileAttributesA(ini.c_str());
                if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
                    mods.push_back(std::string("MicroMods/") + fd.cFileName);
                }
            }
        } while (FindNextFileA(hFind, &fd));
        FindClose(hFind);
    }

    std::string direct_ini = root + "\\MenuInfo.ini";
    DWORD direct_attr = GetFileAttributesA(direct_ini.c_str());
    if (direct_attr != INVALID_FILE_ATTRIBUTES && !(direct_attr & FILE_ATTRIBUTE_DIRECTORY)) {
        mods.push_back("MicroMods");
    }

    return mods;
}

// Self-contained RFC 1950 / RFC 1951 (zlib / DEFLATE) decompressor
namespace mini_zlib {
struct BitStream {
    const uint8_t* src;
    size_t size;
    size_t pos;
    uint32_t bitbuf;
    int bitcnt;

    void init(const uint8_t* s, size_t n) {
        src = s; size = n; pos = 0; bitbuf = 0; bitcnt = 0;
    }
    void fill(int n) {
        while (bitcnt < n) {
            uint8_t b = (pos < size) ? src[pos++] : 0;
            bitbuf |= static_cast<uint32_t>(b) << bitcnt;
            bitcnt += 8;
        }
    }
    uint32_t peek(int n) { fill(n); return bitbuf & ((1u << n) - 1u); }
    void drop(int n) { bitbuf >>= n; bitcnt -= n; }
    uint32_t bits(int n) { uint32_t v = peek(n); drop(n); return v; }
    void align_byte() { int skip = bitcnt & 7; drop(skip); }
};

struct HuffTree {
    uint16_t counts[16];
    uint16_t symbols[288];

    void build(const uint8_t* lengths, int num_syms) {
        std::memset(counts, 0, sizeof(counts));
        for (int i = 0; i < num_syms; ++i) {
            if (lengths[i] < 16) counts[lengths[i]]++;
        }
        counts[0] = 0;
        uint16_t offsets[16];
        uint16_t sum = 0;
        for (int i = 1; i < 16; ++i) {
            offsets[i] = sum;
            sum += counts[i];
        }
        for (int i = 0; i < num_syms; ++i) {
            uint8_t len = lengths[i];
            if (len != 0 && len < 16) {
                symbols[offsets[len]++] = static_cast<uint16_t>(i);
            }
        }
    }

    int decode(BitStream& bs) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= 15; ++len) {
            code |= static_cast<int>(bs.bits(1));
            int count = counts[len];
            if (code - count < first) {
                return symbols[index + (code - first)];
            }
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        return -1;
    }
};

int uncompress(uint8_t* dst, uint32_t* dst_len_io, const uint8_t* src, uint32_t src_len) {
    if (src_len < 6) return -3; // Z_DATA_ERROR
    // Skip 2-byte zlib header (CMF + FLG)
    BitStream bs;
    bs.init(src + 2, src_len - 2);

    uint32_t out_pos = 0;
    uint32_t out_cap = *dst_len_io;

    static const uint16_t len_base[29] = {
        3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258
    };
    static const uint8_t len_extra[29] = {
        0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
    };
    static const uint16_t dist_base[30] = {
        1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
    };
    static const uint8_t dist_extra[30] = {
        0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
    };
    static const uint8_t clen_order[19] = {
        16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
    };

    int bfinal = 0;
    while (!bfinal) {
        bfinal = bs.bits(1);
        int btype = bs.bits(2);
        if (btype == 0) {
            bs.align_byte();
            uint32_t len = bs.bits(16);
            uint32_t nlen = bs.bits(16);
            (void)nlen;
            for (uint32_t i = 0; i < len; ++i) {
                uint8_t b = (bs.pos < bs.size) ? bs.src[bs.pos++] : 0;
                if (out_pos < out_cap) dst[out_pos] = b;
                out_pos++;
            }
        } else if (btype == 1 || btype == 2) {
            HuffTree lit_tree, dist_tree;
            if (btype == 1) {
                uint8_t lengths[288];
                for (int i = 0; i <= 143; ++i) lengths[i] = 8;
                for (int i = 144; i <= 255; ++i) lengths[i] = 9;
                for (int i = 256; i <= 279; ++i) lengths[i] = 7;
                for (int i = 280; i <= 287; ++i) lengths[i] = 8;
                lit_tree.build(lengths, 288);
                uint8_t dlengths[32];
                for (int i = 0; i < 32; ++i) dlengths[i] = 5;
                dist_tree.build(dlengths, 32);
            } else {
                int hlit  = bs.bits(5) + 257;
                int hdist = bs.bits(5) + 1;
                int hclen = bs.bits(4) + 4;
                uint8_t clengths[19] = {0};
                for (int i = 0; i < hclen; ++i) {
                    clengths[clen_order[i]] = static_cast<uint8_t>(bs.bits(3));
                }
                HuffTree code_tree;
                code_tree.build(clengths, 19);
                uint8_t lengths[320] = {0};
                int idx = 0;
                while (idx < hlit + hdist) {
                    int sym = code_tree.decode(bs);
                    if (sym < 0) return -3;
                    if (sym < 16) {
                        lengths[idx++] = static_cast<uint8_t>(sym);
                    } else if (sym == 16) {
                        int rep = bs.bits(2) + 3;
                        uint8_t prev = (idx > 0) ? lengths[idx - 1] : 0;
                        while (rep-- > 0 && idx < hlit + hdist) lengths[idx++] = prev;
                    } else if (sym == 17) {
                        int rep = bs.bits(3) + 3;
                        while (rep-- > 0 && idx < hlit + hdist) lengths[idx++] = 0;
                    } else if (sym == 18) {
                        int rep = bs.bits(7) + 11;
                        while (rep-- > 0 && idx < hlit + hdist) lengths[idx++] = 0;
                    }
                }
                lit_tree.build(lengths, hlit);
                dist_tree.build(lengths + hlit, hdist);
            }

            while (true) {
                int sym = lit_tree.decode(bs);
                if (sym < 0) return -3;
                if (sym < 256) {
                    if (out_pos < out_cap) dst[out_pos] = static_cast<uint8_t>(sym);
                    out_pos++;
                } else if (sym == 256) {
                    break;
                } else {
                    sym -= 257;
                    if (sym >= 29) return -3;
                    uint32_t length = len_base[sym] + bs.bits(len_extra[sym]);
                    int dsym = dist_tree.decode(bs);
                    if (dsym < 0 || dsym >= 30) return -3;
                    uint32_t dist = dist_base[dsym] + bs.bits(dist_extra[dsym]);
                    for (uint32_t i = 0; i < length; ++i) {
                        uint8_t b = (out_pos >= dist && (out_pos - dist) < out_cap) ? dst[out_pos - dist] : 0;
                        if (out_pos < out_cap) dst[out_pos] = b;
                        out_pos++;
                    }
                }
            }
        } else {
            return -3;
        }
    }
    *dst_len_io = out_pos;
    return 0; // Z_OK
}
} // namespace mini_zlib

static float u32_to_f32(uint32_t u) {
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}
static uint32_t f32_to_u32(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}
static double u64_to_f64(uint32_t lo, uint32_t hi) {
    uint64_t u = (static_cast<uint64_t>(hi) << 32) | lo;
    double d;
    std::memcpy(&d, &u, 8);
    return d;
}
static void f64_to_regs(ArmCPU& cpu, double d) {
    uint64_t u;
    std::memcpy(&u, &d, 8);
    cpu.r[0] = static_cast<uint32_t>(u);
    cpu.r[1] = static_cast<uint32_t>(u >> 32);
}

void arm_dispatch_hle(ArmCPU& cpu, uint32_t trap_addr) {
    // Special trap for ICoreMPI::IsValid() and dummy virtual methods on Brio MPI objects
    if (trap_addr == 0xFFFF8004u) {
        cpu.r[0] = 1u;
        cpu.r[15] = cpu.r[14] & ~3u;
        return;
    }

    // Special trap for TIniBlock::WriteToFile(const TString&) at 0x0013acac
    if (trap_addr == 0xFFFF8000u) {
        uint32_t ret_lr = cpu.r[14];
        uint32_t block_ptr = cpu.r[0];
        uint32_t tstr_ptr  = cpu.r[1];
        uint32_t sdata_ptr = cpu.mem32(tstr_ptr);
        const char* guest_fn = sdata_ptr ? reinterpret_cast<const char*>(cpu.mem + cpu.mem32(sdata_ptr + 4u)) : "";
        ensure_profile_ini_exists();
        std::string host_path = hle_resolve_path(guest_fn);
        g_ini_out_file = std::fopen(host_path.c_str(), "wb");
        if (g_ini_out_file) {
            // Call PrintToStream(const TIniBlock& block, std::ostream& os, int indent) at 0x0013995c
            arm_call_func(cpu, 0x0013995cu, block_ptr, 0x00190600u, 0u, 0u);
            std::fclose(g_ini_out_file);
            g_ini_out_file = nullptr;
            cpu.r[0] = 1u;
        } else {
            cpu.r[0] = 0u;
        }
        cpu.r[15] = ret_lr & ~3u;
        return;
    }

    uint32_t sym_idx = (trap_addr - HLE_TRAP_BASE) >> 2;
    const char* name = elf_get_import_name(sym_idx);
    uint32_t ret_lr  = cpu.r[14];

    // 1. OpenGL ES 1.1 & EGL
    if ((name[0] == 'g' && name[1] == 'l') || std::strcmp(name, "eglSwapBuffers") == 0) {
        gles_handle_call(cpu, name);
        cpu.r[15] = ret_lr & ~3u;
        return;
    }

    // 2. Brio Audio MPI
    if (std::strstr(name, "CAudioMPI") != nullptr) {
        audio_handle_call(cpu, name);
        cpu.r[15] = ret_lr & ~3u;
        return;
    }

    // 3. C++ operator new / delete / guards / RTTI / std::_List_node_base
    if (std::strcmp(name, "_Znwj") == 0 || std::strcmp(name, "_Znaj") == 0) {
        cpu.r[0] = guest_malloc(cpu, cpu.r[0]);
    } else if (std::strcmp(name, "_ZdlPv") == 0 || std::strcmp(name, "_ZdaPv") == 0 ||
               std::strcmp(name, "_ZN8CLogDatadlEPv") == 0) {
        guest_free(cpu, cpu.r[0]);
    } else if (std::strcmp(name, "__cxa_guard_acquire") == 0) {
        uint8_t v = cpu.mem8(cpu.r[0]);
        cpu.r[0] = (v == 0) ? 1u : 0u;
    } else if (std::strcmp(name, "__cxa_guard_release") == 0) {
        cpu.write8(cpu.r[0], 1);
        cpu.r[0] = 0;
    } else if (std::strcmp(name, "__cxa_guard_abort") == 0 ||
               std::strcmp(name, "__aeabi_atexit") == 0 ||
               std::strcmp(name, "__cxa_finalize") == 0 ||
               std::strcmp(name, "pthread_mutex_init") == 0 ||
               std::strcmp(name, "pthread_mutex_destroy") == 0) {
        cpu.r[0] = 0;
    } else if (std::strcmp(name, "__dynamic_cast") == 0) {
        // r0 is sub-object pointer; return r0 directly
    } else if (std::strcmp(name, "_ZNSt15_List_node_base4hookEPS_") == 0) {
        uint32_t thiz = cpu.r[0];
        uint32_t pos  = cpu.r[1];
        uint32_t prev = cpu.mem32(pos + 4u);
        cpu.write32(thiz + 0u, pos);
        cpu.write32(thiz + 4u, prev);
        cpu.write32(prev + 0u, thiz);
        cpu.write32(pos  + 4u, thiz);
    } else if (std::strcmp(name, "_ZNSt15_List_node_base6unhookEv") == 0) {
        uint32_t thiz = cpu.r[0];
        uint32_t next = cpu.mem32(thiz + 0u);
        uint32_t prev = cpu.mem32(thiz + 4u);
        cpu.write32(prev + 0u, next);
        cpu.write32(next + 4u, prev);
    } else if (std::strcmp(name, "_ZNSt15_List_node_base8transferEPS_S0_") == 0) {
        uint32_t thiz  = cpu.r[0];
        uint32_t first = cpu.r[1];
        uint32_t last  = cpu.r[2];
        if (thiz != last) {
            uint32_t last_prev  = cpu.mem32(last  + 4u);
            uint32_t first_prev = cpu.mem32(first + 4u);
            uint32_t this_prev  = cpu.mem32(thiz  + 4u);
            cpu.write32(last_prev  + 0u, thiz);
            cpu.write32(first_prev + 0u, last);
            cpu.write32(this_prev  + 0u, first);
            cpu.write32(thiz  + 4u, last_prev);
            cpu.write32(last  + 4u, first_prev);
            cpu.write32(first + 4u, this_prev);
        }
    } else if (std::strcmp(name, "_ZNSt15_List_node_base4swapERS_S0_") == 0) {
        uint32_t x = cpu.r[0];
        uint32_t y = cpu.r[1];
        uint32_t x_next = cpu.mem32(x + 0u);
        uint32_t y_next = cpu.mem32(y + 0u);
        if (x_next != x) {
            if (y_next != y) {
                uint32_t x_prev = cpu.mem32(x + 4u);
                uint32_t y_prev = cpu.mem32(y + 4u);
                cpu.write32(x + 0u, y_next);
                cpu.write32(x + 4u, y_prev);
                cpu.write32(y + 0u, x_next);
                cpu.write32(y + 4u, x_prev);
                cpu.write32(cpu.mem32(x + 0u) + 4u, x);
                cpu.write32(cpu.mem32(x + 4u) + 0u, x);
                cpu.write32(cpu.mem32(y + 0u) + 4u, y);
                cpu.write32(cpu.mem32(y + 4u) + 0u, y);
            } else {
                uint32_t x_prev = cpu.mem32(x + 4u);
                cpu.write32(y + 0u, x_next);
                cpu.write32(y + 4u, x_prev);
                cpu.write32(cpu.mem32(y + 0u) + 4u, y);
                cpu.write32(cpu.mem32(y + 4u) + 0u, y);
                cpu.write32(x + 0u, x);
                cpu.write32(x + 4u, x);
            }
        } else if (y_next != y) {
            uint32_t y_prev = cpu.mem32(y + 4u);
            cpu.write32(x + 0u, y_next);
            cpu.write32(x + 4u, y_prev);
            cpu.write32(cpu.mem32(x + 0u) + 4u, x);
            cpu.write32(cpu.mem32(x + 4u) + 0u, x);
            cpu.write32(y + 0u, y);
            cpu.write32(y + 4u, y);
        }
    }

    // 4. ARM EABI soft-float & integer division
    else if (std::strcmp(name, "__aeabi_fadd") == 0) {
        cpu.r[0] = f32_to_u32(u32_to_f32(cpu.r[0]) + u32_to_f32(cpu.r[1]));
    } else if (std::strcmp(name, "__aeabi_fmul") == 0) {
        cpu.r[0] = f32_to_u32(u32_to_f32(cpu.r[0]) * u32_to_f32(cpu.r[1]));
    } else if (std::strcmp(name, "__aeabi_fdiv") == 0) {
        cpu.r[0] = f32_to_u32(u32_to_f32(cpu.r[0]) / u32_to_f32(cpu.r[1]));
    } else if (std::strcmp(name, "__aeabi_i2f") == 0) {
        cpu.r[0] = f32_to_u32(static_cast<float>(static_cast<int32_t>(cpu.r[0])));
    } else if (std::strcmp(name, "__aeabi_f2iz") == 0) {
        cpu.r[0] = static_cast<uint32_t>(static_cast<int32_t>(u32_to_f32(cpu.r[0])));
    } else if (std::strcmp(name, "__aeabi_f2d") == 0) {
        f64_to_regs(cpu, static_cast<double>(u32_to_f32(cpu.r[0])));
    } else if (std::strcmp(name, "__aeabi_d2f") == 0) {
        cpu.r[0] = f32_to_u32(static_cast<float>(u64_to_f64(cpu.r[0], cpu.r[1])));
    } else if (std::strcmp(name, "__aeabi_dmul") == 0) {
        f64_to_regs(cpu, u64_to_f64(cpu.r[0], cpu.r[1]) * u64_to_f64(cpu.r[2], cpu.r[3]));
    } else if (std::strcmp(name, "__aeabi_d2iz") == 0) {
        cpu.r[0] = static_cast<uint32_t>(static_cast<int32_t>(u64_to_f64(cpu.r[0], cpu.r[1])));
    } else if (std::strcmp(name, "__aeabi_fcmpgt") == 0) {
        cpu.r[0] = (u32_to_f32(cpu.r[0]) > u32_to_f32(cpu.r[1])) ? 1u : 0u;
    } else if (std::strcmp(name, "__aeabi_fcmplt") == 0) {
        cpu.r[0] = (u32_to_f32(cpu.r[0]) < u32_to_f32(cpu.r[1])) ? 1u : 0u;
    } else if (std::strcmp(name, "__aeabi_idiv") == 0) {
        int32_t n = static_cast<int32_t>(cpu.r[0]);
        int32_t d = static_cast<int32_t>(cpu.r[1]);
        cpu.r[0] = (d != 0) ? static_cast<uint32_t>(n / d) : 0u;
    } else if (std::strcmp(name, "__aeabi_uidiv") == 0) {
        uint32_t n = cpu.r[0], d = cpu.r[1];
        cpu.r[0] = (d != 0) ? (n / d) : 0u;
    } else if (std::strcmp(name, "__aeabi_idivmod") == 0) {
        int32_t n = static_cast<int32_t>(cpu.r[0]);
        int32_t d = static_cast<int32_t>(cpu.r[1]);
        if (d != 0) {
            cpu.r[0] = static_cast<uint32_t>(n / d);
            cpu.r[1] = static_cast<uint32_t>(n % d);
        } else {
            cpu.r[0] = 0; cpu.r[1] = 0;
        }
    } else if (std::strcmp(name, "__aeabi_ldivmod") == 0) {
        int64_t n = static_cast<int64_t>((static_cast<uint64_t>(cpu.r[1]) << 32) | cpu.r[0]);
        int64_t d = static_cast<int64_t>((static_cast<uint64_t>(cpu.r[3]) << 32) | cpu.r[2]);
        if (d != 0) {
            uint64_t q = static_cast<uint64_t>(n / d);
            uint64_t r = static_cast<uint64_t>(n % d);
            cpu.r[0] = static_cast<uint32_t>(q);
            cpu.r[1] = static_cast<uint32_t>(q >> 32);
            cpu.r[2] = static_cast<uint32_t>(r);
            cpu.r[3] = static_cast<uint32_t>(r >> 32);
        } else {
            cpu.r[0] = cpu.r[1] = cpu.r[2] = cpu.r[3] = 0;
        }
    }

    // 5. Math & stdlib & string
    else if (std::strcmp(name, "sqrtf") == 0) {
        cpu.r[0] = f32_to_u32(std::sqrt(u32_to_f32(cpu.r[0])));
    } else if (std::strcmp(name, "tanf") == 0) {
        cpu.r[0] = f32_to_u32(std::tan(u32_to_f32(cpu.r[0])));
    } else if (std::strcmp(name, "log10") == 0) {
        f64_to_regs(cpu, std::log10(u64_to_f64(cpu.r[0], cpu.r[1])));
    } else if (std::strcmp(name, "atof") == 0) {
        const char* s = reinterpret_cast<const char*>(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK));
        f64_to_regs(cpu, std::atof(s));
    } else if (std::strcmp(name, "atoi") == 0) {
        const char* s = reinterpret_cast<const char*>(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK));
        cpu.r[0] = static_cast<uint32_t>(std::atoi(s));
    } else if (std::strcmp(name, "rand") == 0) {
        cpu.r[0] = static_cast<uint32_t>(std::rand());
    } else if (std::strcmp(name, "srand") == 0) {
        std::srand(cpu.r[0]);
    } else if (std::strcmp(name, "tolower") == 0) {
        cpu.r[0] = static_cast<uint32_t>(std::tolower(static_cast<unsigned char>(cpu.r[0])));
    } else if (std::strcmp(name, "toupper") == 0) {
        cpu.r[0] = static_cast<uint32_t>(std::toupper(static_cast<unsigned char>(cpu.r[0])));
    } else if (std::strcmp(name, "memcpy") == 0) {
        std::memcpy(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK), cpu.mem + (cpu.r[1] & GUEST_MEM_MASK), cpu.r[2]);
    } else if (std::strcmp(name, "memmove") == 0) {
        std::memmove(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK), cpu.mem + (cpu.r[1] & GUEST_MEM_MASK), cpu.r[2]);
    } else if (std::strcmp(name, "memset") == 0) {
        std::memset(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK), static_cast<int>(cpu.r[1] & 0xFFu), cpu.r[2]);
    } else if (std::strcmp(name, "strlen") == 0) {
        const char* s = reinterpret_cast<const char*>(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK));
        cpu.r[0] = static_cast<uint32_t>(std::strlen(s));
    } else if (std::strcmp(name, "strcmp") == 0) {
        const char* s1 = reinterpret_cast<const char*>(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK));
        const char* s2 = reinterpret_cast<const char*>(cpu.mem + (cpu.r[1] & GUEST_MEM_MASK));
        cpu.r[0] = static_cast<uint32_t>(std::strcmp(s1, s2));
    } else if (std::strcmp(name, "strcasecmp") == 0) {
        const char* s1 = reinterpret_cast<const char*>(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK));
        const char* s2 = reinterpret_cast<const char*>(cpu.mem + (cpu.r[1] & GUEST_MEM_MASK));
        cpu.r[0] = static_cast<uint32_t>(_stricmp(s1, s2));
    } else if (std::strcmp(name, "strncpy") == 0) {
        char* d = reinterpret_cast<char*>(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK));
        const char* s = reinterpret_cast<const char*>(cpu.mem + (cpu.r[1] & GUEST_MEM_MASK));
        std::strncpy(d, s, cpu.r[2]);
    } else if (std::strcmp(name, "strstr") == 0) {
        const char* h = reinterpret_cast<const char*>(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK));
        const char* n = reinterpret_cast<const char*>(cpu.mem + (cpu.r[1] & GUEST_MEM_MASK));
        const char* p = std::strstr(h, n);
        cpu.r[0] = p ? (cpu.r[0] + static_cast<uint32_t>(p - h)) : 0u;
    } else if (std::strcmp(name, "sscanf") == 0) {
        const char* str = reinterpret_cast<const char*>(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK));
        const char* fmt = reinterpret_cast<const char*>(cpu.mem + (cpu.r[1] & GUEST_MEM_MASK));
        uint8_t dummy[64] = {0};
        auto map_arg = [&](uint32_t gptr) -> void* {
            return gptr ? static_cast<void*>(cpu.mem + (gptr & GUEST_MEM_MASK)) : static_cast<void*>(dummy);
        };
        uint32_t sp = cpu.r[13];
        void* a0 = map_arg(cpu.r[2]);
        void* a1 = map_arg(cpu.r[3]);
        void* a2 = map_arg(cpu.mem32(sp + 0u));
        void* a3 = map_arg(cpu.mem32(sp + 4u));
        void* a4 = map_arg(cpu.mem32(sp + 8u));
        void* a5 = map_arg(cpu.mem32(sp + 12u));
        void* a6 = map_arg(cpu.mem32(sp + 16u));
        void* a7 = map_arg(cpu.mem32(sp + 20u));
        cpu.r[0] = static_cast<uint32_t>(std::sscanf(str, fmt, a0, a1, a2, a3, a4, a5, a6, a7));
    } else if (std::strcmp(name, "vsnprintf") == 0) {
        char* buf = reinterpret_cast<char*>(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK));
        size_t maxlen = cpu.r[1];
        const char* fmt = reinterpret_cast<const char*>(cpu.mem + (cpu.r[2] & GUEST_MEM_MASK));
        uint32_t ap = cpu.r[3];
        // Format string interpreter reading guest va_list at ap
        std::string out;
        for (const char* p = fmt; *p; ++p) {
            if (*p != '%') { out.push_back(*p); continue; }
            ++p;
            if (*p == '%') { out.push_back('%'); continue; }
            std::string spec = "%";
            while (*p && std::strchr("-+ #0123456789.hlL", *p)) {
                spec.push_back(*p++);
            }
            if (!*p) break;
            char c = *p;
            spec.push_back(c);
            char tmp[256];
            if (c == 's') {
                uint32_t sptr = cpu.mem32(ap); ap += 4u;
                const char* sv = sptr ? reinterpret_cast<const char*>(cpu.mem + (sptr & GUEST_MEM_MASK)) : "(null)";
                std::snprintf(tmp, sizeof(tmp), spec.c_str(), sv);
                out += tmp;
            } else if (c == 'f' || c == 'g' || c == 'e') {
                ap = (ap + 7u) & ~7u;
                double dv = u64_to_f64(cpu.mem32(ap), cpu.mem32(ap + 4u));
                ap += 8u;
                std::snprintf(tmp, sizeof(tmp), spec.c_str(), dv);
                out += tmp;
            } else {
                uint32_t iv = cpu.mem32(ap); ap += 4u;
                std::snprintf(tmp, sizeof(tmp), spec.c_str(), iv);
                out += tmp;
            }
        }
        if (maxlen > 0) {
            size_t copy_len = (out.size() < maxlen - 1) ? out.size() : (maxlen - 1);
            std::memcpy(buf, out.data(), copy_len);
            buf[copy_len] = '\0';
        }
        cpu.r[0] = static_cast<uint32_t>(out.size());
    } else if (std::strcmp(name, "printf") == 0 || std::strcmp(name, "puts") == 0) {
        cpu.r[0] = 0;
    } else if (std::strcmp(name, "_ZStlsISt11char_traitsIcEERSt13basic_ostreamIcT_ES5_c") == 0) {
        if (g_ini_out_file && cpu.r[0] == 0x00190600u) {
            std::fputc(static_cast<int>(cpu.r[1] & 0xFFu), g_ini_out_file);
        }
    } else if (std::strcmp(name, "_ZStlsISt11char_traitsIcEERSt13basic_ostreamIcT_ES5_PKc") == 0) {
        if (g_ini_out_file && cpu.r[0] == 0x00190600u && cpu.r[1]) {
            const char* s = reinterpret_cast<const char*>(cpu.mem + (cpu.r[1] & GUEST_MEM_MASK));
            std::fputs(s, g_ini_out_file);
        }
    } else if (std::strcmp(name, "_ZSt4endlIcSt11char_traitsIcEERSt13basic_ostreamIT_T0_ES6_") == 0) {
        if (g_ini_out_file && cpu.r[0] == 0x00190600u) {
            std::fputc('\n', g_ini_out_file);
            std::fflush(g_ini_out_file);
        }
    } else if (std::strcmp(name, "_ZNSo5flushEv") == 0) {
        if (g_ini_out_file && cpu.r[0] == 0x00190600u) {
            std::fflush(g_ini_out_file);
        }
    }

    // 6. Zlib uncompress
    else if (std::strcmp(name, "uncompress") == 0) {
        uint8_t* dst = cpu.mem + (cpu.r[0] & GUEST_MEM_MASK);
        uint32_t dst_len = cpu.mem32(cpu.r[1]);
        const uint8_t* src = cpu.mem + (cpu.r[2] & GUEST_MEM_MASK);
        uint32_t src_len = cpu.r[3];
        int res = mini_zlib::uncompress(dst, &dst_len, src, src_len);
        cpu.write32(cpu.r[1], dst_len);
        cpu.r[0] = static_cast<uint32_t>(res);
    }

    // 7. File & Directory I/O
    else if (std::strcmp(name, "fopen") == 0) {
        ensure_profile_ini_exists();
        const char* gpath = reinterpret_cast<const char*>(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK));
        const char* gmode = reinterpret_cast<const char*>(cpu.mem + (cpu.r[1] & GUEST_MEM_MASK));
        std::string hpath = hle_resolve_path(gpath);
        std::string mode(gmode);
        if (mode.find('b') == std::string::npos) mode.push_back('b');
        FILE* f = std::fopen(hpath.c_str(), mode.c_str());
        uint32_t handle = 0;
        if (f) {
            for (uint32_t i = 1; i < 256; ++i) {
                if (!g_files[i]) { g_files[i] = f; handle = i; break; }
            }
            if (!handle) std::fclose(f);
        }
        cpu.r[0] = handle;
    } else if (std::strcmp(name, "fclose") == 0) {
        uint32_t h = cpu.r[0];
        if (h > 0 && h < 256 && g_files[h]) {
            std::fclose(g_files[h]);
            g_files[h] = nullptr;
        }
        cpu.r[0] = 0;
    } else if (std::strcmp(name, "fread") == 0) {
        void* ptr = cpu.mem + (cpu.r[0] & GUEST_MEM_MASK);
        size_t sz = cpu.r[1], nmemb = cpu.r[2];
        uint32_t h = cpu.r[3];
        if (h > 0 && h < 256 && g_files[h]) {
            cpu.r[0] = static_cast<uint32_t>(std::fread(ptr, sz, nmemb, g_files[h]));
        } else {
            cpu.r[0] = 0;
        }
    } else if (std::strcmp(name, "fwrite") == 0) {
        const void* ptr = cpu.mem + (cpu.r[0] & GUEST_MEM_MASK);
        size_t sz = cpu.r[1], nmemb = cpu.r[2];
        uint32_t h = cpu.r[3];
        if (h > 0 && h < 256 && g_files[h]) {
            cpu.r[0] = static_cast<uint32_t>(std::fwrite(ptr, sz, nmemb, g_files[h]));
            std::fflush(g_files[h]);
        } else {
            cpu.r[0] = 0;
        }
    } else if (std::strcmp(name, "fseek") == 0) {
        uint32_t h = cpu.r[0];
        long off = static_cast<long>(static_cast<int32_t>(cpu.r[1]));
        int whence = static_cast<int>(cpu.r[2]);
        if (h > 0 && h < 256 && g_files[h]) {
            cpu.r[0] = static_cast<uint32_t>(std::fseek(g_files[h], off, whence));
        } else {
            cpu.r[0] = 0xFFFFFFFFu;
        }
    } else if (std::strcmp(name, "feof") == 0) {
        uint32_t h = cpu.r[0];
        if (h > 0 && h < 256 && g_files[h]) {
            cpu.r[0] = static_cast<uint32_t>(std::feof(g_files[h]));
        } else {
            cpu.r[0] = 1u;
        }
    } else if (std::strcmp(name, "stat") == 0) {
        ensure_profile_ini_exists();
        const char* gpath = reinterpret_cast<const char*>(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK));
        uint32_t buf_addr = cpu.r[1];
        std::string hpath = hle_resolve_path(gpath);
        struct _stat st;
        if (_stat(hpath.c_str(), &st) == 0) {
            std::memset(cpu.mem + (buf_addr & GUEST_MEM_MASK), 0, 0x5cu);
            cpu.write32(buf_addr + 0x2cu, static_cast<uint32_t>(st.st_size));
            cpu.write32(buf_addr + 0x40u, static_cast<uint32_t>(st.st_mtime));
            cpu.r[0] = 0u;
        } else {
            cpu.r[0] = 0xFFFFFFFFu;
        }
    } else if (std::strcmp(name, "opendir") == 0) {
        const char* gpath = reinterpret_cast<const char*>(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK));
        std::string hpath = hle_resolve_path(gpath);
        DIR* d = opendir(hpath.c_str());
        uint32_t handle = 0;
        if (d) {
            for (uint32_t i = 1; i < 64; ++i) {
                if (!g_dirs[i]) { g_dirs[i] = d; handle = i; break; }
            }
            if (!handle) closedir(d);
        }
        cpu.r[0] = handle;
    } else if (std::strcmp(name, "readdir") == 0) {
        uint32_t h = cpu.r[0];
        uint32_t res_ptr = 0;
        if (h > 0 && h < 64 && g_dirs[h]) {
            while (struct dirent* e = readdir(g_dirs[h])) {
                if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
                uint32_t dirent_buf = 0x00190300u;
                std::memset(cpu.mem + dirent_buf, 0, 280);
                // TFilenameUtil::FindFilenames reads d_name at dirent_ptr + 0x0b (+11)
                std::strncpy(reinterpret_cast<char*>(cpu.mem + dirent_buf + 0x0bu), e->d_name, 255);
                res_ptr = dirent_buf;
                break;
            }
        }
        cpu.r[0] = res_ptr;
    } else if (std::strcmp(name, "closedir") == 0) {
        uint32_t h = cpu.r[0];
        if (h > 0 && h < 64 && g_dirs[h]) {
            closedir(g_dirs[h]);
            g_dirs[h] = nullptr;
        }
        cpu.r[0] = 0;
    } else if (std::strcmp(name, "mkdir") == 0) {
        const char* gpath = reinterpret_cast<const char*>(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK));
        std::string hpath = hle_resolve_path(gpath);
        _mkdir(hpath.c_str());
        cpu.r[0] = 0;
    } else if (std::strcmp(name, "unlink") == 0 || std::strcmp(name, "remove") == 0) {
        const char* gpath = reinterpret_cast<const char*>(cpu.mem + (cpu.r[0] & GUEST_MEM_MASK));
        std::string hpath = hle_resolve_path(gpath);
        std::remove(hpath.c_str());
        cpu.r[0] = 0;
    }

    // 8. Timing & Sleep
    else if (std::strcmp(name, "_ZNK8LeapFrog4Brio10CKernelMPI21GetElapsedTimeAsMSecsEv") == 0) {
        cpu.r[0] = static_cast<uint32_t>(GetTickCount() - g_start_tick) + g_virtual_ms_offset;
    } else if (std::strcmp(name, "gettimeofday") == 0) {
        uint32_t tv = cpu.r[0];
        if (tv) {
            DWORD ms = (GetTickCount() - g_start_tick) + g_virtual_ms_offset;
            cpu.write32(tv + 0u, ms / 1000u);
            cpu.write32(tv + 4u, (ms % 1000u) * 1000u);
        }
        cpu.r[0] = 0;
    } else if (std::strcmp(name, "_ZNK8LeapFrog4Brio10CKernelMPI9TaskSleepEm") == 0 ||
               std::strcmp(name, "usleep") == 0) {
        cpu.r[0] = 0;
    }

    // 9. Glib::ustring
    else if (std::strcmp(name, "_ZN4Glib7ustringC1Ev") == 0) {
        cpu.write32(cpu.r[0], guest_strdup(cpu, ""));
    } else if (std::strcmp(name, "_ZN4Glib7ustringC1EPKc") == 0) {
        const char* s = cpu.r[1] ? reinterpret_cast<const char*>(cpu.mem + (cpu.r[1] & GUEST_MEM_MASK)) : "";
        cpu.write32(cpu.r[0], guest_strdup(cpu, s));
    } else if (std::strcmp(name, "_ZN4Glib7ustringC1ERKS0_") == 0) {
        uint32_t p = cpu.r[1] ? cpu.mem32(cpu.r[1]) : 0;
        const char* s = p ? reinterpret_cast<const char*>(cpu.mem + (p & GUEST_MEM_MASK)) : "";
        cpu.write32(cpu.r[0], guest_strdup(cpu, s));
    } else if (std::strcmp(name, "_ZN4Glib7ustringD1Ev") == 0) {
        uint32_t p = cpu.mem32(cpu.r[0]);
        if (p) guest_free(cpu, p);
        cpu.write32(cpu.r[0], 0);
    } else if (std::strcmp(name, "_ZN4Glib7ustringaSEPKc") == 0) {
        uint32_t old_p = cpu.mem32(cpu.r[0]);
        if (old_p) guest_free(cpu, old_p);
        const char* s = cpu.r[1] ? reinterpret_cast<const char*>(cpu.mem + (cpu.r[1] & GUEST_MEM_MASK)) : "";
        cpu.write32(cpu.r[0], guest_strdup(cpu, s));
    } else if (std::strcmp(name, "_ZN4Glib7ustringpLEPKc") == 0) {
        uint32_t old_p = cpu.mem32(cpu.r[0]);
        std::string cur = old_p ? reinterpret_cast<const char*>(cpu.mem + (old_p & GUEST_MEM_MASK)) : "";
        const char* rhs = cpu.r[1] ? reinterpret_cast<const char*>(cpu.mem + (cpu.r[1] & GUEST_MEM_MASK)) : "";
        cur += rhs;
        if (old_p) guest_free(cpu, old_p);
        cpu.write32(cpu.r[0], guest_strdup(cpu, cur.c_str()));
    } else if (std::strcmp(name, "_ZNK4Glib7ustring5c_strEv") == 0) {
        uint32_t p = cpu.mem32(cpu.r[0]);
        if (!p) {
            p = guest_strdup(cpu, "");
            cpu.write32(cpu.r[0], p);
        }
        cpu.r[0] = p;
    }

    // 10. CSystemData & CAppManager & CLogFile & LTM::*
    else if (std::strcmp(name, "_ZN11CSystemData8InstanceEv") == 0) {
        cpu.r[0] = 0x00190000u;
    } else if (std::strcmp(name, "_ZN11CSystemData19GetCurrentTitlePathEv") == 0 ||
               std::strcmp(name, "_ZN11CSystemData11GetBasePathEv") == 0) {
        // r0 = sret ustring*
        cpu.write32(cpu.r[0], guest_strdup(cpu, ""));
    } else if (std::strcmp(name, "_ZN11CSystemData22GetDataProfileGamePathE9tPlayerID") == 0) {
        // Must end with trailing slash so Profile.ini and SonicSaveFile.inib land in Saves/
        ensure_profile_ini_exists();
        cpu.write32(cpu.r[0], guest_strdup(cpu, "Saves/"));
    } else if (std::strcmp(name, "_ZN11CSystemData11GetDataPathEv") == 0) {
        cpu.write32(cpu.r[0], guest_strdup(cpu, "Saves"));
    } else if (std::strcmp(name, "_ZN11CAppManager8InstanceEv") == 0) {
        cpu.write32(0x00190100u + 0x0cu, 0x00190200u);
        cpu.r[0] = 0x00190100u;
    } else if (std::strcmp(name, "_ZN11CAppManager6PopAppEv") == 0 ||
               std::strcmp(name, "_ZN11CAppManager7PushAppERKN4Glib7ustringEPv") == 0) {
        cpu.halted = true;
        cpu.r[0] = 0;
    } else if (std::strcmp(name, "_ZN8CLogFile12IsProfileSetEv") == 0) {
        cpu.r[0] = 0;
    } else if (std::strcmp(name, "_ZN3LTM7CSystem18GetCurrentPlayerIDEv") == 0) {
        cpu.r[0] = 1u; // Player 1 (not guest 3, so Exit() preserves Saves/)
    } else if (std::strcmp(name, "_ZN3LTM7CSystem16AreCheatsEnabledEv") == 0) {
        cpu.r[0] = 0u;
    } else if (std::strcmp(name, "_ZNK3LTM7CSystem9GetLocaleEv") == 0) {
        // r0 = sret ustring*
        cpu.write32(cpu.r[0], guest_strdup(cpu, "EnglishLA"));
    } else if (std::strcmp(name, "_ZNK3LTM14CPlayerProfile8GetGradeEv") == 0) {
        cpu.r[0] = 1u;
    } else if (std::strcmp(name, "_ZNK3LTM14CPlayerProfile7GetBitzEv") == 0) {
        if (!g_bitz_loaded) {
            g_bitz_loaded = true;
            FILE* f = std::fopen(hle_resolve_path("Saves/bitz.dat").c_str(), "rb");
            if (f) { std::fread(&g_player_bitz, 4, 1, f); std::fclose(f); }
        }
        cpu.r[0] = g_player_bitz;
    } else if (std::strcmp(name, "_ZN3LTM14CPlayerProfile7SetBitzEm") == 0) {
        g_player_bitz = cpu.r[1];
        cpu.r[0] = 0;
    } else if (std::strcmp(name, "_ZN3LTM14CPlayerProfile4SaveEv") == 0) {
        ensure_profile_ini_exists();
        FILE* f = std::fopen(hle_resolve_path("Saves/bitz.dat").c_str(), "wb");
        if (f) { std::fwrite(&g_player_bitz, 4, 1, f); std::fclose(f); }
        cpu.r[0] = 1u;
    } else if (std::strcmp(name, "_ZN3LTM4CCyo8IsLoadedEv") == 0) {
        auto mods = scan_micromods();
        cpu.r[0] = mods.empty() ? 0u : 1u;
    } else if (std::strcmp(name, "_ZN3LTM4CCyo4sizeEv") == 0) {
        auto mods = scan_micromods();
        cpu.r[0] = static_cast<uint32_t>(mods.size());
    } else if (std::strcmp(name, "_ZN3LTM4CCyo5GetIDEv") == 0 ||
               std::strcmp(name, "_ZN3LTM4CCyo7GetItemEm") == 0 ||
               std::strcmp(name, "_ZN3LTM8CCyoItem9GetStatusEv") == 0) {
        cpu.r[0] = 0u;
    } else if (std::strcmp(name, "_ZN3LTM8CCyoItem8GetValueEv") == 0) {
        cpu.write32(cpu.r[0], guest_strdup(cpu, ""));
    } else if (std::strcmp(name, "_ZN3LTM15CMicroDownloadsC1EN4Glib7ustringE") == 0 ||
               std::strcmp(name, "_ZN3LTM15CMicroDownloadsC2EN4Glib7ustringE") == 0) {
        // Constructor, leave r0 (this)
    } else if (std::strcmp(name, "_ZN3LTM15CMicroDownloads3getE9tPlayerID") == 0) {
        // r0 = sret std::vector* (12 bytes: _M_start, _M_finish, _M_end_of_storage)
        auto mods = scan_micromods();
        uint32_t sret = cpu.r[0];
        if (mods.empty()) {
            cpu.write32(sret + 0u, 0u);
            cpu.write32(sret + 4u, 0u);
            cpu.write32(sret + 8u, 0u);
        } else {
            uint32_t count = static_cast<uint32_t>(mods.size());
            uint32_t vec_mem = guest_malloc(cpu, count * 4u);
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t str_ptr = guest_strdup(cpu, mods[i].c_str());
                cpu.write32(vec_mem + i * 4u, str_ptr);
            }
            cpu.write32(sret + 0u, vec_mem);
            cpu.write32(sret + 4u, vec_mem + count * 4u);
            cpu.write32(sret + 8u, vec_mem + count * 4u);
        }
    } else if (std::strcmp(name, "_ZN11CWordFilter11matchStringEN4Glib7ustringE") == 0) {
        cpu.r[0] = 0u;
    } else if (std::strcmp(name, "_ZNK8LeapFrog4Brio14CButtonMessage14GetButtonStateEv") == 0) {
        // r0 = sret tButtonData2*, r1 = this
        uint32_t state = cpu.mem32(cpu.r[1] + 8u);
        cpu.write32(cpu.r[0] + 0u, state);
        cpu.write32(cpu.r[0] + 4u, 0u);
    } else {
        // All other constructors/destructors (CDebugMPI, CEventMPI, CKernelMPI, CButtonMPI, LogData::*, etc.)
        if (std::strstr(name, "MPIC1") != nullptr && cpu.r[0] >= 0x00100000u && cpu.r[0] < GUEST_MEM_SIZE - 16u) {
            cpu.write32(cpu.r[0], 0x00190400u);
        }
        // Return r0 (for constructors/destructors) or 0 (kNoErr)
        if (std::strstr(name, "RegisterEventListener") != nullptr ||
            std::strstr(name, "UnregisterEventListener") != nullptr) {
            cpu.r[0] = 0u;
        }
    }

    cpu.r[15] = ret_lr & ~3u;
}
