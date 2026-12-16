// Autodrive's prompts on the game's own HUD prompt.
//
// The game's press prompts ("Press (Menu) to open the map", Fast & Furious's "Hold (LB) to use nitrous") are a HUD
// component's, HUDPressButtonComponent. Show(component, player, control, type, a, b[, seconds]) (0x7871A0; Fast &
// Furious's also takes how long) makes one when none is up: a view model (the component's +0x1B8) whose
// PressTypeString ("Press"), ButtonTexture (the button the control is on, a picture from a table at 0x34C3430:
// entries of 0x18 bytes, {id, texture, silhouette}) and ButtonString ("to open the map") the prompt shows, set with
// their setters. Hide(component) (0x7801C0) takes it away. The component's update (0x7837B0, its vtable's +0x18)
// runs once a frame with it.
//
// ANNA's prompts are made in that update (after the game's own): Show for the map's control (22, which shows even
// with the map on no button), type 0 (no timer of the game's: ANNA hides it), then the three texts and the picture
// set to ANNA's: its cinematic camera's button (cinematic.cpp) and D-pad down, each for kShowMs of the drive's
// start. Not over a prompt of the game's: one that's up first is left be.
#include "press_prompt.h"

#include "cinematic.h"
#include "drive.h"
#include "lang.h"

#include <atomic>
#include <cstring>
#include <map>

