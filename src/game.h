// Which game runs: Forza Horizon 2 (the 24 Nov 2015 exe ANNA was made for) or Forza Horizon 2 Presents Fast &
// Furious (the 27 Jul 2015 exe, platform 2.10.0, API 14). Fast & Furious is a build of the same game, so ANNA's code is
// there too, at other offsets (ff_offsets.inc), and a few of its objects are laid out differently (picked with ff()).
//
// ANNA's offsets stay FH2's in the sources: at(rva) / game<F>(rva) give the running game's place for one, or null
// in Fast & Furious when it isn't known (what needs it stays off). Fields that moved are picked with ff().
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace fh2anna {

extern bool g_ff;   // Fast & Furious runs (set once, before the game's code is used)

// The running game's offset for FH2's `rva`: itself in FH2, Fast & Furious's (0 if not known) there.
uintptr_t rva(uintptr_t fh2);
// g_base + rva(fh2), or null.
uint8_t* at(uintptr_t fh2);
// The game's code at FH2's `rva` is what ANNA expects: FH2's bytes in FH2; in Fast & Furious the same instructions,
// only the addresses in them (rip-relative, branch targets, 64-bit immediates) differing. False if not known.
bool code_as_expected(uintptr_t fh2, const uint8_t* fh2_bytes, std::size_t n);
// Fast & Furious's own bytes there (where its code isn't FH2's with other addresses).
bool code_is(uintptr_t fh2, const uint8_t* ff_bytes, std::size_t n);

// A value for each game: FH2's, or Fast & Furious's.
template <class T> T ff(T fh2, T ff_value) { return g_ff ? ff_value : fh2; }

// The image's size, and where its code (and the data right after it) ends: for "is this the game's code".
uintptr_t image_size();
uintptr_t code_end();

// FH2ANNA.ini: in fh2-mods, or fh2ff-mods in Fast & Furious.
std::wstring ini_path();

} // namespace fh2anna
