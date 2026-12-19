// FH2 ANNA: the ANNA menu Forza Horizon 2 left on its HUD, woken up, with FH3's controls.
//
//   D-pad down (a tap) / C       open ANNA (a hold of D-pad down is still the game's: the telemetry)
//   D-pad up / down,  I / K      move the highlight
//   D-pad right,      L          choose: a list opens, anything else ANNA shows as chosen, closes and does
//   D-pad left,       J          back, or close
// While ANNA is open the d-pad is ANNA's: the game and Extra Options don't see it.
//
// What's known (24 Nov 2015 build):
//  - The driving HUD (A_Hud.xaml) has a HUDAnnaControl, bound to HUDStatusAnna (0x148 bytes).
//  - HUDAnnaComponent's update (0x74D670) keeps HUDStatusAnna at +0xD8. Each frame it compares
//    AnnaDisplayMode (+0x13C, read by 0xAABDF0) with the Options/Map setting and sets it
//    (0xAACCD0) when they differ. 0: hidden, 2: the minimap only, 3: the minimap and ANNA.
//  - HUDStatusAnna+0x130: ObservableCollection<AnnaCommandItem> (OptionsList): its list at
//    +0x50, the count at list+0x30, the items at [[list+0x28]+0x28].
//  - AnnaCommandItem (0x48 bytes): Command, an AVUI String*, at +0x38; IsSelected, a byte, at
//    +0x40 (property 0xAAC210; Command's 0xAABEF0); 0xAA14A0(item, property) raises PropertyChanged.
//  - HUDStatusAnna's own functions, as HUDAnnaComponent uses them (0x755600 / 0x755700):
//    0xA99F60(status) empties the list; 0xA987B0(status, String*&) adds a command and, the first
//    time, raises its ShowFull event (the control wakes, with ANNA's sound); 0xAA77F0(status,
//    String*&) selects the command with that text and raises Selected; 0xAA9BE0(status) raises
//    ShowMinimized (asleep again). The String*& ones release the String they're given (a
//    TRefCountedPtr by value): the caller adds a reference first.
#include "actions.h"
#include "car.h"
#include "drive.h"
#include "cinematic.h"
#include "lang.h"
#include "pause.h"
#include "press_prompt.h"
#include "voice.h"
#include "common.h"
#include "fh2anna.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <string>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace fh2anna {

const FH2ModApi* g_api = nullptr;
FH2Mod* g_mod          = nullptr;
uint8_t* g_base        = nullptr;

bool readable(const void* p, std::size_t n) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!p || VirtualQuery(p, &mbi, sizeof mbi) != sizeof mbi || mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return static_cast<const char*>(p) + n <= static_cast<const char*>(mbi.BaseAddress) + mbi.RegionSize;
}

void logf(const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    g_api->log(g_mod, line);
}

namespace {

constexpr uintptr_t RVA_GET_MODE_CALL = 0x74D7FD;   // HUDAnnaComponent update: call 0xAABDF0(status)
constexpr uintptr_t RVA_SET_MODE_CALL = 0x74D80F;   // ... call 0xAACCD0(status, mode)
constexpr uintptr_t RVA_ITEM_NOTIFY   = 0xAA14A0;   // (item, property)
constexpr uintptr_t RVA_SELECTED_PROP = 0xAAC210;   // AnnaCommandItem::IsSelected's property
constexpr uintptr_t RVA_COMMAND_PROP  = 0xAABEF0;   // AnnaCommandItem::Command's property
constexpr uintptr_t RVA_AVUI_WSTRING  = 0x13FE8E0;  // String** (String** out, const wchar_t*): a new String, its reference ours
constexpr uintptr_t RVA_STATUS_CLEAR  = 0xA99F60;   // (status)
constexpr uintptr_t RVA_STATUS_ADD    = 0xA987B0;   // (status, String*&), releases the String
constexpr uintptr_t RVA_STATUS_SELECT = 0xAA77F0;   // (status, String*&), releases the String
constexpr uintptr_t RVA_STATUS_SLEEP  = 0xAA9BE0;   // (status)
constexpr uintptr_t STATUS_ITEMS      = 0x130;
constexpr uintptr_t ITEM_SELECTED     = 0x40;
constexpr uintptr_t ITEM_COMMAND      = 0x38;
constexpr int kModeMapOnly            = 2;   // Options/Map's "on" on PC
constexpr int kModeAnna               = 3;   // the map and ANNA (asleep until opened)
// Not the game's: while autodrive's cinematic camera is on. The HUD page's XAML (anna_xaml.cpp)
// hides the HUD's controls and shows the letterbox then. The game itself only reads and sets the
// mode in HUDAnnaComponent's update (0x74D7FD, 0x74D80F, both ours).
constexpr int kModeCinematic          = 4;
// Not the game's either: while another mod blocks ANNA (set_blocked). The control's XAML
// (tools/port_anna_xaml.py) shows it as kModeAnna, but with the crossed ANNA icon in the label.
constexpr int kModeBlocked            = 5;
int g_game_mode                       = -1;   // the mode the game last asked for (the HUD's thread); -1 not yet
constexpr DWORD kChosenMs             = 700;   // ANNA shows a choice this long, then closes
constexpr DWORD kIdleMs               = 10000; // and closes by itself after this long untouched

using GetModeFn   = int (*)(uint8_t* status);
using SetModeFn   = void (*)(uint8_t* status, int mode);
using NotifyFn    = void (*)(uint8_t* item, void* prop);
using PropFn      = void* (*)();
using StringFn    = void* (*)(void** out, const wchar_t* text);
using StatusFn    = void (*)(uint8_t* status);
using StatusStrFn = void (*)(uint8_t* status, uint8_t** text);

GetModeFn o_get_mode = nullptr;
SetModeFn o_set_mode = nullptr;

uint8_t* avui_string(const char* text) {   // UTF-8 in (any language's text); ours for good
    void* s = nullptr;
    game<StringFn>(RVA_AVUI_WSTRING)(&s, wide(text).c_str());
    return static_cast<uint8_t*>(s);
}

// Calls a HUDStatusAnna function that takes a String*& and releases it: with a reference for it.
void with_text(uintptr_t rva, uint8_t* status, uint8_t* text) {
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(text + 0x10));
    uint8_t* t = text;
    game<StatusStrFn>(rva)(status, &t);
}

// ---- the menu -------------------------------------------------------------------------------
// Entries are ANNA's own and other mods' (include/fh2anna.h), in the order they were added.
struct Entry {
    std::string key, parent, label;   // parent "": the top list
    FH2AnnaChooseFn on_choose = nullptr;   // null: a list
    FH2AnnaShownFn shown      = nullptr;
    FH2AnnaLabelFn label_now  = nullptr;
    void* user                = nullptr;
    bool stays_open           = false;
    FH2AnnaShownFn enabled    = nullptr;
};
std::mutex g_entries_mu;
std::vector<Entry> g_entries;   // guarded by g_entries_mu; never shrinks

// Greyed-out entries: their item's text is kOff and their label, which the row template draws as
// the label, grey, with a trigger for each such text that FH2 ANNA puts in the control's XAML as
// it's read (disabled_triggers): the labels of the entries that can be greyed out by then.
const char kOff[] = "FH2ANNA_OFF:";
std::mutex g_off_mu;
std::vector<std::string> g_off_labels;   // guarded by g_off_mu

bool can_grey(const std::string& label) {
    std::scoped_lock lk{g_off_mu};
    for (const std::string& l : g_off_labels)
        if (l == label) return true;
    return false;
}


// For the control's XAML (UTF-8: it goes to the game with a BOM, see anna_xaml.cpp).
std::string xml_escaped(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            default: o += c;
        }
    }
    return o;
}

// The AVUI Strings of the labels shown, by text (each made once, kept).
std::vector<std::pair<std::string, uint8_t*>> g_texts;   // the HUD's thread
uint8_t* text_for(const std::string& label) {
    for (auto& [t, s] : g_texts)
        if (t == label) return s;
    g_texts.emplace_back(label, avui_string(label.c_str()));
    return g_texts.back().second;
}

int add_entry(const FH2AnnaEntry* e) {
    if (!e || e->size < sizeof(uint32_t) * 2 || !e->key || !*e->key || !e->label) return 0;
    std::scoped_lock lk{g_entries_mu};
    for (const Entry& o : g_entries)
        if (o.key == e->key) return 0;
    Entry n;
    n.key       = e->key;
    n.parent    = e->parent ? e->parent : "";
    n.label     = e->label;
    n.on_choose = e->on_choose;
    n.shown     = e->shown;
    n.label_now = e->label_now;
    n.user      = e->user;
    n.stays_open = e->size >= offsetof(FH2AnnaEntry, stays_open) + sizeof(int) && e->stays_open;
    n.enabled    = e->size >= offsetof(FH2AnnaEntry, enabled) + sizeof(void*) ? e->enabled : nullptr;
    g_entries.push_back(std::move(n));
    return 1;
}

