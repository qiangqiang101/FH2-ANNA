// Which game runs, and where ANNA's offsets are in it (game.h).
#include "game.h"
#include "common.h"

#include <cstring>

extern "C" {
#include "hde/hde64.h"
}

namespace fh2anna {

bool g_ff = false;

namespace {

struct Pair {
    uintptr_t fh2, ff;
};
constexpr Pair kFF[] = {
#include "ff_offsets.inc"
};

} // namespace

uintptr_t rva(uintptr_t fh2) {
    if (!g_ff) return fh2;
    for (const Pair& p : kFF)
        if (p.fh2 == fh2) return p.ff;
    return 0;
}

uint8_t* at(uintptr_t fh2) {
    const uintptr_t r = rva(fh2);
    return r && g_base ? g_base + r : nullptr;
}

bool code_as_expected(uintptr_t fh2, const uint8_t* fh2_bytes, std::size_t n) {
    const uint8_t* actual = at(fh2);
    if (!actual || !fh2_bytes || !n) return false;
    if (!g_ff) return std::memcmp(actual, fh2_bytes, n) == 0;
    // Instruction by instruction (as the platform's game_code_like), each decoded from a copy with room after the n
    // bytes for its longest form: only an address in it may differ.
    uint8_t e[256 + 16]{}, a[256 + 16]{};
    if (n > 256) return false;
    std::memcpy(e, fh2_bytes, n);
    std::memcpy(a, actual, n);
    for (std::size_t i = 0; i < n;) {
        hde64s he{}, ha{};
        const unsigned le = hde64_disasm(e + i, &he), la = hde64_disasm(a + i, &ha);
        if (!le || le != la || (he.flags & F_ERROR) || (ha.flags & F_ERROR)) return std::memcmp(e + i, a + i, n - i) == 0;
        const unsigned imm = (he.flags & F_IMM64) ? 8 : (he.flags & F_IMM32) ? 4 : (he.flags & F_IMM16) ? 2 : (he.flags & F_IMM8) ? 1 : 0;
        unsigned mask_at = 0, mask_n = 0;
        if ((he.flags & F_MODRM) && he.modrm_mod == 0 && he.modrm_rm == 5) {   // [rip+disp32]
            mask_at = le - imm - 4;
            mask_n  = 4;
        } else if (he.flags & F_RELATIVE) {   // call, jmp, jcc
            mask_at = le - imm;
            mask_n  = imm;
        } else if (imm == 8) {   // mov r64, imm64
            mask_at = le - 8;
            mask_n  = 8;
        }
        for (unsigned k = 0; k < le && i + k < n; ++k)
            if ((k < mask_at || k >= mask_at + mask_n) && e[i + k] != a[i + k]) return false;
        i += le;
    }
    return true;
}

bool code_is(uintptr_t fh2, const uint8_t* ff_bytes, std::size_t n) {
    const uint8_t* actual = at(fh2);
    return actual && ff_bytes && n && std::memcmp(actual, ff_bytes, n) == 0;
}

std::wstring ini_path() { return std::wstring(g_api->azimuth_dir) + (g_ff ? L"\\fh2ff-mods" : L"\\fh2-mods") + L"\\FH2ANNA.ini"; }

uintptr_t image_size() { return g_ff ? 0x3A89000 : 0x3A18000; }
uintptr_t code_end() { return g_ff ? 0x1DF3000 : 0x1DCC000; }

} // namespace fh2anna