namespace fh2anna {

bool anna_open();          // fh2anna.cpp
DWORD autodrive_since();   // fh2anna.cpp: when autodrive started

namespace {

constexpr uintptr_t RVA_PROMPT_UPDATE    = 0x7837B0;
constexpr uintptr_t RVA_PROMPT_SHOW      = 0x7871A0;
constexpr uintptr_t RVA_PROMPT_HIDE      = 0x7801C0;
constexpr uintptr_t RVA_SET_PRESS_TYPE   = 0x793B40;   // PressTypeString's setter
constexpr uintptr_t RVA_SET_TEXTURE      = 0x7936A0;   // ButtonTexture's
constexpr uintptr_t RVA_SET_SILHOUETTE   = 0x793C20;   // SilhouetteTexture's (the shine's mask)
constexpr uintptr_t RVA_SET_BUTTON_TEXT  = 0x793630;   // ButtonString's
constexpr uintptr_t RVA_PROMPT_TEXTURES  = 0x34C3430;
constexpr uintptr_t RVA_AVUI_STRING      = 0x1663220;  // String* (String* out, const char* latin1, int length)
constexpr int kMapControl                = 22;
constexpr DWORD kShowMs                  = 5000;
constexpr int kDPadDown                  = 27;         // the table's entry

uintptr_t model_offset() { return ff<uintptr_t>(0x1B8, 0x1E8); }

using UpdateFn  = void (*)(void* component, float dt);
using ShowFn    = void (*)(void* component, int player, int control, int type, int a, int b, float seconds);
using HideFn    = void (*)(void* component);
using SetterFn  = void (*)(void* model, void* value);
using StringFn  = void* (*)(void* out, const char* text, int length);

UpdateFn o_update = nullptr;
std::atomic<bool> g_on{false};

enum Prompt { kNone, kCinematic, kAnna };
Prompt g_shown   = kNone;     // ours up now (the update's thread only)
void* g_model    = nullptr;   // its view model
bool g_failed    = false;     // the game's memory wasn't as expected once: no more

// A String of the game's with `text` (UTF-16, any language) in capitals, as the game's own prompts are, made once
// and kept for good: made with as many placeholders (the constructor takes Latin-1), then its characters written
// over them.
void* game_text(std::wstring text) {
    if (!text.empty()) CharUpperBuffW(text.data(), static_cast<DWORD>(text.size()));
    static std::map<std::wstring, uint8_t*> made;
    if (auto it = made.find(text); it != made.end()) return it->second;
    auto* s = new uint8_t[0x80]();
    const std::string placeholder(text.size(), 'x');
    game<StringFn>(RVA_AVUI_STRING)(s, placeholder.c_str(), static_cast<int>(placeholder.size()));
    auto* chars = *reinterpret_cast<wchar_t**>(s + 0x28);
    if (chars && *reinterpret_cast<int*>(s + 0x30) == static_cast<int>(text.size()))
        std::memcpy(chars, text.data(), text.size() * sizeof(wchar_t)), chars[text.size()] = 0;
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(s + 0x10));   // ours: never freed
    made.emplace(text, s);
    return s;
}

std::string trimmed(std::string s) {
    while (!s.empty() && s.back() == ' ') s.pop_back();
    while (!s.empty() && s.front() == ' ') s.erase(0, 1);
    return s;
}

// The table's entry for the cinematic camera's button (cinematic_button_index's order), or -1.
int cinematic_entry() {
    static const int entries[] = {6, 7, 0, 1, 2, 3, 5, 10, 11};   // LB RB A B X Y View L3 R3
    const int i = cinematic_button_index();
    return i >= 0 && i < static_cast<int>(std::size(entries)) ? entries[i] : -1;
}

// Which of ours should be up now.
Prompt wanted() {
    if (!autodriving() || cinematic_on() || anna_open()) return kNone;
    const DWORD t = GetTickCount() - autodrive_since();
    const bool cinematic = cinematic_entry() >= 0;
    if (cinematic && t < kShowMs) return kCinematic;
    if (t < (cinematic ? 2 : 1) * kShowMs) return kAnna;
    return kNone;
}

void* model_of(uint8_t* component) { return *reinterpret_cast<void**>(component + model_offset()); }

// Ours, made in the component (none of the game's up).
bool show(uint8_t* component, Prompt p) {
    const int entry = p == kCinematic ? cinematic_entry() : kDPadDown;
    if (entry < 0) return false;
    game<ShowFn>(RVA_PROMPT_SHOW)(component, 0, kMapControl, 0, 0, 0, kShowMs / 1000.f);
    void* model = model_of(component);
    if (!model) return false;
    const std::string text = tr(p == kCinematic ? "Press {} to activate Cinematic Camera" : "Ask ANNA {} to disable Auto Drive");
    const std::size_t at   = text.find("{}");
    const std::string before = trimmed(text.substr(0, at)), after = at == std::string::npos ? std::string() : trimmed(text.substr(at + 2));
    uint8_t* row = fh2anna::at(RVA_PROMPT_TEXTURES) + entry * 0x18;
    game<SetterFn>(RVA_SET_PRESS_TYPE)(model, game_text(wide(before.c_str())));
    game<SetterFn>(RVA_SET_BUTTON_TEXT)(model, game_text(wide(after.c_str())));
    game<SetterFn>(RVA_SET_SILHOUETTE)(model, *reinterpret_cast<void**>(row + 0x10));
    game<SetterFn>(RVA_SET_TEXTURE)(model, *reinterpret_cast<void**>(row + 8));
    g_model = model;
    return true;
}

void prompts(uint8_t* component) {
    const Prompt want = wanted();
    void* model       = model_of(component);
    if (g_shown != kNone && model != g_model) g_shown = kNone, g_model = nullptr;   // gone (the game took it away)
    if (g_shown == want) return;
    if (g_shown != kNone) {
        game<HideFn>(RVA_PROMPT_HIDE)(component);
        g_shown = kNone, g_model = nullptr;
        model   = model_of(component);
    }
    if (want == kNone || model) return;   // nothing to show, or the game's own is up
    if (show(component, want)) {
        g_shown = want;
        static bool told = false;
        if (!told) told = true, logf("autodrive's prompts show on the game's press prompt");
    }
}

bool prompts_guarded(uint8_t* component) {
    __try {
        prompts(component);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void d_update(void* component, float dt) {
    o_update(component, dt);
    if (!g_on.load() || g_failed || !component) return;
    if (!prompts_guarded(static_cast<uint8_t*>(component))) {
        g_failed = true, g_on = false;
        logf("the game's press prompt wasn't as expected: autodrive's prompts show in ANNA's row");
    }
}

} // namespace

// As expected, or another mod's hook there (a jump: FH2Mouse hooks Show and the picture's setter for its keys).
bool as_expected_or_hooked(uintptr_t fh2, const uint8_t* bytes, std::size_t n) {
    const uint8_t* p = at(fh2);
    return p && (p[0] == 0xE9 || code_as_expected(fh2, bytes, n));
}

bool hook_press_prompt() {
    static const uint8_t update_bytes[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x80, 0xB9, 0xB0, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t show_bytes[]   = {0x44, 0x89, 0x4C, 0x24, 0x20};
    static const uint8_t setter_bytes[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B};
    static const uint8_t string_bytes[] = {0x48, 0x89, 0x4C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30};
    for (uintptr_t r : {RVA_PROMPT_HIDE, RVA_PROMPT_TEXTURES})
        if (!at(r)) return false;
    if (!code_as_expected(RVA_PROMPT_UPDATE, update_bytes, sizeof update_bytes) ||
        !as_expected_or_hooked(RVA_PROMPT_SHOW, show_bytes, sizeof show_bytes) ||
        !code_as_expected(RVA_AVUI_STRING, string_bytes, sizeof string_bytes))
        return false;
    for (uintptr_t r : {RVA_SET_PRESS_TYPE, RVA_SET_TEXTURE, RVA_SET_SILHOUETTE, RVA_SET_BUTTON_TEXT})
        if (!as_expected_or_hooked(r, setter_bytes, sizeof setter_bytes)) return false;
    if (!g_api->hook_function(g_mod, "ANNA: the HUD's press prompt", at(RVA_PROMPT_UPDATE), reinterpret_cast<void*>(&d_update),
                              reinterpret_cast<void**>(&o_update)))
        return false;
    g_api->enable_hooks(g_mod, nullptr);
    g_on = true;
    return true;
}

bool press_prompts_on() { return g_on.load(); }

} // namespace fh2anna