// The HUD's thread only.
struct Menu {
    bool open       = false;
    std::string list;               // the list showing ("" the top)
    std::vector<Entry> shown;       // its entries, as shown (copies)
    std::vector<std::string> texts; // and their labels (kOff and the label: greyed out)
    std::vector<bool> off;          // greyed out: choosing them does nothing
    std::vector<uint8_t*> items;    // the list's items for them (the list holds them)
    int highlighted = 0;
    bool chosen     = false;        // shown[chosen_at] was chosen: done once ANNA has closed
    Entry chosen_entry;
    DWORD close_at  = 0;
    DWORD touched   = 0;
    bool listening  = false;        // woken by "ANNA": the ring lit, no rows shown (voice.cpp)
    std::string title;              // a list opened from another: the label it was chosen by; "" none
} g_menu;
std::atomic<bool> g_open{false};    // for the input update's thread
// Blocked by other mods (fh2anna.h's set_blocked, version 7): while any one of them blocks ANNA, the HUD shows the
// map with ANNA's label crossed out (kModeBlocked, mode_for), so ANNA's closed and asleep, its d-pad is the game's (read_pad), and voice is ignored.
// Each mod blocks by its own name, so two can't undo each other.
std::mutex g_block_mu;
std::vector<std::string> g_blockers;   // guarded by g_block_mu
std::atomic<bool> g_blocked{false};
uint8_t* g_status = nullptr;        // the HUD's ANNA, for ANNA's own entries
const char* g_awake = nullptr;      // awake while autodrive's on (not open): its row; null otherwise

std::vector<Entry> entries_of(const std::string& parent) {
    std::scoped_lock lk{g_entries_mu};
    std::vector<Entry> out;
    for (const Entry& e : g_entries)
        if (e.parent == parent) out.push_back(e);
    return out;
}

// Whether an entry shows now: its own say, and a list only with something in it.
bool visible(const Entry& e, int depth = 0) {
    if (e.shown && !e.shown(e.user, e.key.c_str())) return false;
    if (e.on_choose) return true;
    if (depth > 8) return false;
    for (const Entry& c : entries_of(e.key))
        if (visible(c, depth + 1)) return true;
    return false;
}

// Whether a shown entry can be chosen: its own say, and a list only when something in it can.
bool enabled_now(const Entry& e, int depth = 0) {
    if (e.on_choose) return !e.enabled || e.enabled(e.user, e.key.c_str());
    if (depth > 8) return true;
    for (const Entry& c : entries_of(e.key))
        if (visible(c, depth + 1) && enabled_now(c, depth + 1)) return true;
    return false;
}

// At most kRows entries show; the list scrolls to keep the highlighted one in them. Above and
// below them, a row that says there's more that way: these texts, which the control's row template
// (tools/port_anna_xaml.py) draws as the pause menu's scroll arrow instead, on a shorter row. When
// the list scrolls both rows are there (kMoreNone, drawn as nothing, at an end with no more), so the
// rows' heights, and the arc their left ends follow, are the same however far it has scrolled.
constexpr int kRows = 6;
const char kMoreUp[]   = "FH2ANNA_MORE_UP";
const char kMoreDown[] = "FH2ANNA_MORE_DOWN";
const char kMoreNone[] = "FH2ANNA_MORE_NONE";
int g_first        = 0;   // the first entry showing (the HUD's thread)

// The list's items, the marker rows' too.
std::vector<uint8_t*> list_items(uint8_t* status) {
    void* collection = *reinterpret_cast<void**>(status + STATUS_ITEMS);
    uint8_t* lst     = collection ? *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(collection) + 0x50) : nullptr;
    const int count  = lst ? *reinterpret_cast<int*>(lst + 0x30) : 0;
    uint8_t** arr    = lst && count > 0 ? *reinterpret_cast<uint8_t***>(*reinterpret_cast<uint8_t**>(lst + 0x28) + 0x28) : nullptr;
    return arr ? std::vector<uint8_t*>(arr, arr + count) : std::vector<uint8_t*>{};
}

// A row's text, changed where it is. The row template's arc triggers (one per list length and
// row, each binding up the tree) run when a row is made: remaking the rows to scroll or relabel
// them took the game from 160 fps to 30 for a while. The item holds a reference to its String;
// ours (text_for's) are never let go, so the old one's reference is simply dropped.
void set_item_text(uint8_t* item, uint8_t* text) {
    auto** slot = reinterpret_cast<uint8_t**>(item + ITEM_COMMAND);
    if (*slot == text) return;
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(text + 0x10));
    uint8_t* old = *slot;
    *slot        = text;
    if (old) InterlockedDecrement(reinterpret_cast<volatile LONG*>(old + 0x10));
    game<NotifyFn>(RVA_ITEM_NOTIFY)(item, game<PropFn>(RVA_COMMAND_PROP)());
}

// ANNA's list: its header, then entries g_first .. g_first + kRows of the list. The header is the
// first item always, which the row template draws as no row at all, its text (the list's title, or
// "" at the top) above the rows: the rows are where they'd be without it, and a list's title, as
// the entry it was chosen by reads now, needs nothing of the XAML's for its text. With as many rows
// as are there already, their texts change in place; otherwise the list is made again.
void fill_window(uint8_t* status) {
    const int n       = static_cast<int>(g_menu.texts.size());
    const bool more   = n > kRows;   // the marker rows, above and below
    std::vector<uint8_t*> want;
    want.push_back(text_for(g_menu.title));   // the header
    if (more) want.push_back(text_for(g_first > 0 ? kMoreUp : kMoreNone));
    for (int i = g_first; i < n && i < g_first + kRows; ++i) want.push_back(text_for(g_menu.texts[i]));
    if (more) want.push_back(text_for(g_first + kRows < n ? kMoreDown : kMoreNone));
    std::vector<uint8_t*> rows = list_items(status);
    if (!rows.empty() && rows.size() == want.size()) {
        for (std::size_t i = 0; i < rows.size(); ++i) set_item_text(rows[i], want[i]);
    } else {
        game<StatusFn>(RVA_STATUS_CLEAR)(status);
        for (uint8_t* t : want) with_text(RVA_STATUS_ADD, status, t);
        rows = list_items(status);
    }
    // The header's IsSelected (never highlighted otherwise) says the "more" row under it shows
    // nothing (scrolling, at the top): the row template draws the title over that row then.
    if (!rows.empty()) {
        const uint8_t empty_above = more && g_first == 0;
        if (rows[0][ITEM_SELECTED] != empty_above) {
            rows[0][ITEM_SELECTED] = empty_above;
            game<NotifyFn>(RVA_ITEM_NOTIFY)(rows[0], game<PropFn>(RVA_SELECTED_PROP)());
        }
    }
    const std::size_t above = 1 + (more ? 1 : 0), below = more ? 1 : 0;   // the entries' rows
    g_menu.items.assign(rows.size() >= above + below ? rows.begin() + above : rows.end(), rows.size() >= above + below ? rows.end() - below : rows.end());
}

// `index` in the whole list.
void highlight(int index) {
    g_menu.highlighted = index;
    const int first    = index < g_first ? index : index >= g_first + kRows ? index - kRows + 1 : g_first;
    if (first != g_first && g_status) g_first = first, fill_window(g_status);
    void* prop = game<PropFn>(RVA_SELECTED_PROP)();
    for (int i = 0; i < static_cast<int>(g_menu.items.size()); ++i) {
        g_menu.items[i][ITEM_SELECTED] = i == index - g_first;
        game<NotifyFn>(RVA_ITEM_NOTIFY)(g_menu.items[i], prop);
    }
}

// The next entry that isn't greyed out from `from`, `step` (1 down, -1 up) at a time, round the
// list; `from` itself if every other one is (with step 0: `from` unless it's greyed out).
int next_enabled(int from, int step) {
    const int n = static_cast<int>(g_menu.off.size());
    if (!n) return 0;
    if (!step) {
        if (from < n && !g_menu.off[from]) return from;
        step = 1;
    }
    for (int k = 1; k <= n; ++k) {
        const int i = ((from + step * k) % n + n) % n;
        if (!g_menu.off[i]) return i;
    }
    return from < n ? from : 0;
}

void show_list(uint8_t* status, const std::string& list) {
    g_menu.listening = false;
    g_menu.list      = list;
    g_menu.title.clear();
    if (!list.empty()) {   // opened from another list: the label it was chosen by, as it reads now
        Entry chosen_by;
        {
            std::scoped_lock lk{g_entries_mu};
            for (const Entry& e : g_entries)
                if (e.key == list) chosen_by = e;
        }
        const char* now = chosen_by.label_now ? chosen_by.label_now(chosen_by.user, chosen_by.key.c_str()) : nullptr;
        g_menu.title    = tr(now && *now ? now : chosen_by.label.c_str());   // a mod's own translation, or ANNA's
    }
    g_menu.shown.clear();
    g_menu.texts.clear();
    g_menu.off.clear();
    for (const Entry& e : entries_of(list)) {
        if (!visible(e)) continue;
        const bool off = !enabled_now(e) && can_grey(e.label);
        const char* now = e.label_now ? e.label_now(e.user, e.key.c_str()) : nullptr;
        g_menu.shown.push_back(e);
        g_menu.texts.push_back(off ? kOff + e.label : tr(now && *now ? now : e.label.c_str()));   // greyed: its trigger shows it translated
        g_menu.off.push_back(off);
    }
    g_status = status;
    g_first  = 0;
    fill_window(status);
    highlight(next_enabled(0, 0));   // the first that can be chosen
}

// "ANNA" heard: ANNA wakes (its ring, its sound) with one row the row template draws as nothing,
// listening for what's said next; the pad shows the list.
const char kListening[] = "FH2ANNA_LISTENING";
void listen_menu(uint8_t* status) {
    g_menu.open      = true;
    g_menu.chosen    = false;
    g_menu.close_at  = 0;
    g_menu.touched   = GetTickCount();
    g_open           = true;
    g_menu.listening = true;
    g_awake          = nullptr;
    g_menu.list.clear();
    g_menu.title.clear();
    g_menu.shown.clear();
    g_menu.off.clear();
    g_menu.texts = {kListening};
    g_status     = status;
    g_first      = 0;
    fill_window(status);
}

void open_menu(uint8_t* status) {
    g_menu.open     = true;
    g_menu.chosen   = false;
    g_menu.close_at = 0;
    g_menu.touched  = GetTickCount();
    g_open          = true;
    g_awake         = nullptr;
    show_list(status, "");
}

bool run_guarded(FH2AnnaChooseFn fn, void* user, const char* key) {
    __try {
        fn(user, key);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ---- ANNA driving ---------------------------------------------------------------------------
// While autodrive is on, ANNA stays awake (its ring lit, as FH3's), not open: the pad is the
// game's, and D-pad down opens the list as ever. Its one row is drawn as nothing, or, for the
// first seconds, as a prompt at the bottom of the screen (tools/port_anna_xaml.py): LB for the
// cinematic camera (its button: cinematic.cpp), then D-pad down for ANNA, to turn autodrive off.
const char kAwake[]          = "FH2ANNA_AWAKE";
const char kHintCinematic[]  = "FH2ANNA_HINT_CINEMATIC";
const char kHintAnna[]       = "FH2ANNA_HINT_ANNA";
constexpr DWORD kHintMs      = 5000;   // each prompt shows this long
DWORD g_driving_since        = 0;

bool anna_shown(int mode) { return mode == kModeAnna || mode == kModeCinematic; }
bool awake_wanted(uint8_t* status) { return autodriving() && anna_shown(o_get_mode(status)); }

// The game's mode as FH2's: Fast & Furious's HUD (its HUDAnnaComponent update, 0x785FD0 there) has no ANNA mode and
// sets Options/Map's value as it is, 1 for the map on, where FH2 sets 2 (kModeMapOnly) for that.
int fh2_mode(int game) { return g_ff && game == 1 ? kModeMapOnly : game; }

// The mode for what the game asked for: ANNA with the map; the cinematic camera's while it's on.
int mode_for(int game) {
    if (cinematic_on()) return kModeCinematic;
    if (game != kModeMapOnly) return game;
    return g_blocked.load() ? kModeBlocked : kModeAnna;   // blocked by another mod: the label crossed, no ANNA
}

// The cinematic camera's prompt, one for each button (cinematic_button_index's order): the XAML
// shows that button's picture for it (tools/port_anna_xaml.py), so a change on the Mods page shows
// straight away.
const char* const kHintCinematics[] = {kHintCinematic, "FH2ANNA_HINT_CINEMATIC_RB", "FH2ANNA_HINT_CINEMATIC_A",
                                       "FH2ANNA_HINT_CINEMATIC_B", "FH2ANNA_HINT_CINEMATIC_X", "FH2ANNA_HINT_CINEMATIC_Y",
                                       "FH2ANNA_HINT_CINEMATIC_View", "FH2ANNA_HINT_CINEMATIC_L3", "FH2ANNA_HINT_CINEMATIC_R3"};

const char* awake_row() {
    if (press_prompts_on()) return kAwake;   // they show on the game's own prompt (press_prompt.cpp)
    const DWORD t = GetTickCount() - g_driving_since;
    const int button = cinematic_button_index();
    if (button < 0 || button >= static_cast<int>(std::size(kHintCinematics))) return t < kHintMs ? kHintAnna : kAwake;   // no cinematic camera
    return t < kHintMs ? kHintCinematics[button] : t < 2 * kHintMs ? kHintAnna : kAwake;
}

// Awake, with `row`: from asleep it wakes (ShowFull: its sound, its ring); from open, or another
// row, the row's text changes where it is.
void show_awake(uint8_t* status, const char* row) {
    g_menu.list.clear();
    g_menu.title.clear();
    g_menu.shown.clear();
    g_menu.off.clear();
    g_menu.texts = {row};
    g_first      = 0;
    fill_window(status);
    void* prop = game<PropFn>(RVA_SELECTED_PROP)();
    for (uint8_t* item : g_menu.items)   // a row that was highlighted, kept
        if (item[ITEM_SELECTED]) item[ITEM_SELECTED] = 0, game<NotifyFn>(RVA_ITEM_NOTIFY)(item, prop);
    g_menu.items.clear();
    g_awake = row;
}

void sleep_anna(uint8_t* status) {
    game<StatusFn>(RVA_STATUS_SLEEP)(status);
    game<StatusFn>(RVA_STATUS_CLEAR)(status);
    g_awake = nullptr;
}

// Each HUD update while ANNA isn't open: awake while it drives, the prompt as it is by now.
void awake_tick(uint8_t* status) {
    if (!awake_wanted(status)) {
        if (g_awake) sleep_anna(status);
        return;
    }
    const char* row = awake_row();
    if (row != g_awake) show_awake(status, row);
}

void close_menu(uint8_t* status) {
    g_menu.listening = false;
    g_menu.items.clear();   // before the list lets them go
    g_menu.shown.clear();
    if (awake_wanted(status)) show_awake(status, awake_row());   // back to driving: still awake
    else sleep_anna(status);
    g_menu.open     = false;
    g_menu.close_at = 0;
    g_open          = false;
    if (g_menu.chosen) {
        g_menu.chosen  = false;
        const Entry& e = g_menu.chosen_entry;
        logf("chose %s", e.key.c_str());
        if (!run_guarded(e.on_choose, e.user, e.key.c_str())) logf("%s crashed", e.key.c_str());
    }
}

void choose(uint8_t* status) {
    if (g_menu.highlighted >= static_cast<int>(g_menu.shown.size())) return;
    const Entry& e = g_menu.shown[g_menu.highlighted];
    if (g_menu.off[g_menu.highlighted]) return;   // greyed out
    if (!e.on_choose) {   // a list
        const std::string key = e.key;
        show_list(status, key);
        return;
    }
    with_text(RVA_STATUS_SELECT, status, text_for(g_menu.texts[g_menu.highlighted]));   // ANNA shows it chosen
    if (e.stays_open) {   // done now, and the list again, its labels as they are now, on the same entry
        const Entry chosen    = e;
        const int at          = g_menu.highlighted;
        logf("chose %s", chosen.key.c_str());
        if (!run_guarded(chosen.on_choose, chosen.user, chosen.key.c_str())) logf("%s crashed", chosen.key.c_str());
        show_list(status, g_menu.list);
        if (at < static_cast<int>(g_menu.shown.size())) highlight(next_enabled(at, 0));   // or the next that can be
        return;
    }
    g_menu.chosen       = true;
    g_menu.chosen_entry = e;
    g_menu.close_at     = GetTickCount() + kChosenMs;
}

void back(uint8_t* status) {
    if (g_menu.list.empty()) {
        close_menu(status);
        return;
    }
    const std::string was = g_menu.list;
    std::string parent;
    {
        std::scoped_lock lk{g_entries_mu};
        for (const Entry& e : g_entries)
            if (e.key == was) parent = e.parent;
    }
    show_list(status, parent);
    for (int i = 0; i < static_cast<int>(g_menu.shown.size()); ++i)   // back on the list it came from
        if (g_menu.shown[i].key == was) highlight(next_enabled(i, 0));
}

// ---- ANNA's own entries ---------------------------------------------------------------------
const char* const kPartKeys[]   = {"car.doors.roof", "car.doors.hood", "car.doors.trunk", "car.doors.lf",
                                   "car.doors.rf", "car.doors.lr", "car.doors.rr", "car.doors.storage",
                                   "car.doors.storagem", "car.doors.popup", "car.doors.popupl", "car.doors.popupr",
                                   "car.doors.spoiler"};
const char* const kPartLabels[] = {"Roof", "Hood", "Trunk", "Front Left Door", "Front Right Door", "Rear Left Door",
                                   "Rear Right Door", "Storage", "Second Storage", "Pop-up Headlights", "Left Pop-up Headlight",
                                   "Right Pop-up Headlight", "Spoiler"};
constexpr int kParts            = static_cast<int>(Part::Count);
constexpr int kDoorParts        = static_cast<int>(Part::PopupLights);   // Open All / Close All: not the lights

int part_index(const char* key) {
    for (int i = 0; i < kParts; ++i)
        if (!std::strcmp(key, kPartKeys[i])) return i;
    return -1;
}

// "Hide hood and trunk" (the Mods page, FH2ANNA.ini): for cars whose trunk is invisible or whose
// hood has no engine under it, the Doors list (and Open All) leaves them alone.
std::atomic<bool> g_hide_hood_trunk{false};

// A part the Doors list offers on this car.
bool offered(void* car, int i) {
    const Part p = static_cast<Part>(i);
    if (g_hide_hood_trunk.load() && (p == Part::Hood || p == Part::Trunk)) return false;
    return part_supported(car, p);
}

int car_shown(void*, const char*) { return player_car() != nullptr; }
int part_shown(void*, const char* key) {
    const int i = part_index(key);
    return i >= 0 && offered(player_car(), i);
}
int all_shown(void*, const char*) {
    void* car = player_car();
    int n     = 0;
    for (int i = 0; i < kDoorParts; ++i) n += offered(car, i);
    return n >= 2;
}
bool any_open(void* car) {
    for (int i = 0; i < kDoorParts; ++i)
        if (offered(car, i) && part_open(car, static_cast<Part>(i))) return true;
    return false;
}

std::string g_label;   // label_now's text, until it's copied
const char* part_label(void*, const char* key) {
    const int i = part_index(key);
    g_label     = std::string(part_open(player_car(), static_cast<Part>(i)) ? "Close " : "Open ") + kPartLabels[i];
    return g_label.c_str();
}
const char* all_label(void*, const char*) { return any_open(player_car()) ? "Close All" : "Open All"; }
const char* headlights_label(void*, const char*) { return headlights_on(player_car()) ? "Headlights Off" : "Headlights On"; }
const char* const kSignalNames[] = {"", "Hazard Lights", "Left Indicator", "Right Indicator"};
const char* signal_label(void* user, const char*) {
    const int s = static_cast<int>(reinterpret_cast<uintptr_t>(user));
    g_label     = std::string(kSignalNames[s]) + (static_cast<int>(signal_on()) == s ? " Off" : " On");
    return g_label.c_str();
}
void choose_signal(void* user, const char*) { set_signal(static_cast<Signal>(reinterpret_cast<uintptr_t>(user))); }
int autodrive_enabled(void*, const char*) { return autodrive_possible(); }
const char* autodrive_label(void*, const char*) { return autodriving() ? "Disable Auto Drive" : "Enable Auto Drive"; }
void choose_autodrive(void*, const char*) { toggle_autodrive(); }

void choose_part(void*, const char* key) {
    void* car = player_car();
    if (!car) return;
    const Part p = static_cast<Part>(part_index(key));
    set_part(car, p, !part_open(car, p));
}
void choose_all(void*, const char*) {
    void* car = player_car();
    if (!car) return;
    const bool open = !any_open(car);
    for (int i = 0; i < kDoorParts; ++i)
        if (offered(car, i)) set_part(car, static_cast<Part>(i), open);
}
void choose_headlights(void*, const char*) {
    void* car = player_car();
    if (car) set_headlights(car, !headlights_on(car));
}
void choose_route(void* user, const char*) {
    if (in_free_roam()) set_route(static_cast<Route>(reinterpret_cast<uintptr_t>(user)));
}
// Not in a race or an event: it'd set the GPS there, and autodrive would drive it.
int route_enabled(void*, const char*) { return in_free_roam(); }
// The pause menu's tiles (pause.cpp): shown once the pause flow's been seen waiting for Start.
int pause_shown(void*, const char*) { return pause_available(); }
void choose_tile(void* user, const char*) { press_pause_tile(static_cast<PauseTile>(reinterpret_cast<uintptr_t>(user))); }
void choose_session(void* user, const char*) { start_matchmaking(static_cast<Session>(reinterpret_cast<uintptr_t>(user))); }

// "Start Matchmaking for" in ANNA (on unless the Mods page says off).
std::atomic<bool> g_matchmaking{true};
// Voice commands (voice.cpp; off unless the Mods page says on).
std::atomic<bool> g_voice{false};
std::atomic<bool> g_ready{false};   // ANNA works (its hooks are in)
int matchmaking_shown(void*, const char*) { return g_matchmaking.load() && pause_available(); }

std::wstring g_ini;   // fh2-mods\FH2ANNA.ini (fh2ff-mods in Fast & Furious)

void hood_trunk_changed(void*, const char*, int value) {
    g_hide_hood_trunk = value != 0;
    WritePrivateProfileStringW(L"Doors", L"HideHoodTrunk", value ? L"1" : L"0", g_ini.c_str());
}

// "Close doors when moving" (on unless the Mods page says off): see close_doors_if_moving.
std::atomic<bool> g_close_moving{true};

void close_moving_changed(void*, const char*, int value) {
    g_close_moving = value != 0;
    WritePrivateProfileStringW(L"Doors", L"CloseWhenMoving", value ? L"1" : L"0", g_ini.c_str());
}

void hood_trunk_setting() {
    g_ini             = ini_path();
    g_hide_hood_trunk = GetPrivateProfileIntW(L"Doors", L"HideHoodTrunk", 0, g_ini.c_str()) != 0;
    if (g_api->api_version < 4) return;
    FH2Setting s{};
    s.size        = sizeof s;
    s.key         = "HideHoodTrunk";
    s.label       = tr("Hide hood and trunk in ANNA");
    s.description = tr("Car > Doors leaves out the hood and the trunk, and Open All leaves them shut: for cars with an invisible trunk or a fake engine under the hood.");
    s.value       = g_hide_hood_trunk.load() ? 1 : 0;
    s.on_change   = hood_trunk_changed;
    g_api->add_setting(g_mod, &s);
    g_close_moving = GetPrivateProfileIntW(L"Doors", L"CloseWhenMoving", 1, g_ini.c_str()) != 0;
    FH2Setting m{};
    m.size        = sizeof m;
    m.key         = "CloseWhenMoving";
    m.label       = tr("Close doors when moving");
    m.description = tr("The doors, hood, trunk and storage ANNA opened shut by themselves once the car drives off. The roof stays as it is.");
    m.value       = g_close_moving.load() ? 1 : 0;
    m.on_change   = close_moving_changed;
    g_api->add_setting(g_mod, &m);
    g_matchmaking = GetPrivateProfileIntW(L"Online", L"Matchmaking", 1, g_ini.c_str()) != 0;
    FH2Setting o{};
    o.size        = sizeof o;
    o.key         = "Matchmaking";
    o.label       = tr("Start Matchmaking in ANNA");
    o.description = tr("ANNA's \"Start Matchmaking for\" list: Online Road Trip, Online Freeroam, and their private sessions, started without the pause menu.");
    o.value       = g_matchmaking.load() ? 1 : 0;
    o.on_change   = [](void*, const char*, int value) {
        g_matchmaking = value != 0;
        WritePrivateProfileStringW(L"Online", L"Matchmaking", value ? L"1" : L"0", g_ini.c_str());
    };
    g_api->add_setting(g_mod, &o);
    g_voice = GetPrivateProfileIntW(L"Voice", L"Enabled", 0, g_ini.c_str()) != 0;
    FH2Setting v{};
    v.size        = sizeof v;
    v.key         = "VoiceCommands";
    v.label       = tr("Voice commands");
    v.description = tr("Say \"ANNA\" and a command from ANNA's menu as it reads now (\"ANNA, Enable Auto Drive\"), and it's done. Uses Windows' speech recognition and the default microphone; a headset works best.");
    v.value       = g_voice.load() ? 1 : 0;
    v.on_change   = [](void*, const char*, int value) {
        g_voice = value != 0;
        WritePrivateProfileStringW(L"Voice", L"Enabled", value ? L"1" : L"0", g_ini.c_str());
        if (g_ready.load()) voice_enable(value != 0);
    };
    g_api->add_setting(g_mod, &v);
}

void add_own_entries() {
    auto add = [](const char* key, const char* parent, const char* label, FH2AnnaChooseFn choose = nullptr,
                  FH2AnnaShownFn shown = nullptr, FH2AnnaLabelFn now = nullptr, void* user = nullptr, FH2AnnaShownFn enabled = nullptr) {
        FH2AnnaEntry e{};
        e.size = sizeof e;
        e.key = key, e.parent = parent, e.label = label, e.on_choose = choose, e.shown = shown, e.label_now = now, e.user = user;
        e.enabled = enabled;
        e.stays_open = parent && (!std::strcmp(parent, "car.doors") || !std::strcmp(parent, "car.lights"));   // they flip back and forth
        add_entry(&e);
    };
    add("car", nullptr, "Car", nullptr, car_shown);
    // without a route (none set on the GPS) it shows greyed out
    add("car.autodrive", "car", "Enable Auto Drive", choose_autodrive, car_shown, autodrive_label, nullptr, autodrive_enabled);
    add("car.lights", "car", "Lights");
    add("car.lights.head", "car.lights", "Headlights On", choose_headlights, car_shown, headlights_label);
    add("car.lights.hazards", "car.lights", "Hazard Lights On", choose_signal, car_shown, signal_label, reinterpret_cast<void*>(Signal::Hazards));
    add("car.lights.left", "car.lights", "Left Indicator On", choose_signal, car_shown, signal_label, reinterpret_cast<void*>(Signal::Left));
    add("car.lights.right", "car.lights", "Right Indicator On", choose_signal, car_shown, signal_label, reinterpret_cast<void*>(Signal::Right));
    add("car.doors", "car", "Doors");
    add("car.doors.all", "car.doors", "Open All", choose_all, all_shown, all_label);
    for (int i = 0; i < kParts; ++i) add(kPartKeys[i], "car.doors", kPartLabels[i], choose_part, part_shown, part_label);
    add("car.tune", "car", "Tune Car", choose_tile, pause_shown, nullptr, reinterpret_cast<void*>(PauseTile::TuneCar));
    add("route", nullptr, "Set Route To Nearest");
    add("route.race", "route", "Race", choose_route, nullptr, nullptr, reinterpret_cast<void*>(Route::Race), route_enabled);
    add("route.bucketlist", "route", "Bucket List", choose_route, nullptr, nullptr, reinterpret_cast<void*>(Route::BucketList), route_enabled);
    // Fast & Furious has no festivals: its nearest garage instead
    if (g_ff) add("route.garage", "route", "Garage", choose_route, nullptr, nullptr, reinterpret_cast<void*>(Route::Garage), route_enabled);
    else add("route.festival", "route", "Festival", choose_route, nullptr, nullptr, reinterpret_cast<void*>(Route::Festival), route_enabled);
    add("route.barnfind", "route", "Barn Find", choose_route, nullptr, nullptr, reinterpret_cast<void*>(Route::BarnFind), route_enabled);
    add("route.bonusboard", "route", "Bonus Board", choose_route, nullptr, nullptr, reinterpret_cast<void*>(Route::BonusBoard), route_enabled);
    add("online", nullptr, "Start Matchmaking for", nullptr, matchmaking_shown);
    add("online.roadtrip", "online", "Online Road Trip", choose_session, nullptr, nullptr, reinterpret_cast<void*>(Session::RoadTrip));
    add("online.freeroam", "online", "Online Freeroam", choose_session, nullptr, nullptr, reinterpret_cast<void*>(Session::FreeRoam));
    add("online.private.roadtrip", "online", "Private Online Road Trip", choose_session, nullptr, nullptr,
        reinterpret_cast<void*>(Session::PrivateRoadTrip));
    add("online.private.freeroam", "online", "Private Online Freeroam", choose_session, nullptr, nullptr,
        reinterpret_cast<void*>(Session::PrivateFreeRoam));
}

// ---- input ----------------------------------------------------------------------------------
// The game's input update (0x1075490, once a frame from the main loop) reads each player's pad
// into its input; the current player's is the inputs' (0x365D7C8) +0xAB28. In an input: this
// frame's state at +0x70 and the last frame's at +0x128 (what was just pressed is what's down
// now and wasn't then); in each, the buttons at +0x8 (XInput's bits, and the game's own for the
// d-pad, as FH2 Mouse & Keyboard found them), the d-pad as a direction at +0x10 ({dir: 8 none,
// angle, length, x, y}) and XInput's wButtons as read at +0x50 (what Extra Options reads).
constexpr uintptr_t RVA_INPUT_UPDATE = 0x1075490;
constexpr uintptr_t RVA_INPUTS       = 0x365D7C8;
// The current player's input: +0xAB28 in FH2, +0xB8A8 in Fast & Furious (each player's input is bigger there).
uintptr_t inputs_current() { return ff<uintptr_t>(0xAB28, 0xB8A8); }
constexpr uintptr_t INPUT_STATE      = 0x70;
constexpr uintptr_t INPUT_LAST_STATE = 0x128;
constexpr uintptr_t STATE_BUTTONS    = 0x8;
constexpr uintptr_t STATE_DPAD       = 0x10;
constexpr uintptr_t STATE_XINPUT     = 0x50;
constexpr uint16_t kPadUp = 0x1, kPadDown = 0x2, kPadLeft = 0x4, kPadRight = 0x8, kDpad = 0xF;
constexpr uint16_t kOpenPad = kPadDown;   // ANNA's button, as FH3's
constexpr DWORD kTapMs = 250;   // a longer hold is the game's (D-pad down's telemetry wants a hold)
// While ANNA is open, up or down held moves on by itself: after this long, then every so often.
constexpr DWORD kRepeatAfterMs = 400, kRepeatEveryMs = 110;

// The game's own bits for each d-pad direction, with XInput's.
uint64_t game_bits(uint16_t dpad) {
    uint64_t b = dpad;
    if (dpad & (kPadUp | kPadDown)) b |= 0x140000000ull;
    if (dpad & (kPadLeft | kPadRight)) b |= 0xC0000000ull;
    return b;
}

using InputUpdateFn = uintptr_t (*)(void* inputs, float dt);
InputUpdateFn o_input_update = nullptr;

// What the input asks the menu to do, for the HUD's update to do it.
enum : uint32_t { kAskOpen = 1, kAskBack = 2, kAskUp = 4, kAskDown = 8, kAskChoose = 16, kAskToggle = 32, kAskClose = 64 };
std::atomic<uint32_t> g_ask{0};

// Takes d-pad directions from the game, and from what reads the pad's buttons (Extra Options).
void hide(uint8_t* input, uint16_t dpad) {
    for (uintptr_t state : {INPUT_STATE, INPUT_LAST_STATE}) {
        uint8_t* s = input + state;
        *reinterpret_cast<uint64_t*>(s + STATE_BUTTONS) &= ~game_bits(dpad);
        *reinterpret_cast<uint16_t*>(s + STATE_XINPUT) &= static_cast<uint16_t>(~dpad);
        int* dir = reinterpret_cast<int*>(s + STATE_DPAD);
        // the d-pad's direction too (0 up, 2 left, 4 down, 6 right) when it's the one taken
        const int taken = dpad == kPadUp ? 0 : dpad == kPadLeft ? 2 : dpad == kPadDown ? 4 : dpad == kPadRight ? 6 : -1;
        if (dpad == kDpad || *dir == taken) {
            float* f = reinterpret_cast<float*>(dir + 1);
            *dir = 8, f[0] = f[1] = f[2] = f[3] = 0;
        }
    }
}

// The game is taking driving input (not a menu, the map or a pause): the front of the input's
// context queue (a std::deque at +0x38: {proxy, blocks, capacity, start, count}, two 8-byte
// entries a block) has bit 1 in its permissions (+4), as Extra Options reads it.
bool driving_input(uint8_t* input) {
    struct {
        void* proxy;
        uint8_t** blocks;
        std::size_t capacity, start, count;
    } q;
    std::memcpy(&q, input + 0x38, sizeof q);
    if (!q.count || !q.blocks || !q.capacity || q.capacity > 4096 || (q.capacity & (q.capacity - 1))) return false;
    uint8_t* block = q.blocks[(q.start / 2) & (q.capacity - 1)];
    return block && (*reinterpret_cast<uint32_t*>(block + (q.start % 2) * 8 + 4) & 1);
}

std::atomic<bool> g_driving_input{false};   // as last read (the input update's thread)
std::atomic<bool> g_cinematic_held{false};  // ditto

// The game keeps its driving input on behind some screens (the race's start screen, with the car on the grid),
// where d-pad down is the screen's, not ANNA's. So the pad is ANNA's only while the driving HUD has the focus too:
// what has it (Keyboard::FocusedElement, 0x1519FD0) is noted each HUD update, on the UI thread. Without a HUD
// update lately (a full-screen menu), it isn't driving either.
constexpr uintptr_t RVA_FOCUSED_ELEMENT = 0x1519FD0;
std::atomic<bool> g_hud_focused{true};
std::atomic<DWORD> g_hud_seen{0};

// The focused element is the HUD's window (or the telemetry, shown while driving); true if that can't be told.
bool hud_has_focus() {
    static const uint8_t expect[] = {0x48, 0x83, 0xEC, 0x28, 0xE8, 0x37, 0x8E, 0xFB, 0xFF, 0x48, 0x8B, 0x88};
    static const bool ok          = code_as_expected(RVA_FOCUSED_ELEMENT, expect, sizeof expect);
    if (!ok) return true;
    void** iface = game<void** (*)()>(RVA_FOCUSED_ELEMENT)();
    if (!iface) return true;
    auto* obj = reinterpret_cast<uint8_t* (*)(void*)>((*reinterpret_cast<void***>(iface))[0])(iface);
    if (!obj) return true;
    auto* vt  = *reinterpret_cast<uint8_t**>(obj);
    auto* col = *reinterpret_cast<uint8_t**>(vt - 8);   // the RTTI complete object locator
    if (col < g_base || col >= g_base + image_size()) return true;
    const char* name = reinterpret_cast<const char*>(g_base + *reinterpret_cast<uint32_t*>(col + 12) + 0x10);
    return !std::strcmp(name, ".?AVUIWindow@@") || !std::strcmp(name, ".?AVTelemetry@@");
}

void note_hud_focus() {
    bool focused = true;
    __try {
        focused = hud_has_focus();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_hud_focused = focused;
    g_hud_seen    = GetTickCount();
}

// Driving for the pad: the game's driving input on, and the HUD up and focused (not a menu over the car).
bool pad_is_annas(bool driving) { return driving && g_hud_focused.load() && GetTickCount() - g_hud_seen.load() < 500; }

void read_pad(uint8_t* input) {
    static uint16_t last     = 0;
    static DWORD up_at       = 0;   // ANNA's button went down (closed): hidden till it's a hold
    uint16_t now = (*reinterpret_cast<uint16_t*>(input + INPUT_STATE + STATE_XINPUT) |
                    *reinterpret_cast<uint16_t*>(input + INPUT_STATE + STATE_BUTTONS)) & kDpad;
    const uint16_t press   = now & ~last;
    const uint16_t release = last & ~now;
    last = now;
    // A d-pad button still held when ANNA closed (D-pad left, say) stays ANNA's till it's let go:
    // else the game takes it as a press then (the radio's station).
    static bool was_open   = false;
    static uint16_t keep   = 0;
    if (was_open && !g_open.load()) keep |= now;
    was_open = g_open.load();
    keep &= now;
    if (keep) hide(input, keep);
    g_driving_input = driving_input(input);
    // The cinematic camera's button, while ANNA drives: autodrive's (cinematic_held), not the game's,
    // which has a use for most (Y rewinds, RB changes the camera). Its own menus keep theirs.
    const uint16_t cinematic = cinematic_button();
    g_cinematic_held = cinematic && (*reinterpret_cast<uint16_t*>(input + INPUT_STATE + STATE_XINPUT) & cinematic);
    if (cinematic && autodriving() && (g_driving_input.load() || cinematic_on())) hide(input, cinematic);
    // a menu has the pad, or another mod blocks ANNA: ANNA leaves it alone, and closes
    if (g_blocked.load() || !pad_is_annas(g_driving_input.load())) {
        if (g_open.load()) g_ask |= kAskClose;
        up_at = 0;
        return;
    }
    if (g_open.load()) {
        if (press & kPadUp) g_ask |= kAskUp;
        if (press & kPadDown) g_ask |= kAskDown;
        // held: on by itself (one direction at a time: the one held alone)
        static uint16_t held_dir = 0;
        static DWORD next_at     = 0;
        const uint16_t dir       = now & (kPadUp | kPadDown);
        const DWORD t            = GetTickCount();
        if (dir != kPadUp && dir != kPadDown) {
            held_dir = 0;
        } else if (dir != held_dir || (press & dir)) {
            held_dir = dir;
            next_at  = t + kRepeatAfterMs;
        } else if (static_cast<LONG>(t - next_at) >= 0) {
            g_ask |= dir == kPadUp ? kAskUp : kAskDown;
            next_at = t + kRepeatEveryMs;
        }
        if (press & kPadRight) g_ask |= kAskChoose;
        if (press & kPadLeft) g_ask |= kAskBack;
        up_at = 0;
        hide(input, kDpad);
    } else {
        if (press & kOpenPad) up_at = GetTickCount();
        if (up_at) {
            const DWORD held = GetTickCount() - up_at;
            if (release & kOpenPad) {
                if (held < kTapMs && !cinematic_on()) g_ask |= kAskOpen;   // the cinematic camera's: ignored till it ends
                up_at = 0;
            } else if (held < kTapMs) {
                hide(input, kOpenPad);   // not yet the game's: it may be a tap
            } else {
                up_at = 0;          // a hold: the game's from now
            }
        }
    }
}

bool read_pad_guarded(uint8_t* input) {
    __try {
        read_pad(input);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uintptr_t d_input_update(void* inputs, float dt) {
    const uintptr_t r = o_input_update(inputs, dt);
    static bool failed = false;
    uint8_t* all       = *reinterpret_cast<uint8_t**>(at(RVA_INPUTS));
    uint8_t* input     = all ? *reinterpret_cast<uint8_t**>(all + inputs_current()) : nullptr;
    if (!failed && input && !read_pad_guarded(input)) failed = true, logf("crashed reading the pad; the d-pad doesn't work ANNA");
    pause_tick();
    return r;
}

// ---- each HUD update ------------------------------------------------------------------------
// The pad's hook, outermost of the input update's: a keyboard mod (FH2Mouse) holds the d-pad's
// buttons for its keys in its own hook there, and ANNA reads them after it (and takes them from
// the game after it). The platform runs the most recently enabled hook first; mods hook as they
// start, so once the HUD is up (long after) ours is switched off and on again.
FH2Hook* g_pad_hook = nullptr;

void pad_hook_outermost() {
    static bool done = false;
    if (done || !g_pad_hook) return;
    done = true;
    g_api->disable_hooks(g_mod, g_pad_hook);
    g_api->enable_hooks(g_mod, g_pad_hook);
}

// ---- voice commands -------------------------------------------------------------------------
// What can be said: every entry that can be chosen now, by its label as it reads now (its
// label_now: "Close Hood" once the hood's open), wherever it is in the lists.
// Each also with its list's label first ("Set Route To Nearest" "Bonus Board").
void voice_commands(const std::string& list, const std::string& list_english, std::vector<VoiceCommand>& out, int depth) {
    if (depth > 8) return;
    const std::string list_said = list_english.empty() ? std::string() : std::string(tr(list_english.c_str()));
    for (const Entry& e : entries_of(list)) {
        if (!visible(e)) continue;
        if (!e.on_choose) {   // a list: saying it opens it
            const std::string said = tr(e.label.c_str());
            out.push_back({said, e.label, e.key});
            if (!list_english.empty()) out.push_back({list_said + " " + said, list_english + " " + e.label, e.key});
            voice_commands(e.key, e.label, out, depth + 1);
            continue;
        }
        if (!enabled_now(e)) continue;
        const char* now           = e.label_now ? e.label_now(e.user, e.key.c_str()) : nullptr;
        const std::string english = now && *now ? now : e.label;
        const std::string said    = tr(english.c_str());
        out.push_back({said, english, e.key});
        if (!list_english.empty()) out.push_back({list_said + " " + said, list_english + " " + english, e.key});
    }
}

void voice_tick(uint8_t* status) {
    if (!g_voice.load()) return;
    static DWORD listed = 0;
    static std::string said;   // the commands last given to the recogniser
    const DWORD now = GetTickCount();
    if (now - listed >= 1000) {
        listed = now;
        std::vector<VoiceCommand> commands;
        voice_commands("", "", commands, 0);
        std::string these = lang_code();
        for (const VoiceCommand& c : commands) these += "|" + c.key + "=" + c.phrase;
        if (these != said) said = these, voice_set_commands(std::move(commands), lang_code());
    }
    // What's heard shows on ANNA as Kinect's did: "ANNA" wakes it, listening (the ring lit); a
    // list's name opens that list; a command is found in its list, highlighted and chosen there
    // as with the pad, then ANNA closes. While it's awake, nothing needs "ANNA" first.
    voice_set_awake(g_menu.open);
    std::string key;
    while (voice_take(key)) {
        if (g_blocked.load()) {
            if (key.rfind("voice:", 0) != 0) logf("voice: heard %s, but another mod blocks ANNA: not done", key.c_str());
            continue;
        }
        if (!game_driving_input()) {
            if (key.rfind("voice:", 0) != 0) logf("voice: heard %s, but a menu has the pad: not done", key.c_str());
            continue;
        }
        if (key == kVoiceWake || key == kVoiceOpen) {
            if (!g_menu.open) listen_menu(status);
            g_menu.touched = GetTickCount();
            continue;
        }
        if (key == kVoiceMissed) continue;   // still listening, till it's idle
        if (key == kVoiceClose) {
            if (g_menu.open && !g_menu.close_at) close_menu(status);
            continue;
        }
        if (key == kVoiceBack) {
            if (g_menu.open && !g_menu.close_at) back(status), g_menu.touched = GetTickCount();
            continue;
        }
        Entry e;
        bool found = false;
        {
            std::scoped_lock lk{g_entries_mu};
            for (const Entry& o : g_entries)
                if (o.key == key) e = o, found = true;
        }
        if (!found || !visible(e) || (e.on_choose && !enabled_now(e))) {
            logf("voice: heard %s, which can't be chosen now", key.c_str());
            continue;
        }
        listed = 0;   // labels may change ("Close Hood")
        if (g_menu.close_at) {   // ANNA's showing a choice already: this one's done straight away
            if (e.on_choose && !run_guarded(e.on_choose, e.user, e.key.c_str())) logf("%s crashed", e.key.c_str());
            continue;
        }
        if (!e.on_choose) {   // a list: open, on it
            logf("voice: opened %s", key.c_str());
            if (!g_menu.open) open_menu(status);
            show_list(status, e.key);
            g_menu.touched = GetTickCount();
            continue;
        }
        logf("voice: chose %s", key.c_str());
        if (!g_menu.open) open_menu(status);
        show_list(status, e.parent);
        int at = -1;
        for (int i = 0; i < static_cast<int>(g_menu.shown.size()); ++i)
            if (g_menu.shown[i].key == key) at = i;
        if (at < 0 || g_menu.off[at]) {   // not in its list as shown: done without it
            if (!run_guarded(e.on_choose, e.user, e.key.c_str())) logf("%s crashed", e.key.c_str());
            continue;
        }
        highlight(at);
        const bool stays = g_menu.shown[at].stays_open;
        choose(status);   // shown chosen; done now (stays open) or once ANNA closes
        if (stays) g_menu.close_at = GetTickCount() + kChosenMs;   // then it closes, as for any other
        g_menu.touched = GetTickCount();
    }
}

void tick(uint8_t* status) {
    pad_hook_outermost();
    note_hud_focus();
    static uint8_t* seen = nullptr;
    if (status != seen) {   // a new HUD: its list is empty, ANNA asleep
        seen = status;
        g_menu.items.clear();
        g_menu.shown.clear();
        g_menu.open = false, g_menu.chosen = false, g_menu.close_at = 0;
        g_open      = false;
        g_ask       = 0;
        g_awake     = nullptr;
        g_game_mode = -1;
    }
    g_status  = status;
    void* car = player_car();
    note_local_car(car);
    log_car_events(car);
    if (g_close_moving.load()) close_doors_if_moving(car);
    dark_headlights_tick(car, autodriving());
    static bool was_driving = false;   // autodrive's start: its prompts from then
    if (autodriving() && !was_driving) g_driving_since = GetTickCount();
    was_driving = autodriving();
    routes_tick();
    nearest_search_tick(status);
    voice_tick(status);
    // The update only sets the mode when it differs from the Options/Map setting (2 on PC), so the
    // first time it's set here, and as the cinematic camera starts and ends; the update's own sets
    // are kept at it (d_set_mode).
    if (const int now = o_get_mode(status); g_game_mode < 0 && now != kModeCinematic && now != kModeBlocked) g_game_mode = fh2_mode(now);
    if (g_game_mode >= 0 && mode_for(g_game_mode) != o_get_mode(status)) {
        const int to = mode_for(g_game_mode);
        if (to == kModeCinematic || o_get_mode(status) == kModeCinematic) logf("the HUD: %s", to == kModeCinematic ? "the cinematic camera's (letterbox)" : "back");
        o_set_mode(status, to);
    }
    uint32_t ask = g_ask.exchange(0);
    if (!anna_shown(o_get_mode(status))) {   // the map is off: so is ANNA
        if (g_menu.open) close_menu(status);
        if (g_awake) sleep_anna(status);
        return;
    }
    if (!g_menu.open) {
        if (ask & (kAskOpen | kAskToggle)) open_menu(status);
        else awake_tick(status);
        return;
    }
    const DWORD now = GetTickCount();
    if (ask & kAskClose) {   // a menu took the pad
        close_menu(status);
        return;
    }
    if (g_menu.close_at) {   // a choice: ANNA shows it, then closes and does it
        if (static_cast<LONG>(now - g_menu.close_at) >= 0) close_menu(status);
        return;
    }
    if (ask) g_menu.touched = now;
    if ((ask & kAskToggle) || now - g_menu.touched > kIdleMs) {
        close_menu(status);
        return;
    }
    if (ask & kAskBack) {
        back(status);
        return;
    }
    if (g_menu.listening) {   // woken by voice: the pad shows the list
        if (ask & (kAskUp | kAskDown | kAskChoose)) show_list(status, "");
        return;
    }
    const int n = static_cast<int>(g_menu.shown.size());
    // up and down pass over what's greyed out
    if (n && (ask & kAskUp)) highlight(next_enabled(g_menu.highlighted, -1));
    if (n && (ask & kAskDown)) highlight(next_enabled(g_menu.highlighted, 1));
    if (n && (ask & kAskChoose)) choose(status);
}

bool tick_guarded(uint8_t* status) {
    __try {
        tick(status);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int d_get_mode(uint8_t* status) {
    static bool failed = false;
    if (!failed && status && !tick_guarded(status)) failed = true, g_open = false, logf("crashed in ANNA's update; ANNA is off");
    return o_get_mode(status);
}

// With the minimap on, ANNA's label shows under it as in FH3, its list only while open. The map
// off is off. While the cinematic camera's on, the HUD is its (kModeCinematic).
void d_set_mode(uint8_t* status, int mode) {
    g_game_mode = fh2_mode(mode);
    mode        = mode_for(g_game_mode);
    if (mode == o_get_mode(status)) return;
    o_set_mode(status, mode);
}

// ---- the interface for other mods (include/fh2anna.h) -----------------------------------------
int api_is_open() { return g_open.load() ? 1 : 0; }
int api_uses_key(uint32_t) { return 0; }   // ANNA takes no keys: the pad only
std::atomic<bool> g_input_held{false};
void api_hold_input(int held) {
    if (g_input_held.exchange(held != 0) != (held != 0)) logf(held ? "a mod holds the driving input: autodrive goes on" : "the driving input's given back");
}
uint16_t api_cinematic_button() { return autodriving() ? cinematic_button() : 0; }
void api_set_blocked(const char* who, int blocked) {
    if (!who || !*who) return;
    const std::string name(who, strnlen(who, 31));
    bool changed = false;
    {
        std::scoped_lock lk{g_block_mu};
        auto it = std::find(g_blockers.begin(), g_blockers.end(), name);
        if (blocked && it == g_blockers.end()) g_blockers.push_back(name), changed = true;
        if (!blocked && it != g_blockers.end()) g_blockers.erase(it), changed = true;
        g_blocked = !g_blockers.empty();
    }
    if (changed) logf(blocked ? "ANNA blocked by %s" : "ANNA no longer blocked by %s", name.c_str());
}
int api_is_blocked() { return g_blocked.load() ? 1 : 0; }
const FH2AnnaApi kApi = {sizeof(FH2AnnaApi), &api_is_open, &api_uses_key, &add_entry, &api_hold_input, &api_cinematic_button,
                         &api_set_blocked, &api_is_blocked};

DWORD WINAPI start(LPVOID) {
    g_base = static_cast<uint8_t*>(g_api->wait_for_code(0xFFFFFFFFu));
    if (!g_base) return 0;
    // First: the HUD reads its ANNA control's XAML once, soon after the code is up, and the
    // hooks below take a while (each one waits for the game's threads).
    if (!hook_anna_xaml()) logf("couldn't hook the ANNA control's XAML: ANNA keeps FH2's look");
    if (!hook_routes()) logf("the navigation module isn't as expected: no routes");
    if (!hook_pause()) logf("the pause menu's code isn't as expected: no Tune Car or matchmaking");
    if (!hook_drive()) logf("some of the car's code isn't as expected: indicators or autodrive may not work");
    if (!hook_press_prompt()) logf("the HUD's press prompt isn't as expected: autodrive's prompts show in ANNA's row");
    if (!hook_headlight_reads()) logf("the game's headlight reads aren't as expected: Extra Options' headlight key may hold ANNA's off");
    if (!hook_headlight_beams()) logf("the lights' upload isn't as expected: headlights on may only show in the dark");
    FH2Hook* a = g_api->hook_call(g_mod, "ANNA: display mode (read)", at(RVA_GET_MODE_CALL),
                                  reinterpret_cast<void*>(&d_get_mode), reinterpret_cast<void**>(&o_get_mode));
    FH2Hook* b = g_api->hook_call(g_mod, "ANNA: display mode (set)", at(RVA_SET_MODE_CALL),
                                  reinterpret_cast<void*>(&d_set_mode), reinterpret_cast<void**>(&o_set_mode));
    if (!a || !b) {
        logf("the HUD's ANNA code isn't as expected; off");
        return 0;
    }
    g_api->enable_hooks(g_mod, a);
    g_api->enable_hooks(g_mod, b);
    if (FH2Hook* p = g_api->hook_function(g_mod, "ANNA: the pad", at(RVA_INPUT_UPDATE), reinterpret_cast<void*>(&d_input_update),
                                          reinterpret_cast<void**>(&o_input_update)))
        g_api->enable_hooks(g_mod, p), g_pad_hook = p;
    else {
        logf("the game's input update isn't as expected: nothing opens ANNA");
        return 0;
    }
    hook_cinematic();
    g_ready = true;
    if (g_voice.load()) voice_enable(true);
    logf("ready: a tap of D-pad down opens ANNA (keys: a keyboard mod's, on the pad's buttons)");
    return 0;
}

} // namespace

// For press_prompt.cpp.
DWORD autodrive_since() { return g_driving_since; }
bool anna_open() { return g_open.load(); }

bool game_driving_input() { return g_driving_input.load(); }
bool input_held() { return g_input_held.load(); }
bool cinematic_held() { return g_cinematic_held.load(); }

std::string disabled_triggers() {
    std::vector<std::string> labels;
    {
        std::scoped_lock lk{g_entries_mu};
        // an entry that can be greyed out, or a list with one in it (greyed out when all in it are)
        auto can_be = [](auto& self, const Entry& e, int depth) -> bool {
            if (e.on_choose) return e.enabled != nullptr;
            if (depth > 8) return false;
            for (const Entry& c : g_entries)
                if (c.parent == e.key && self(self, c, depth + 1)) return true;
            return false;
        };
        for (const Entry& e : g_entries)
            if (can_be(can_be, e, 0) && std::find(labels.begin(), labels.end(), e.label) == labels.end()) labels.push_back(e.label);
    }
    std::string x;
    for (const std::string& l : labels) {
        const std::string text = xml_escaped(tr(l.c_str())), command = xml_escaped(kOff + l);
        x += "<DataTrigger Binding=\"{Binding Command}\" Value=\"" + command + "\">\n"
             "    <Setter TargetName=\"Label\" Property=\"Text\" Value=\"" + text + "\" />\n"
             "    <Setter TargetName=\"Label\" Property=\"Color\" Value=\"#70FFFFFF\" />\n"
             "</DataTrigger>\n"
             "<MultiDataTrigger>\n"
             "    <MultiDataTrigger.Conditions>\n"
             "        <Condition Binding=\"{Binding IsSelected}\" Value=\"True\" />\n"
             "        <Condition Binding=\"{Binding Command}\" Value=\"" + command + "\" />\n"
             "    </MultiDataTrigger.Conditions>\n"
             "    <Setter TargetName=\"Back\" Property=\"Fill\" Value=\"#C0585858\" />\n"
             "    <Setter TargetName=\"Label\" Property=\"Color\" Value=\"#A0FFFFFF\" />\n"
             "    <Setter TargetName=\"Dpad\" Property=\"Visibility\" Value=\"Hidden\" />\n"
             "</MultiDataTrigger>\n";
    }
    std::scoped_lock lk{g_off_mu};
    g_off_labels = labels;
    return x;
}

void hint_texts(std::string& xaml) {
    static const struct {
        const char* name;
        const char* english;   // {} where the button's picture goes
    } kHints[] = {{"CINEMATIC", "Press {} to activate Cinematic Camera"}, {"ANNA", "Ask ANNA {} to disable Auto Drive"}};
    auto trimmed = [](std::string s) {
        while (!s.empty() && s.back() == ' ') s.pop_back();
        while (!s.empty() && s.front() == ' ') s.erase(0, 1);
        return s;
    };
    for (const auto& h : kHints) {
        const std::string text = tr(h.english);
        const std::size_t at   = text.find("{}");
        const std::string parts[2] = {trimmed(text.substr(0, at)), at == std::string::npos ? std::string() : trimmed(text.substr(at + 2))};
        const char* const ends[2]  = {"_BEFORE", "_AFTER"};
        for (int i = 0; i < 2; ++i) {
            const std::string token = std::string("FH2ANNA_TEXT_") + h.name + ends[i];
            for (std::size_t p; (p = xaml.find(token)) != std::string::npos;) xaml.replace(p, token.size(), xml_escaped(parts[i]));
        }
    }
    // the minimap's "Auto Drive On" tag
    static const struct {
        const char* token;
        const char* english;
    } kTexts[] = {{"FH2ANNA_TEXT_AUTODRIVE", "Auto Drive"}, {"FH2ANNA_TEXT_ON", "On"}};
    for (const auto& x : kTexts) {
        const std::string token = x.token, text = xml_escaped(tr(x.english));
        for (std::size_t p; (p = xaml.find(token)) != std::string::npos;) xaml.replace(p, token.size(), text);
    }
}

} // namespace fh2anna

using namespace fh2anna;

FH2MOD_EXPORT int fh2mod_init(const FH2ModApi* api) {
    if (api->api_version < 3) return 1;
    g_api = api;
#ifdef FH2MOD_GAME_FF
    // Which game (API 14). Asking also tells the platform ANNA knows: in Fast & Furious it refuses the hooks of a mod
    // that never asked, as one made for FH2's addresses.
    g_ff = api->api_version >= 14 && api->game() == FH2MOD_GAME_FF;
#endif
    FH2ModInfo info{};
    info.size             = sizeof info;
    info.name             = "FH2 ANNA";
    info.version          = FH2ANNA_VERSION;
    info.github_repo      = "qiangqiang101/FH2-ANNA";
    info.platform_version = FH2MOD_PLATFORM_VERSION;
    info.check_updates    = 1;
    info.description      = "ANNA, the in-car assistant Forza Horizon 2 left on its HUD: a menu while you drive, that mods can add to.";
    g_mod                 = api->register_mod(&info);
    if (!g_mod) return 1;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&fh2mod_init), &self);
    write_textures(self);
    lang_init(ini_path());
    cinematic_settings();
    hood_trunk_setting();
    add_own_entries();
    api->publish_interface(g_mod, FH2ANNA_INTERFACE, 7, &kApi);
    if (HANDLE t = CreateThread(nullptr, 0, start, nullptr, 0, nullptr)) CloseHandle(t);
    return 0;
}
