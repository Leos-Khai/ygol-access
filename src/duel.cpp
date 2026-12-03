// Duel speech.
//
// Events: everything the duel screen shows for the rules engine goes through one function,
// Draw_DuelAnimationFromId(anim, a2, a3, a4) (0x1407C1450). Its ids and arguments are listed in Arefu's
// docs/DuelAnimations.md; the ones spoken here are handled in DuelAnimHook.
//
// Board: Duel::PlayerState (0x143497C40), one 0xD94-byte block per side. Block +0: LP XOR a 16-bit key
// (0x143330280). +0x0C: counts of hand, deck, graveyard, Extra Deck, banished. +0x4C: the 13 field zones in zone
// order (5 monster, 2 Extra Monster, 5 spell/trap, field), 24 bytes each: +0 card id in the low 14 bits, +6 bit 0
// defense position, +7 bit 0 face-up (0: set / face-down), +0xC a card value (the common counter count, but also a
// Level or ATK basis for some cards). Counters are read through 0x140046950 (the card's counter types) and
// 0x140743ce0 (turn counters such as Swords of Revealing Light's), so only real counters are spoken.
// +0x19C hand, +0x55C Extra Deck, +0x7B4 graveyard, +0xA0C banished: card ids in the low 14 bits of dwords.
// Base +0x3774: turn player; +0x3788: phase (0-5).
#include "duel.h"

#include <windows.h>
#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "cards.h"
#include "menu.h"
#include "reading.h"
#include "rtti.h"
#include "scan.h"
#include "speech.h"
#include "text.h"

constexpr size_t kBlockSize = 0xD94, kCounts = 0x0C, kZones = 0x4C, kZoneSize = 0x18, kZoneCounters = 0x0C;
constexpr size_t kZoneCounterList = 0x08;  // first entry of a card's listed-counter chain (0 = none)
// Counter types from 0x2E up are tracked per card in the game's counter list (Guard Counters, ...). The game's
// lookup 0x140046950 takes the type and returns that card's count.
constexpr int kFirstListedCounter = 0x2E, kLastListedCounter = 0x3E;
constexpr size_t kHand = 0x19C, kDeck = 0x37C, kExtraDeck = 0x55C, kGraveyard = 0x7B4, kBanished = 0xA0C;
constexpr size_t kTurnPlayer = 0x3774, kPhase = 0x3788;
enum Count { kHandCount, kDeckCount, kGraveyardCount, kExtraCount, kBanishedCount };

static const uint8_t* g_state;     // Duel::PlayerState
static bool g_inDuel;
static bool g_dealt;  // "Duel start" was shown: draws from here on are announced
static int g_turn;
static int g_lp[2];
static std::vector<int64_t> g_marked;  // materials picked so far (side | zone << 1 | instance << 8), game thread
static ULONGLONG g_duelStartAt;  // "Duel start" (anim 1)
static ULONGLONG g_listAt;  // when a list to pick cards from last opened (anim 56)  // LP as the animations announce them (the state lags behind them)

static const wchar_t* const kPhases[] = {L"Draw Phase", L"Standby Phase", L"Main Phase 1", L"Battle Phase", L"Main Phase 2", L"End Phase"};

// ---- Board reading ------------------------------------------------------------------------------------

static const uint8_t* Block(int side) { return g_state + (side & 1) * kBlockSize; }
static int CountOf(int side, Count c) { return *(const int*)(Block(side) + kCounts + c * 4); }
static int16_t IdOf(uint32_t packed) { return (int16_t)(packed & 0x3FFF); }

static std::atomic<ULONGLONG> g_duelFrameAt;  // the duel's last frame (DuelDispatchHook)

static bool InDuel() {
    return g_state && g_inDuel && GetTickCount64() - g_duelFrameAt < 1000 &&
           CountOf(0, kDeckCount) + CountOf(0, kHandCount) + CountOf(1, kDeckCount) > 0;
}

bool DuelInProgress() { return InDuel(); }

static std::wstring Name(int16_t id) {
    std::wstring name = GameCardName(id);
    return name.empty() ? L"a card" : name;
}


// A field zone record's face and battle position (seen in duels: set cards have +7 = 0, tokens Summoned in defense
// +6 = 1).
static bool FaceDown(const uint8_t* zone) { return !(zone[7] & 1); }
static const wchar_t* PositionName(const uint8_t* zone) {
    bool defense = zone[6] & 1;
    if (FaceDown(zone)) return defense ? L"face-down defense" : L"face-down attack";
    return defense ? L"defense" : L"attack";
}
static const uint8_t* Zone(int side, int zone) { return Block(side) + kZones + zone * kZoneSize; }

// The engine's current ATK and DEF of a monster on the field, with equips, field spells and effects applied:
// Calc_EffectiveAtkDef_Modifiers(player, zone, out, 0, 0) (0x1400307C0, Arefu EffectSystem.md section 41) fills a
// 40-byte block, +4 ATK, +8 DEF. Found through Get_EffectiveAtk (0x140039B30), which calls it.
using CalcStatsFn = void(__fastcall*)(int player, int zone, void* out, int a4, int a5);
static CalcStatsFn g_calcStats;
using ZoneCounterFn = int(__fastcall*)(unsigned side, int zone, int type);
static ZoneCounterFn g_zoneCounter;  // 0x140046950: a card's count for one counter type
using CounterMaxFn = int(__fastcall*)(int cardId);
static CounterMaxFn g_counterMax;  // 0x140743ce0: a card's turn-counter cap (0 = none)
static bool CurrentStats(int side, int zone, int& atk, int& def) {
    if (!g_calcStats) return false;
    __try {
        int out[16] = {};
        g_calcStats(side, zone, out, 0, 0);
        atk = out[1];
        def = out[2];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The engine's current Type, Level/Rank/Link rating, Attribute and name of a face-up field card: the same values
// its own Type/Level/name tests use, with continuous effects applied (Get_EffectiveRace, Get_EffectiveLevel,
// Get_AttributeMask, Get_CardCodeAtZone).
using EffectiveRaceFn = int(__fastcall*)(unsigned, int, int);
using EffectiveLevelFn = int(__fastcall*)(unsigned, int, int);
using AttributeMaskFn = unsigned(__fastcall*)(unsigned, int);
using CardCodeAtZoneFn = uint16_t(__fastcall*)(int, int);
using CardLevelInHandFn = int(__fastcall*)(unsigned, int);
using ProxyCardIdFn = int(__fastcall*)(int);
static EffectiveRaceFn g_effectiveRace;
static EffectiveLevelFn g_effectiveLevel;
static AttributeMaskFn g_attributeMask;
static CardCodeAtZoneFn g_cardCodeAtZone;
static CardLevelInHandFn g_cardLevelInHand;
static ProxyCardIdFn g_proxyCardId;

struct FieldValues {
    unsigned attributeMask = 0;
    int type = -1;
    int level = -1;
    uint16_t code = 0;
};
static bool EffectiveValues(int side, int zone, FieldValues& out) {
    if (!g_effectiveRace || !g_effectiveLevel || !g_attributeMask || !g_cardCodeAtZone) return false;
    __try {
        out.attributeMask = g_attributeMask((unsigned)side, zone);
        if (int type = g_effectiveRace((unsigned)side, zone, -2) & 0xFF; type > 0) out.type = type;
        if (int level = g_effectiveLevel((unsigned)side, zone, 0); level > 0) out.level = level;
        out.code = g_cardCodeAtZone(side, zone);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The game's Level for a card in hand, including markers such as Domain of the True Monarchs' -2.
static int HandLevel(int side, int index) {
    if (!g_cardLevelInHand) return 0;
    __try {
        return g_cardLevelInHand((unsigned)side, index);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// The id a card is treated as in the Graveyard (Harpie Queen -> Harpie Lady, the Cyber Dragon variants, ...).
static int ProxyCardId(int16_t id) {
    if (!g_proxyCardId) return 0;
    __try {
        return g_proxyCardId(id);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// "ATK 2300 (original 1800), DEF 300" for a monster on the field; the printed stats when the engine can't say.
// Link monsters have no DEF.
static std::wstring Stats(int side, int zone, int16_t id) {
    std::wstring summary = CardSummary(id);  // "... ATK 2500, DEF 2000"
    size_t atAtk = summary.find(L"ATK "), atDef = summary.find(L"DEF ");
    int baseAtk = atAtk != std::wstring::npos ? _wtoi(summary.c_str() + atAtk + 4) : -1;
    int baseDef = atDef != std::wstring::npos ? _wtoi(summary.c_str() + atDef + 4) : -1;
    int atk, def;
    if (!CurrentStats(side, zone, atk, def)) return atAtk != std::wstring::npos ? summary.substr(atAtk) : L"";
    std::wstring out = L"ATK " + std::to_wstring(atk);
    if (baseAtk >= 0 && atk != baseAtk) out += L" (original " + std::to_wstring(baseAtk) + L")";
    if (baseDef >= 0) {
        out += L", DEF " + std::to_wstring(def);
        if (def != baseDef) out += L" (original " + std::to_wstring(baseDef) + L")";
    }
    return out;
}

// A zone's card: "Elemental HERO Neos, attack, ATK 2500 DEF 2000"; the opponent's face-down cards stay hidden.
static std::wstring ZoneCard(int side, const uint8_t* zone, bool monster) {
    int16_t id = IdOf(*(const uint32_t*)zone);
    if (id == 0) return L"";
    bool down = FaceDown(zone);
    if (side == 1 && down) return monster ? L"face-down monster" : L"set card";
    std::wstring out = Name(id);
    if (monster) {
        out += L", ";
        out += PositionName(zone);
        if (std::wstring stats = Stats(side, (int)((zone - Block(side) - kZones) / kZoneSize), id); !stats.empty())
            out += L", " + stats;
    } else if (down) {
        out += L", set";
    }
    return out;
}

static std::wstring Pile(int side, size_t offset, Count count, const wchar_t* what) {
    int n = CountOf(side, count);
    if (n <= 0) return std::wstring(L"No cards in ") + what;
    std::wstring out = std::to_wstring(n) + (n == 1 ? L" card in " : L" cards in ") + what;
    const uint32_t* ids = (const uint32_t*)(Block(side) + offset);
    for (int i = n - 1; i >= 0 && i < 226; --i) out += L", " + Name(IdOf(ids[i]));  // top (last added) first
    return out;
}

static void Say(const std::wstring& text, bool interrupt) {
    Log("duel say: %s", ToUtf8(text).c_str());
    Speak(ToUtf8(text).c_str(), interrupt);
}

void DuelSpeakField(int side) {
    if (!InDuel()) return Say(L"Not in a duel", true);
    std::wstring out = side ? L"Opponent's field. " : L"Your field. ";
    std::wstring monsters, spells;
    for (int i = 0; i < 5; ++i) {
        std::wstring m = ZoneCard(side, Zone(side, i), true);
        if (!m.empty()) monsters += L"Monster zone " + std::to_wstring(i + 1) + L": " + m + L". ";
        std::wstring s = ZoneCard(side, Zone(side, 7 + i), false);
        if (!s.empty()) spells += L"Spell and trap zone " + std::to_wstring(i + 1) + L": " + s + L". ";
    }
    for (int i = 0; i < 2; ++i) {
        std::wstring m = ZoneCard(side, Zone(side, 5 + i), true);
        if (!m.empty()) monsters += L"Extra Monster Zone: " + m + L". ";
    }
    std::wstring field = ZoneCard(side, Zone(side, 12), false);
    out += monsters.empty() ? L"No monsters. " : monsters;
    out += spells.empty() ? L"No spells or traps. " : spells;
    if (!field.empty()) out += L"Field spell: " + field + L".";
    Say(out, true);
}

void DuelSpeakHand(int side) {
    if (!InDuel()) return Say(L"Not in a duel", true);
    int n = CountOf(side, kHandCount);
    if (side == 1) return Say(L"Opponent has " + std::to_wstring(n) + (n == 1 ? L" card in hand" : L" cards in hand"), true);
    std::wstring out = std::to_wstring(n) + (n == 1 ? L" card in hand" : L" cards in hand");
    const uint32_t* ids = (const uint32_t*)(Block(0) + kHand);
    for (int i = 0; i < n && i < 120; ++i) out += L", " + Name(IdOf(ids[i]));
    Say(out, true);
}

void DuelSpeakGraveyard(int side) {
    if (!InDuel()) return Say(L"Not in a duel", true);
    Say(std::wstring(side ? L"Opponent: " : L"") + Pile(side, kGraveyard, kGraveyardCount, L"the Graveyard"), true);
}

void DuelSpeakBanished(int side) {
    if (!InDuel()) return Say(L"Not in a duel", true);
    Say(std::wstring(side ? L"Opponent: " : L"") + Pile(side, kBanished, kBanishedCount, L"banishment"), true);
}

void DuelSpeakExtraDeck(int side) {
    if (!InDuel()) return Say(L"Not in a duel", true);
    if (side == 1) {
        int n = CountOf(1, kExtraCount);
        return Say(L"Opponent has " + std::to_wstring(n) + L" cards in the Extra Deck", true);
    }
    Say(Pile(0, kExtraDeck, kExtraCount, L"the Extra Deck"), true);
}

void DuelSpeakTurn() {
    if (!InDuel()) return Say(L"Not in a duel", true);
    int player = *(const int*)(g_state + kTurnPlayer), phase = *(const int*)(g_state + kPhase);
    std::wstring out = L"Turn " + std::to_wstring(g_turn) + L", " + (player ? L"opponent's " : L"your ");
    out += phase >= 0 && phase < 6 ? kPhases[phase] : L"turn";
    out += L". Deck: you " + std::to_wstring(CountOf(0, kDeckCount)) + L", opponent " + std::to_wstring(CountOf(1, kDeckCount));
    Say(out, true);
}

// ---- Events ----------------------------------------------------------------------------------------------

// Locations in animation arguments are packed: side | zone << 1 | index << 6 (| 0x4000 for a card reference).
// Zones: 0-4 monster, 5-6 Extra Monster, 7-11 spell/trap, 12 field, 13 hand, 14 Extra Deck, 15 Deck,
// 16 Graveyard, 17 banished.
struct Loc {
    int side, zone, index;
};
static Loc Unpack(uint32_t ref) { return {(int)(ref & 1), (int)((ref >> 1) & 0x1F), (int)((ref >> 6) & 0xFF)}; }

// A monster zone's index above 0 is an Xyz Material under the monster there (0x44, 0x84: zone 2's first and second).
static bool IsMaterial(Loc l) { return l.zone <= 6 && l.index > 0; }

// The cursor packs both shared Extra Monster Zones on side 0: zone 5 is the screen's left zone and zone 6 the
// right. The board keeps each side's zones from that side's view, so the opponent's zone 5 is the cursor's zone 6
// and its zone 6 is the cursor's zone 5. Resolve an Extra Monster Zone to the side whose block holds the card.
static Loc ResolveCursorZone(Loc l) {
    if (!g_state || l.side != 0 || (l.zone != 5 && l.zone != 6)) return l;
    if (IdOf(*(const uint32_t*)Zone(0, l.zone))) return l;
    int zone = l.zone == 5 ? 6 : 5;
    return IdOf(*(const uint32_t*)Zone(1, zone)) ? Loc{1, zone, l.index} : l;
}

// An Extra Monster Zone's screen position: 5 is the left zone and 6 the right. The board keeps each side's zones
// from that side's view, so the opponent's zone 5 is the screen's right zone.
static int ScreenZone(Loc l) {
    if (l.zone != 5 && l.zone != 6) return l.zone;
    return l.side ? (l.zone == 5 ? 6 : 5) : l.zone;
}

// The side whose monster is in a screen Extra Monster Zone, or -1 when it is empty.
static int ExtraZoneOwner(int screenZone) {
    if (!g_state) return -1;
    if (IdOf(*(const uint32_t*)Zone(0, screenZone))) return 0;
    if (IdOf(*(const uint32_t*)Zone(1, screenZone == 5 ? 6 : 5))) return 1;
    return -1;
}

// Each player can use one Extra Monster Zone, so while either is in use they are "your Extra Monster Zone" and
// "the opponent's Extra Monster Zone"; the empty one is the other player's. Both empty: neutral, numbered left to
// right.
static std::wstring ExtraZoneName(Loc l) {
    int screenZone = ScreenZone(l);
    int owner = ExtraZoneOwner(screenZone);
    if (owner < 0) {
        int otherOwner = ExtraZoneOwner(screenZone == 5 ? 6 : 5);
        if (otherOwner < 0) return L"Extra Monster Zone " + std::to_wstring(screenZone - 4);
        owner = 1 - otherOwner;
    }
    return owner ? L"the opponent's Extra Monster Zone" : L"your Extra Monster Zone";
}

// The engine's reverse lookup for an attached card: given a card's field location, the zone whose attachment list
// holds it, packed side | zone << 8 (0xFFFF when it is not attached). 0x140051740 scans both sides' zones 0-12.
using AttachedToFn = uint16_t(__fastcall*)(int side, int zone);
static AttachedToFn g_attachedTo;
static bool AttachedToMonster(Loc l, Loc& holder) {
    if (!g_attachedTo || l.zone < 7 || l.zone > 11) return false;
    __try {
        uint16_t packed = g_attachedTo(l.side, l.zone);
        if (packed == 0xFFFF) return false;
        Loc to{packed & 1, (packed >> 8) & 0x1F, 0};
        // Only a monster can hold an Equip Spell or a card a Trap leaves attached to it; the zone list itself is
        // the same for every kind of attachment, so the card's own type does not change how this is read.
        if (to.zone > 6 || (to.side == l.side && to.zone == l.zone)) return false;
        holder = to;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static const uint8_t* FieldSlot(Loc l) { return l.zone >= 0 && l.zone <= 12 ? Zone(l.side, l.zone) : nullptr; }

static int16_t CardAt(Loc l) {
    if (const uint8_t* slot = FieldSlot(l)) return IdOf(*(const uint32_t*)slot);
    const uint8_t* block = Block(l.side);
    size_t pile = l.zone == 13 ? kHand : l.zone == 14 ? kExtraDeck : l.zone == 16 ? kGraveyard : l.zone == 17 ? kBanished : 0;
    if (!pile || l.index >= 120) return 0;
    return IdOf(((const uint32_t*)(block + pile))[l.index]);
}
static int16_t CardAt(uint32_t ref) { return CardAt(Unpack(ref)); }

// Whether you may know the card at a location: not the Deck, and not the opponent's hand, Extra Deck or
// face-down cards.
static bool Known(Loc l) {
    if (l.zone == 15) return false;
    if (l.side == 0) return true;
    if (l.zone == 13 || l.zone == 14) return false;
    const uint8_t* slot = FieldSlot(l);
    return !slot || !FaceDown(slot);
}

static int16_t CardAt(Loc l);

// Spell and trap zones 1 and 5 are the Pendulum Zones: named so while a Pendulum card is in them.
static bool InPendulumZone(Loc l) {
    if (l.zone != 7 && l.zone != 11) return false;
    int16_t id = CardAt(Loc{l.side, l.zone, 0});
    return id && CardSummary(id).find(L", Scale ") != std::wstring::npos;
}

static std::wstring Place(Loc l) {
    if (l.zone == 5 || l.zone == 6) return ExtraZoneName(l);
    if (InPendulumZone(l)) return L"Pendulum Zone " + std::to_wstring(l.zone == 7 ? 1 : 2);
    switch (l.zone) {
    case 12: return L"field zone";
    case 13: return L"hand";
    case 14: return L"Extra Deck";
    case 15: return L"Deck";
    case 16: return L"Graveyard";
    case 17: return L"banishment";
    }
    if (l.zone <= 4) return L"monster zone " + std::to_wstring(l.zone + 1);
    if (l.zone <= 11) return L"spell and trap zone " + std::to_wstring(l.zone - 6);
    return L"zone " + std::to_wstring(l.zone);
}

// "your monster zone 2", "the opponent's Graveyard"
static std::wstring Where(Loc l) {
    if (l.zone == 5 || l.zone == 6) return ExtraZoneName(l);
    return (l.side ? L"the opponent's " : L"your ") + Place(l);
}

static std::wstring CardName(Loc l, const wchar_t* hidden = L"a card") {
    int16_t id = CardAt(l);
    return Known(l) && id ? Name(id) : hidden;
}

// Subject and verb for a side: "You activate" / "Opponent activates".
static std::wstring Does(int side, const wchar_t* verb) { return std::wstring(side & 1 ? L"Opponent " : L"You ") + verb + (side & 1 ? L"s" : L""); }

static const uint16_t* g_cursor;  // the duel cursor's location (see CursorMovedHook)
// Where the cursor was when a list to pick from opened (anim 56), until it moves. A pile's list keeps the cursor on
// the pile, whose location is also that of the list's first card.
static uint16_t g_listCursor = 0xFFFF;
// The last card or place the cursor and the details panel each spoke: the panel and the cursor can alternate every frame.
static uint32_t g_lastCursorKey = ~0u, g_lastPanelKey = ~0u;  // game thread only
// The panel also shows field cards it doesn't say (materials being picked): repeats are checked against the last
// card it said, or the card being summoned is said again after each material.
static uint32_t g_lastSaidPanelKey = ~0u;
static std::atomic<int16_t> g_panelId;  // the card the details panel shows
static int16_t g_panelInfoId;  // game thread: the panel card I's info may be read from
static bool g_panelInfoAllowed;  // whether that card is known (not a face-down opponent card)
// The card and place I's info is for: a counter change there refreshes I's buffer in place.
static int16_t g_infoId;
static int g_infoInstance;
static int g_infoCounters;  // the count when I's info was built
static bool g_infoLocated;
static Loc g_infoWhere;

// A card's instance number (unique per duel) from its pile or zone word, as the engine's lookup 0x140044480 reads it.
static int InstanceOf(uint32_t word) { return (int)((word >> 14) & 1) + (int)((word >> 23) & 0xFF) * 2; }

// The word that holds a location's card: a field zone's 24-byte record or a pile entry.
static uint32_t WordAt(Loc l) {
    if (const uint8_t* slot = FieldSlot(l)) return *(const uint32_t*)slot;
    size_t pile = l.zone == 13 ? kHand : l.zone == 14 ? kExtraDeck : l.zone == 15 ? kDeck :
                  l.zone == 16 ? kGraveyard : l.zone == 17 ? kBanished : 0;
    if (!pile || l.index < 0 || l.index >= 120) return 0;
    return ((const uint32_t*)(Block(l.side) + pile))[l.index];
}

// Counters on a field card. One common counter lives in the zone record at +0xC (word), and counter types the game
// tracks by card (Guard Counters and the like) in its per-card counter list; the 0x140046950 lookup returns a card's
// count for one type. The +0xC word is shared with card-specific values, though: Gravekeeper's Supernaturalist keeps
// its materials' Level sum x100 (800) there and Fortune Lady Earth its Level (6, then 7, ...), so reading the word
// directly reports those as counters. The lookup already answers 0 for a type the card cannot hold and the count for
// the one common type it can, so asking it for each common type tells a counter from such a value.
// Turn counters (Swords of Revealing Light, Final Countdown, ...) have no type and share the same +0xC word; the
// game's 0x140743ce0 table gives the cap of the counter a card uses that way, 0 for every other card.
constexpr int kFirstCommonCounter = 0, kLastCommonCounter = 0x2D;
constexpr int kMaxCounter = 255;
static int CounterCount(Loc l) {
    if (!g_state || l.zone < 0 || l.zone > 12 || IsMaterial(l) || !Known(l)) return 0;
    const uint8_t* slot = FieldSlot(l);
    if (!slot) return 0;
    auto counter = [](int n) { return n > 0 && n <= kMaxCounter ? n : 0; };
    if (!g_zoneCounter) return counter(*(const uint16_t*)(slot + kZoneCounters));  // lookup missing: read the word
    int count = 0;
    __try {
        for (int type = kFirstCommonCounter; type <= kLastCommonCounter; ++type)
            count = std::max(count, g_zoneCounter((unsigned)l.side, l.zone, type));
        if (*(const uint16_t*)(slot + kZoneCounterList)) {
            for (int type = kFirstListedCounter; type <= kLastListedCounter; ++type)
                count += counter(g_zoneCounter((unsigned)l.side, l.zone, type));
        }
        if (g_counterMax && g_counterMax(CardAt(l)))
            count = std::max(count, counter(*(const uint16_t*)(slot + kZoneCounters)));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return count <= kMaxCounter ? count : 0;
}

// ---- Target arrows ---------------------------------------------------------------------------------------
// While an activated effect waits in a chain, or an attack has been declared, the game shows the source and each of
// its targets: field targets get an arrow, and a Graveyard pick gets a CursorSelect (animation 25, which also moves
// the picked card to the top of the pile). Record_AddSelectedTarget (0x14008BA20, via Record_StoreTarget 0x14008B830)
// stores one field target per call in the effect record: word 11 (+0x16) is the source card's instance, word 14
// (+0x1C) the number selected, word 16 (+0x20) the number stored, and word 17 (+0x22) the first target. It indexes
// the 24-byte field records, so pile targets are learned from animation 25 instead. Attack declaration (animation 12)
// carries the attacker and target zones instead. Both are kept only as long as the arrows are: effect links while the
// chain is building (animations 35 to 53), attack links until the battle ends.
struct TargetRef {
    Loc where;
    int16_t id;
    int instance;
};
struct TargetLink {
    Loc source;
    int16_t id;
    int instance;
    bool attack;
    bool direct;  // an attack with no target card, at the opponent's life points
    bool sourceKnown;  // the player may know the source (false for an opponent's face-down card)
    std::vector<TargetRef> targets;
};
static std::vector<TargetLink> g_targetLinks;  // game thread only
static bool g_chainBuilding;  // an activation was shown and its chain has not resolved yet
static Loc g_lastActivation;
static int16_t g_lastActivationId;
static int g_lastActivationInstance;
static ULONGLONG g_lastActivationAt;

static bool SameCard(Loc l, int16_t id, int instance) {
    uint32_t word = WordAt(l);
    return IdOf(word) == id && InstanceOf(word) == instance;
}

// The card with an instance number (the effect record's word 11), across both fields and piles.
static bool FindInstance(int instance, Loc& out) {
    for (int side = 0; side < 2; ++side) {
        for (int zone = 0; zone <= 12; ++zone) {
            uint32_t word = *(const uint32_t*)Zone(side, zone);
            if (IdOf(word) && InstanceOf(word) == instance) {
                out = Loc{side, zone, 0};
                return true;
            }
        }
        Count counts[] = {kHandCount, kExtraCount, kDeckCount, kGraveyardCount, kBanishedCount};
        size_t piles[] = {kHand, kExtraDeck, kDeck, kGraveyard, kBanished};
        for (int z = 0; z < 5; ++z) {
            const uint32_t* words = (const uint32_t*)(Block(side) + piles[z]);
            for (int i = 0, n = CountOf(side, counts[z]); i < n && i < 120; ++i)
                if (IdOf(words[i]) && InstanceOf(words[i]) == instance) {
                    out = Loc{side, 13 + z, i};
                    return true;
                }
        }
    }
    return false;
}

static TargetLink* FindTargetLink(Loc source, int instance, bool attack) {
    for (TargetLink& link : g_targetLinks)
        if (link.attack == attack && link.instance == instance && link.source.side == source.side &&
            link.source.zone == source.zone)
            return &link;
    return nullptr;
}

static void ClearTargetLinks(bool attack) {
    std::erase_if(g_targetLinks, [attack](const TargetLink& link) { return link.attack == attack; });
}

// Locate a recorded target. Field cards are checked in place; a pile card is found by its instance because the
// Graveyard and banishment reorder their lists (a picked Graveyard target is moved to the top of the pile).
static bool LocateTarget(const TargetRef& target, Loc& out) {
    if (target.where.zone >= 0 && target.where.zone <= 12) {
        uint32_t word = WordAt(target.where);
        if (IdOf(word) != target.id || InstanceOf(word) != target.instance) return false;
        out = target.where;
        return true;
    }
    if (target.where.zone >= 13 && target.where.zone <= 17) {
        Count counts[] = {kHandCount, kExtraCount, kDeckCount, kGraveyardCount, kBanishedCount};
        size_t piles[] = {kHand, kExtraDeck, kDeck, kGraveyard, kBanished};
        int z = target.where.zone - 13;
        const uint32_t* words = (const uint32_t*)(Block(target.where.side) + piles[z]);
        for (int i = 0, n = CountOf(target.where.side, counts[z]); i < n && i < 120; ++i)
            if (IdOf(words[i]) == target.id && InstanceOf(words[i]) == target.instance) {
                out = Loc{target.where.side, target.where.zone, i};
                return true;
            }
    }
    return false;
}

// The link's source is still where it was when it attacked. An effect's source may leave its zone as a cost before
// its target is picked (Eidos banishes itself), so effect links are kept until the chain resolves.
static bool LinkStillValid(const TargetLink& link) {
    return !link.attack || SameCard(link.source, link.id, link.instance);
}

// Whether the player may know the source: it was known when the link was made, or it is still in a known place.
static bool SourceKnown(const TargetLink& link) {
    return link.sourceKnown || (SameCard(link.source, link.id, link.instance) && Known(link.source));
}

static void AddTargetLink(Loc source, int16_t sourceId, int sourceInstance, Loc target, int16_t targetId,
                          int targetInstance, bool attack, bool direct = false, bool sourceKnown = true) {
    TargetLink* link = FindTargetLink(source, sourceInstance, attack);
    if (!link) {
        g_targetLinks.push_back(TargetLink{source, sourceId, sourceInstance, attack, direct, sourceKnown, {}});
        link = &g_targetLinks.back();
    }
    if (direct) {
        link->direct = true;
        return;
    }
    for (const TargetRef& existing : link->targets)
        if (existing.where.side == target.side && existing.where.zone == target.zone &&
            existing.instance == targetInstance)
            return;
    link->targets.push_back(TargetRef{target, targetId, targetInstance});
}

// "targeting X in your monster zone 2, Y in the opponent's Graveyard", "attacking X ..." or "attacking
// directly". Empty when the link has no target the player may know about.
static std::wstring TargetPhrase(const TargetLink& link) {
    if (link.direct) return L"attacking directly";
    std::wstring targets;
    for (const TargetRef& target : link.targets) {
        Loc at;
        if (!LocateTarget(target, at)) continue;
        const wchar_t* hidden = at.zone <= 6 ? L"a face-down monster" : at.zone <= 12 ? L"a set card" : L"a card";
        std::wstring name = CardName(at, hidden);
        if (!targets.empty()) targets += L", ";
        targets += name + L" in " + Where(at);
    }
    return targets.empty() ? L"" : (link.attack ? L"attacking " : L"targeting ") + targets;
}

// The target phrase for a card under the cursor, or empty.
static std::wstring TargetLinksText(Loc l, int instance) {
    std::wstring out;
    for (auto it = g_targetLinks.begin(); it != g_targetLinks.end();) {
        if (!LinkStillValid(*it)) {
            it = g_targetLinks.erase(it);
            continue;
        }
        // Don't announce an arrow from a card whose identity the player can't know (the opponent's face-down card).
        if (Known(l) && SourceKnown(*it) && it->instance == instance) {
            std::wstring phrase = TargetPhrase(*it);
            if (!phrase.empty()) {
                if (!out.empty()) out += L". ";
                out += phrase;
            }
        }
        ++it;
    }
    return out;
}

void DuelSpeakTargets() {
    if (!InDuel()) return Say(L"Not in a duel", true);
    std::wstring out;
    int count = 0;
    for (auto it = g_targetLinks.begin(); it != g_targetLinks.end();) {
        if (!LinkStillValid(*it)) {
            it = g_targetLinks.erase(it);
            continue;
        }
        if (!it->id || !SourceKnown(*it)) {
            ++it;
            continue;
        }
        std::wstring phrase = TargetPhrase(*it);
        if (!phrase.empty()) {
            ++count;
            if (!out.empty()) out += L". ";
            out += Name(it->id) + L" is " + phrase;
        }
        ++it;
    }
    if (count == 0) return Say(L"No target arrows", true);
    if (count == 1) return Say(out, true);
    Say(std::to_wstring(count) + L" target links. " + out, true);
}

// A material's name from (side, zone, instance): a field zone holds one card; in the hand or a pile, the card with
// that instance (the low 16 bits of the event's a4).
static std::wstring MaterialName(int side, int zone, int instance) {
    if (zone <= 12) return CardName(Loc{side, zone, 0}) + L" in " + Where(Loc{side, zone, 0});  // two may share a name
    Count counts[] = {kHandCount, kExtraCount, kDeckCount, kGraveyardCount, kBanishedCount};
    size_t piles[] = {kHand, kExtraDeck, 0, kGraveyard, kBanished};
    if (zone >= 13 && zone <= 17 && piles[zone - 13]) {
        const uint32_t* words = (const uint32_t*)(Block(side) + piles[zone - 13]);
        for (int i = 0, n = CountOf(side, counts[zone - 13]); i < n && i < 120; ++i)
            if (InstanceOf(words[i]) == instance) return CardName(Loc{side, zone, i});
    }
    return std::wstring(L"A card from ") + Where(Loc{side, zone, 0});
}

using DuelAnimFn = int(__fastcall*)(int anim, int a2, int a3, int a4);
static DuelAnimFn g_duelAnim;

// A battle position change (animation 28, a3 0) is announced after the engine has applied it. At delivery the zone
// record still holds the old face and position; it is written ~0.35 s later, with the animation (measured 0.34-0.36 s
// for manual changes, effect changes, flip summons and face-down changes). The name is taken at delivery, while the
// card is still known; the position is read from the record, as soon as it changes (or after kPositionDelayMs for the
// preview flip-back, whose record is already final). a3 1 (flipped face-up) is said at delivery.
struct PendingPosition {
    const uint8_t* slot;
    uint32_t word;  // the zone's card at delivery: a different one there now means this announcement is stale
    bool wasFaceDown;
    bool wasDefense;
    ULONGLONG dueAt;
    std::wstring card;  // "X in your monster zone 2"
};
static std::vector<PendingPosition> g_pendingPositions;  // game thread only
constexpr ULONGLONG kPositionDelayMs = 500;
static void FlushPendingPositions();

static int __fastcall DuelAnimHook(int anim, int a2, int a3, int a4) {
    if (anim != 4) Log("duel anim %d (%d, 0x%X, 0x%X, 0x%X)", anim, a2, (unsigned)a2, (unsigned)a3, (unsigned)a4);
    FlushPendingPositions();  // a finished position change is said before this animation's own event
    std::wstring say;
    switch (anim) {
    case 1:  // DuelStart
        g_inDuel = g_dealt = true;
        g_duelStartAt = GetTickCount64();
        g_turn = 0;
        g_chainBuilding = false;
        g_targetLinks.clear();
        g_pendingPositions.clear();
        g_infoId = 0;
        g_infoInstance = 0;
        g_infoCounters = 0;
        g_infoLocated = false;
        say = L"Duel start";
        break;
    case 2:  // DuelEnd: 1 local won, 2 other won, 3 draw
        say = a2 == 1 ? L"You win the duel" : a2 == 2 ? L"You lose the duel" : L"The duel is a draw";
        g_inDuel = g_dealt = false;
        g_chainBuilding = false;
        g_targetLinks.clear();
        g_pendingPositions.clear();
        g_infoId = 0;
        g_infoInstance = 0;
        g_infoCounters = 0;
        g_infoLocated = false;
        break;
    case 10:  // AttackReset
    case 13:  // Battle
    case 14:  // BattleEnd
        ClearTargetLinks(true);  // the attack arrow is gone
        break;
    case 5:  // PhaseChange: side, phase. The engine sends no TurnStart for the first turn: turns count at Draw Phases.
        g_inDuel = true;
        if (a3 == 0) say = L"Turn " + std::to_wstring(++g_turn) + L", " + (a2 & 1 ? L"opponent's turn. " : L"your turn. ");
        if (a3 >= 0 && a3 < 6) say += std::wstring(a2 & 1 ? L"Opponent's " : L"Your ") + kPhases[a3];
        break;
    case 30: {  // CardSet: side, zone
        Loc l{a2 & 1, a3, 0};
        if (a3 < 0 || a3 > 12) break;
        // A set card is face-down: only your own is named.
        std::wstring card = (a2 & 1) ? (l.zone < 5 ? L"a monster" : L"a card") : CardName(l);
        say = Does(a2, L"set") + L" " + card + L" in " + Place(l);
        break;
    }
    case 26: {  // CardMove: card | kind << 16, from, to
        if (!g_dealt) break;  // the opening hands are dealt before "Duel start"
        Loc from = Unpack((uint32_t)a3), to = Unpack((uint32_t)a4);
        if (from.zone == 15 && to.zone == 13 && (a2 >> 16) == 9) {  // a draw (kind 9; 0xB is an effect's search)
            say = to.side ? L"Opponent draws a card" : L"You draw " + CardName(to);
        } else if (from.zone == 15 && to.zone == 13) {  // added by an effect: the card is shown to both players
            say = (to.side ? L"Opponent adds " : L"You add ") + Name(CardAt(to)) + L" from the Deck to the hand";
        } else if (from.zone == 13 && to.zone <= 12) {
            // Hand to field: the summon, set or activation that follows names the card and the zone.
        } else if (IsMaterial(to)) {
            // Attached: from the field, the material events (84) named it; from a pile it is gone and can't be named.
            if (from.zone > 6)
                say = (from.side ? L"Opponent's card from " : L"Your card from ") + Place(from) + L" becomes Xyz Material in " + Where(Loc{to.side, to.zone, 0});
        } else if (IsMaterial(from)) {
            int16_t id = Known(to) ? CardAt(to) : 0;
            say = (from.side ? L"Opponent's " : L"Your ") + (id ? Name(id) : L"card") + L" is detached from " +
                  Place(Loc{from.side, from.zone, 0}) + L" and goes to " + (to.side != from.side ? Where(to) : Place(to));
        } else if (to.zone > 17) {
            // Nowhere: a token leaving the field. It is gone already, so it can't be named.
            say = (from.side ? L"Opponent's token in " : L"Your token in ") + Place(from) + L" leaves the field";
        } else {
            // The card is named from where it went (where it was is empty by now), if you may know it there.
            int16_t id = Known(to) ? CardAt(to) : 0;
            say = (from.side ? L"Opponent's " : L"Your ") + (id ? Name(id) : L"card") + L" goes from " + Place(from) +
                  L" to " + (to.side != from.side ? Where(to) : Place(to));
        }
        break;
    }
    case 19: {  // HandCardReveal: side, hand index
        Loc l{a2 & 1, 13, a3};
        int16_t id = CardAt(l);
        say = Does(a2, L"reveal") + L" " + (id ? Name(id) : L"a card") + L" from hand";
        break;
    }
    case 60:  // ShowCardInfo: card id
        if (a2 > 0) say = L"Shown: " + Name((int16_t)a2);
        break;
    case 29:  // CardChangeId: packed, card id, instance
        if (Name(CardAt((uint32_t)a2)) != Name((int16_t)a3))  // a token taking its place says nothing new
            say = Name(CardAt((uint32_t)a2)) + L" becomes " + Name((int16_t)a3);
        break;
    case 36:  // CardNegate: card, a3, instance
        say = CardName(Unpack((uint32_t)a2)) + L" is negated";
        break;
    case 38: {  // CounterChange: side | zone << 8, new count, instance
        Loc l{a2 & 1, (a2 >> 8) & 0xFF, 0};
        say = CardName(l) + L" in " + Where(l) + L" now has " + std::to_wstring(a3) + (a3 == 1 ? L" counter" : L" counters");
        break;
    }
    case 40: {  // SpellCounter/counter change: side | zone << 8, change, counter type. The new count is in the zone.
        Loc l{a2 & 1, (a2 >> 8) & 0xFF, 0};
        if (l.zone > 12 || a3 == 0) break;
        int n = a3 > 0 ? a3 : -a3, now = CounterCount(l);
        say = CardName(l) + L" in " + Where(l) + (a3 > 0 ? L" gains " : L" loses ") + std::to_wstring(n) +
              (n == 1 ? L" counter" : L" counters") + L", now has " + std::to_wstring(now) +
              (now == 1 ? L" counter" : L" counters");
        break;
    }
    case 25: {  // CursorSelect: side, zone | index << 8 (a card being picked, e.g. as a target)
        Loc l{a2 & 1, a3 & 0xFF, (a3 >> 8) & 0xFF};
        say = L"Selected: " + CardName(l) + L" in " + Where(l);
        // Record_AddSelectedTarget only stores field targets (it indexes the 24-byte zone records), so a Graveyard
        // pick is learned from its selection animation instead. The game moves the picked card to the top of the
        // pile, which is the visible cue both players get; LocateTarget finds it again by instance.
        if (g_chainBuilding && l.zone == 16 && g_lastActivationId && g_lastActivationInstance && Known(l)) {
            int16_t targetId = CardAt(l);
            int targetInstance = InstanceOf(WordAt(l));
            if (targetId && targetInstance) {
                AddTargetLink(g_lastActivation, g_lastActivationId, g_lastActivationInstance, l, targetId,
                              targetInstance, false, false, true);
                Log("target link: %s (%d) targets %s (%d)", ToUtf8(Name(g_lastActivationId)).c_str(),
                    g_lastActivationInstance, ToUtf8(Name(targetId)).c_str(), targetInstance);
            }
        }
        break;
    }
    case 27:  // CardSwap: card A, card B
        say = CardName(Unpack((uint32_t)a2)) + L" and " + CardName(Unpack((uint32_t)a3)) + L" switch places";
        break;
    case 44: case 47: case 50: case 83: case 88:  // material Clear: the picks are undone
        g_marked.clear();
        break;
    case 43: case 46: case 49: case 82: case 87:    // material Mark (picked): side, zone, instance
    case 45: case 48: case 51: case 84: case 89: {  // material Play (used): the same
        bool mark = anim == 43 || anim == 46 || anim == 49 || anim == 82 || anim == 87;
        // Marks are re-sent while the summon plays out: each picked card is said once, until a Clear or Play.
        std::vector<int64_t>& marked = g_marked;
        int64_t markKey = (int64_t)(a2 & 1) | (int64_t)a3 << 1 | (int64_t)(uint32_t)a4 << 8;
        if (mark && std::find(marked.begin(), marked.end(), markKey) != marked.end()) break;
        if (mark) marked.push_back(markKey);
        else marked.clear();
        int kind = anim == 43 || anim == 45 ? 0 : anim <= 48 ? 1 : anim <= 51 ? 2 : anim <= 84 ? 3 : 4;
        static const wchar_t* const kKinds[] = {L"Tribute", L"Fusion Material", L"Synchro Material", L"Xyz Material", L"Link Material"};
        std::wstring card = MaterialName(a2 & 1, a3, a4 & 0xFFFF);
        if (mark) say = card + L" selected as " + kKinds[kind];
        else say = kind == 0 ? card + L" is tributed" : card + L" is used as " + kKinds[kind];
        break;
    }
    case 61:  // Coin: card ref, card id, bit 0 result
        say = std::wstring(L"Coin toss: ") + ((a4 & 1) ? L"heads" : L"tails");
        break;
    case 62:  // Dice: side, roll
        say = Does(a2, L"roll") + L" a " + std::to_wstring(a3);
        break;
    case 21:  // DeckShuffle: side
        say = (a2 & 1) ? L"Opponent's Deck is shuffled" : L"Your Deck is shuffled";
        break;
    case 28: {  // Face or position change: card, a3 (Arefu calls it CardReturn; seen for flips, flip summons,
                // manual and effect battle position changes, and face-down changes).
        // a3 1: flipped face-up (the record still says face-down; spell/trap flips are followed by their activation):
        // said now. a3 0: the record still holds the old face and/or position and is written ~0.35 s later, with the
        // animation, so the position is said then (FlushPendingPositions), not here.
        Loc l = Unpack((uint32_t)a2);
        const uint8_t* slot = FieldSlot(l);
        if (!slot || l.zone > 6) break;
        if (a3 == 1) {
            say = Name(CardAt(l)) + L" in " + Where(l) + L" is flipped face-up";
            break;
        }
        g_pendingPositions.push_back({slot, *(const uint32_t*)slot, FaceDown(slot), (slot[6] & 1) != 0,
                                      GetTickCount64() + kPositionDelayMs,
                                      CardName(l, L"A face-down monster") + L" in " + Where(l)});
        break;
    }
    case 15:  // LP_Set: side, LP (8000 at the start; also when a tutorial sets the duel up again)
        g_lp[a2 & 1] = a3;
        g_dealt = false;  // the hands dealt next come before "Duel start"
        break;
    case 16:  // LP_Change: side, delta, a4 0x101 then 0x100 for the same change. Sent before the LP is applied.
        if (a4 & 1) {
            g_lp[a2 & 1] += a3;
            say = Does(a2, a3 < 0 ? L"lose" : L"gain") + L" " + std::to_wstring(std::abs(a3)) +
                  L" LP, now " + std::to_wstring(g_lp[a2 & 1] > 0 ? g_lp[a2 & 1] : 0);
        }
        break;
    case 35: {  // CardActivate: card, a3, card id. Which card and from where (a zone, the hand, the Graveyard).
        Loc l = Unpack((uint32_t)a2);
        int16_t id = (int16_t)(a3 & 0x3FFF);  // a3 is the card id, a4 its location again
        if (id <= 0) id = CardAt(l);
        g_chainBuilding = true;
        g_lastActivation = l;
        g_lastActivationId = id;
        g_lastActivationInstance = InstanceOf(WordAt(l));
        g_lastActivationAt = GetTickCount64();
        say = Does(l.side, L"activate") + L" " + Name(id) + (l.zone <= 12 ? L" in " : L" from ") + Place(l);
        break;
    }
    case 57: {  // SummonNormal: packed, a3 (not the card id; the summoned card is face-up in its zone by now)
        Loc l = Unpack((uint32_t)a2);
        say = Does(l.side, L"summon") + L" " + CardName(l) + L" in " + Place(l);
        break;
    }
    case 58: {  // SummonSpecial: packed, instance
        Loc l = Unpack((uint32_t)a2);
        say = Does(l.side, L"special summon") + L" " + CardName(l) + L" in " + Place(l);
        break;
    }
    case 12:  // AttackDeclare: attacker side | zone << 8, target side, target zone (< 0 cancelled, >= 7 direct)
        ClearTargetLinks(true);  // a declaration replaces the previous attack arrow
        if (a4 >= 0 && g_state) {
            Loc attacker{a2 & 0xFF & 1, (a2 >> 8) & 0xFF, 0}, target{a3 & 1, a4, 0};
            say = CardName(attacker, L"A monster") + L" in " + Where(attacker) +
                  (a4 >= 7 ? std::wstring(L" attacks directly") : L" attacks " + CardName(target, L"a face-down monster") + L" in " + Where(target));
            if (FieldSlot(attacker)) {
                uint32_t attackerWord = WordAt(attacker);
                if (IdOf(attackerWord)) {
                    if (a4 >= 7) {
                        AddTargetLink(attacker, IdOf(attackerWord), InstanceOf(attackerWord), Loc{}, 0, 0, true, true);
                    } else if (a4 < 7 && FieldSlot(target)) {
                        uint32_t targetWord = WordAt(target);
                        if (IdOf(targetWord))
                            AddTargetLink(attacker, IdOf(attackerWord), InstanceOf(attackerWord), target, IdOf(targetWord),
                                          InstanceOf(targetWord), true);
                    }
                }
            }
        }
        break;
    case 53:  // ChainResolve: side, a3, chain length in the low 16 bits
        if ((a4 & 0xFFFF) > 1) say = L"Chain of " + std::to_wstring(a4 & 0xFFFF) + L" resolves";
        g_chainBuilding = false;
        ClearTargetLinks(false);  // the effect arrows are gone; attack links last until the battle ends
        break;
    case 6:  // TurnStart: the "Turn Change" banner; the Draw Phase announcement says the turn
        MenuSpokeElsewhere(L"Turn Change");
        break;
    case 56:  // SelectOption: a list or option to pick from opens
        g_listAt = GetTickCount64();
        if (g_cursor) g_listCursor = *g_cursor;
        g_lastPanelKey = g_lastSaidPanelKey = ~0u;  // its first card is said even if the panel just showed it
        break;
    case 55:  // Message: kind, a3, a4. (4, 1, 0) is sent constantly with nothing shown.
        if (a2 != 4 || a4 != 0) MenuExpectMessage();  // a box (Ok, or Yes/No) follows
        break;
    }
    int result = g_duelAnim(anim, a2, a3, a4);
    if (!say.empty()) {
        Log("duel say: %s", ToUtf8(say).c_str());
        MenuSpokeElsewhere(say);  // the phase banner's text then isn't read again as news
        Speak(ToUtf8(say).c_str(), false);  // queued: events follow each other
    }
    return result;
}

// Says the pending battle position changes once the engine has written the new record. Called before each animation
// and every duel frame: the record is only written once the animation finishes, so it cannot be read at delivery.
// The delay is a fallback for the preview flip-back, whose record is already final and never changes.
static void FlushPendingPositions() {
    if (g_pendingPositions.empty()) return;
    ULONGLONG now = GetTickCount64();
    for (size_t i = 0; i < g_pendingPositions.size();) {
        const PendingPosition& p = g_pendingPositions[i];
        if (*(const uint32_t*)p.slot != p.word) {  // the card left the zone: the change is not this announcement's
            g_pendingPositions.erase(g_pendingPositions.begin() + i);
            continue;
        }
        bool defense = (p.slot[6] & 1) != 0;
        bool written = defense != p.wasDefense || FaceDown(p.slot) != p.wasFaceDown;
        if (!written && now < p.dueAt) {
            ++i;
            continue;
        }
        std::wstring text = p.card;
        if (p.wasFaceDown && !FaceDown(p.slot))  // a flip summon: the card is face-up now
            text += L" is flipped face-up";
        else
            text += std::wstring(L" is now in ") + PositionName(p.slot) + L" position";
        Log("duel say: %s", ToUtf8(text).c_str());
        MenuSpokeElsewhere(text);
        Speak(ToUtf8(text).c_str(), false);
        g_pendingPositions.erase(g_pendingPositions.begin() + i);
    }
}

// Rock-paper-scissors (YGO_FRONT::Janken): the hands are pictures. Each player has a 0x24-byte record at
// +0xE00 + side * 0x24 whose int at +4 is the hand: 0 rock, 1 scissors, 2 paper (the order of the sprite name
// table at 0x140A573C0). The local hand is said when
// it changes. The choosing state is 5 (state at +0xE78), whose update is 0x1407B3CB0.
using JankenUpdateFn = void(__fastcall*)(uint8_t* janken);
static JankenUpdateFn g_jankenChoose;
static void __fastcall JankenChooseHook(uint8_t* janken) {
    g_jankenChoose(janken);
    static const uint8_t* lastJanken;  // game thread only
    static int lastHand = -1;
    int hand = *(const int*)(janken + 0xE00 + 4);
    if (janken == lastJanken && hand == lastHand) return;
    lastJanken = janken;
    lastHand = hand;
    static const wchar_t* const kHands[] = {L"Rock", L"Scissors", L"Paper"};
    if (hand >= 0 && hand < 3) Say(kHands[hand], true);
}

// What I reads for a card: name, summary, text. A face-up monster on the field uses the engine's current values
// first and says the printed value after each one that changed.
static void SetCardInfo(int16_t id, const Loc* where = nullptr) {
    std::wstring printedName = Name(id);
    std::wstring name = printedName;
    CardCurrentValues current;
    bool hasCurrent = false;
    if (where) {
        const uint8_t* slot = FieldSlot(*where);
        if (slot && where->zone <= 6 && !IsMaterial(*where) && Known(*where) && !FaceDown(slot)) {
            if (int atk, def; CurrentStats(where->side, where->zone, atk, def)) {
                current.atk = atk;
                current.def = def;
                hasCurrent = true;
            }
            if (FieldValues values; EffectiveValues(where->side, where->zone, values)) {
                current.attributeMask = values.attributeMask;
                current.type = values.type;
                current.level = values.level;
                hasCurrent = true;
                if (values.code > 0) {
                    std::wstring changed = GameCardName((int16_t)values.code);
                    if (!changed.empty() && changed != printedName) name = changed + L" (original " + printedName + L")";
                }
            }
        } else if (where->zone == 13 && Known(*where)) {  // hand: Level markers apply there too
            if (int level = HandLevel(where->side, InstanceOf(WordAt(*where))); level > 0) {
                current.level = level;
                hasCurrent = true;
            }
        } else if (where->zone == 16) {  // Graveyard: the game's name proxies (Harpie Queen -> Harpie Lady)
            if (int proxy = ProxyCardId(id); proxy > 0) {
                std::wstring changed = GameCardName((int16_t)proxy);
                if (!changed.empty() && changed != printedName) name = changed + L" (original " + printedName + L")";
            }
        }
    }
    std::wstring infoName = name;
    if (where && where->zone <= 12)
        if (int counters = CounterCount(*where); counters > 0)
            infoName += L", " + std::to_wstring(counters) + (counters == 1 ? L" counter" : L" counters");
    std::wstring summary = hasCurrent ? CardSummary(id, current) : CardSummary(id);
    MenuSetCardInfo(BuildCardInfo(infoName, summary, GameCardText(id)));
    MenuSuppressLive(printedName);  // the details panel's own text would repeat it
    g_infoId = id;
    g_infoLocated = where != nullptr;
    g_infoInstance = where && where->zone <= 12 ? InstanceOf(WordAt(*where)) : 0;
    g_infoCounters = where && where->zone <= 12 ? CounterCount(*where) : 0;
    if (where) g_infoWhere = *where;
}

// I's info for a field card can go stale when its counters change without the cursor moving. Once a frame, put
// the count back into I's buffer when the card is still the one there.
static void RefreshCardInfoCounters() {
    if (!g_infoLocated || g_infoId <= 0 || g_infoWhere.zone > 12 || IsMaterial(g_infoWhere) || MenuCardInfoEmpty()) return;
    if (InstanceOf(WordAt(g_infoWhere)) != g_infoInstance) return;  // another card is in that zone now
    if (CounterCount(g_infoWhere) != g_infoCounters) SetCardInfo(g_infoId, &g_infoWhere);
}

// A located card as the cursor names it: "Polymerization, your hand, 3 of 5", "Face-down monster, the opponent's
// monster zone 2", "Neos, attack, your monster zone 1".
static std::wstring DescribeCard(Loc l, int16_t id) {
    if (!Known(l)) {
        if (l.zone == 13) return L"Card " + std::to_wstring(l.index + 1) + L" of " + std::to_wstring(CountOf(l.side, kHandCount)) + L", " + Where(l);
        return std::wstring(l.zone < 5 ? L"Face-down monster" : L"Set card") + L", " + Where(l);
    }
    std::wstring say = Name(id);
    if (int counters = CounterCount(l); counters > 0)
        say += L", " + std::to_wstring(counters) + (counters == 1 ? L" counter" : L" counters");
    if (const uint8_t* slot = FieldSlot(l)) {
        if (l.zone <= 6) say += std::wstring(L", ") + PositionName(slot);
        else if (FaceDown(slot)) say += L", set";
    }
    say += L", " + Where(l);
    if (Loc holder; AttachedToMonster(l, holder))
        say += L", equipped to " + CardName(holder, L"a face-down monster") + L" in " + Where(holder);
    if (InPendulumZone(l)) {
        std::wstring summary = CardSummary(id);
        say += L", Scale " + std::to_wstring(_wtoi(summary.c_str() + summary.find(L"Scale ") + 6));
    }
    if (l.zone <= 6 && FieldSlot(l))
        if (std::wstring stats = Stats(l.side, l.zone, id); !stats.empty()) say += L", " + stats;
    if (l.zone == 13) say += L", " + std::to_wstring(l.index + 1) + L" of " + std::to_wstring(CountOf(l.side, kHandCount));
    return say;
}

// The duel cursor (the pointing hand): 0x14278EE78 holds where it is, packed like animation locations. Every move
// (keys, the engine pointing at a card) ends in 0x140773660, hooked here. Moves the player makes are spoken: the
// card, or the place and what is there (an empty zone, a pile's count).

// What is under the cursor, "Your Deck, 35 cards". id: the card there (0 for none or the Deck).
static std::wstring CursorText(Loc l, int16_t& id) {
    id = l.zone == 15 ? 0 : CardAt(l);
    Loc shown = l;
    std::wstring say;
    auto pile = [&](Count c) {
        int n = CountOf(l.side, c);
        say = Where(l) + L", " + (n ? std::to_wstring(n) + (n == 1 ? L" card" : L" cards") : L"empty");
        if (n && l.zone >= 16) {  // the Graveyard and banishment are face-up: name the top (last added) card
            shown = Loc{l.side, l.zone, n - 1};
            id = CardAt(shown);
            say += L", top " + Name(id);
        }
    };
    switch (l.zone) {
    case 14: pile(kExtraCount); break;
    case 15: pile(kDeckCount); break;
    case 16: pile(kGraveyardCount); break;
    case 17: pile(kBanishedCount); break;
    default:
        if (!id) say = Where(l) + L", empty";
        else say = DescribeCard(l, id);
    }
    if (id) {
        std::wstring links = TargetLinksText(shown, InstanceOf(WordAt(shown)));
        if (!links.empty()) say += L", " + links;
    }
    say[0] = towupper(say[0]);  // "Your Deck", not "your Deck"
    return say;
}

std::wstring DuelCursorText(const std::wstring& prompt) {
    if (!g_cursor || !InDuel()) return L"";
    // A summoned card's position ("Select the battle position of the card.") is asked about the card in the panel,
    // not the cursor's: a Pendulum Summon asks once per card.
    if (int16_t id = g_panelId; id > 0 && prompt.find(L"battle position of the card") != std::wstring::npos) {
        std::wstring summary = CardSummary(id);
        size_t atAtk = summary.find(L"ATK ");
        return Name(id) + (atAtk != std::wstring::npos ? L", " + summary.substr(atAtk) : L"");
    }
    if (GetTickCount64() - g_listAt < 2000) return L"";  // a list to pick from is open: the field cursor isn't in use
    Loc l = ResolveCursorZone(Unpack(*g_cursor));
    if (l.zone > 17) return L"";
    int16_t id;
    std::wstring text = CursorText(l, id);
    // Only where the prompt is about the cursor's place: a zone to put a card in (an empty field zone), the card
    // it names ("Select [Elemental HERO Clayman] from your hand"), a card to activate or a target.
    bool emptyZone = l.zone <= 12 && !id && (prompt.find(L"position") != std::wstring::npos || prompt.find(L"zone") != std::wstring::npos);
    bool named = id && prompt.find(Name(id)) != std::wstring::npos;
    bool activate = prompt.find(L"to activate") != std::wstring::npos || prompt.find(L"target") != std::wstring::npos;
    return emptyZone || named || activate ? text : L"";
}

using CursorMovedFn = void(__fastcall*)();
static CursorMovedFn g_cursorMoved;
static void __fastcall CursorMovedHook() {
    g_cursorMoved();
    if (g_cursor && *g_cursor != g_listCursor) g_listCursor = 0xFFFF;
    // Only moves from a key the player pressed in the duel: the engine points on its own (see ShowCardHook), and the
    // cursor appears at the start right after the key that closed the intro.
    ULONGLONG keyAt = MenuLastGameKeyAt();
    if (!InDuel() || GetTickCount64() - keyAt > 1000 || keyAt < g_duelStartAt) return;
    Loc l = ResolveCursorZone(Unpack(*g_cursor));
    if (l.zone > 17) return;
    int16_t id;
    std::wstring say = CursorText(l, id);
    uint32_t key = (uint32_t)*g_cursor << 16 | (uint16_t)id;
    if (key == g_lastCursorKey) return;
    g_lastCursorKey = key;
    if (id && Known(l)) SetCardInfo(id, &l);
    Say(say, true);
}

// The card details panel (widget_CardDetailsDuel) is given a card through 0x1408866B0(widget, info): info +6 the
// card id (-1 none), +8 its location packed as in the animations (zone 18: no location, e.g. a card in a list).
// This covers cards shown away from the player's cursor: the engine pointing at what the opponent uses, and lists
// to pick from.
using ShowCardFn = void(__fastcall*)(void* widget, const uint8_t* info);
static ShowCardFn g_showCard;
static void __fastcall ShowCardHook(void* widget, const uint8_t* info) {
    g_showCard(widget, info);
    uint16_t ref = *(const uint16_t*)(info + 8);
    int16_t id = *(const int16_t*)(info + 6);
    uint32_t key = (uint32_t)ref << 16 | (uint16_t)id;
    if (id > 0) g_panelId = id;
    Loc l = Unpack(ref);
    bool located = l.zone <= 17 && g_state;
    bool material = located && IsMaterial(l);  // in a list of an Xyz Monster's materials (Show Card List, detaching)
    bool onField = located && l.zone <= 12 && !material;
    // The panel shows the card's face, so it is known, except a face-down card on the field (the panel shows it to
    // its owner only). Refill I's info before the repeat check when focus moved off the card (a list's Close button,
    // its Sort popup) and cleared g_cardInfo while the panel kept showing the same card. A buffer the cursor filled
    // is left alone.
    bool allowed = id > 0 && (!onField || Known(l));
    if (id > 0) {
        g_panelInfoId = id;
        g_panelInfoAllowed = allowed;
    } else {
        g_panelInfoId = 0;
        g_panelInfoAllowed = false;
    }
    bool repeat = key == g_lastPanelKey;
    if (allowed && (!repeat || MenuCardInfoEmpty())) SetCardInfo(id, located ? &l : nullptr);
    if (repeat || id <= 0) return;
    g_lastPanelKey = key;
    // A card on the field is the cursor's or an event's to say (the engine points at what is activated, attacks or
    // is picked as material). Spoken here: cards in lists to pick from (from a pile, the Deck, the Extra Deck) as
    // the player moves through them or as the list opens (anim 56), and cards with no place (a token being made).
    ULONGLONG now = GetTickCount64();
    bool asked = now - MenuLastGameKeyAt() < 1000 || now - g_listAt < 2000;
    // The card on the pile under the cursor, which the cursor said; with that pile's list open, the list's first card.
    bool listOpen = g_cursor && *g_cursor == g_listCursor;
    bool atCursor = g_cursor && !listOpen && (ref & 0x3FFF) == (*g_cursor & 0x3FFF);  // 0x4000: card ref flag
    // The hand is the cursor's too (the panel re-shows hand cards as they are picked as materials), except in a list
    // to pick from (a Pendulum Summon's hand list), where the cursor stays on the field.
    if (onField || (l.zone == 13 && !listOpen) || (located && (!asked || atCursor)) || key == g_lastSaidPanelKey) return;
    g_lastSaidPanelKey = key;
    if (material) Say(Name(id) + L", Xyz Material of " + Where(Loc{l.side, l.zone, 0}), true);
    else Say(located ? Name(id) + L", " + Where(l) : Name(id), true);
}

// "Use which effect of X?" (YGO_FRONT::DUEL_DIALOG_SELECT_EFFECT): tabs "Choice 1".."Choice N" over one description
// box, and a "not allowed" picture on choices that can't be used. Its setup, 0x14077B280(dialog, a2, a3), leaves
// the tab list at +0x258/+0x260 (0x70 bytes each), a can-use flag per choice at +0x2F8 + i (also bit i of +0x2E0,
// which OK checks before accepting the choice), and each choice's
// description as a std::wstring at +0x300 + i * 0x20. The spoken description gets the choice's number and
// availability from these.
using EffectDialogSetupFn = void(__fastcall*)(uint8_t* dialog, void* a2, char a3);
static EffectDialogSetupFn g_effectDialogSetup;
static std::atomic<uint8_t*> g_effectDialog;
static void** g_effectDialogVTable;
static void __fastcall EffectDialogSetupHook(uint8_t* dialog, void* a2, char a3) {
    g_effectDialogSetup(dialog, a2, a3);
    g_effectDialog = dialog;
}

// The choices' descriptions and flags, read under SEH: the dialog may be closed and freed meanwhile.
struct EffectChoices {
    int count = 0;
    bool usable[8];
    wchar_t text[8][256];
};
static bool ReadEffectChoices(const uint8_t* dialog, EffectChoices& out) {
    __try {
        if (*(void* const*)dialog != g_effectDialogVTable) return false;
        int64_t count = (*(const int64_t*)(dialog + 0x260) - *(const int64_t*)(dialog + 0x258)) / 0x70;
        if (count <= 0 || count > 8) return false;
        out.count = (int)count;
        for (int i = 0; i < out.count; ++i) {
            out.usable[i] = dialog[0x2F8 + i] != 0;
            const uint8_t* s = dialog + 0x300 + i * 0x20;  // MSVC std::wstring: buffer or pointer, size, capacity
            size_t size = *(const size_t*)(s + 0x10), capacity = *(const size_t*)(s + 0x18);
            const wchar_t* chars = capacity > 7 ? *(const wchar_t* const*)s : (const wchar_t*)s;
            size_t n = size < 255 ? size : 255;
            memcpy(out.text[i], chars, n * sizeof(wchar_t));
            out.text[i][n] = 0;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::wstring DuelAnnotate(const std::wstring& text) {
    uint8_t* dialog = g_effectDialog;
    EffectChoices choices;
    if (!dialog || !g_effectDialogVTable || !ReadEffectChoices(dialog, choices)) return text;
    for (int i = 0; i < choices.count; ++i) {
        std::wstring description = CleanForSpeech(choices.text[i]);
        size_t at = description.empty() ? std::wstring::npos : text.find(description);
        if (at == std::wstring::npos) continue;
        std::wstring label = L"Choice " + std::to_wstring(i + 1) + L" of " + std::to_wstring(choices.count) +
                             (choices.usable[i] ? L": " : L", not available: ");
        return text.substr(0, at) + label + text.substr(at);
    }
    return text;
}

// Leaving a duel without a result (Pause menu > Exit Game) sends no DuelEnd, and the duel's objects outlive it.
// ExGameDuel::OnDispatch (vtable slot 5, 0x1407EBA30) runs every frame of a duel: a duel whose dispatch stopped
// is over.
// Lists to pick cards from (YGO_FRONT::DUEL_CARD_LIST_INFO) hold their Sort window at +0x3D0, which menu.cpp sees
// shown every frame. +0xD38: the number of cards; +0xD40: 0x10 bytes per card, whose dword at +8 has the card id in
// the low 14 bits and its place in the selection order (1, 2, ...; 0 not selected) from bit 16. Deselecting renumbers
// the rest. Checked every duel frame; picking a card said nothing (only a small counter is drawn).
static void** g_cardListVTable;
static std::atomic<uint8_t*> g_cardList;
static ULONGLONG g_cardListAt;  // when the list's Sort window was last shown
void DuelSortWindowShown(const void* sortWindow) {
    g_cardList = (uint8_t*)sortWindow - 0x3D0;
    g_cardListAt = GetTickCount64();
}

constexpr int kMaxListCards = 120;
static int ReadListWords(const uint8_t* list, uint32_t* words) {
    __try {
        if (*(void* const*)list != g_cardListVTable) return -1;
        int n = *(const int*)(list + 0xD38);
        if (n < 0 || n > kMaxListCards) return -1;
        for (int i = 0; i < n; ++i) words[i] = *(const uint32_t*)(list + 0xD40 + i * 0x10 + 8);
        return n;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// A card list's details panel is given a row when the list opens or the row changes, not again after focus moves to
// its Close button, Sort popup or OK button. So ShowCardHook cannot refill I for a one-card list whose panel keeps
// showing that card: the game never calls it with that card again. Put the panel's card back here while it is one of
// the list's visible cards (never a stale card from another screen) and the menu has cleared I's buffer.
static void RestoreListCardInfo(int n, const uint32_t* words) {
    if (n <= 0 || g_panelInfoId <= 0 || !g_panelInfoAllowed || !MenuCardInfoEmpty()) return;
    for (int i = 0; i < n; ++i) {
        if (IdOf(words[i]) == g_panelInfoId) {
            SetCardInfo(g_panelInfoId);
            return;
        }
    }
}

static void CheckListSelection() {
    static uint32_t last[kMaxListCards];  // game thread only
    static int lastCount = -1;
    static ULONGLONG lastOpenAt, pendingAt;
    static std::wstring pending;
    uint8_t* list = g_cardList;
    uint32_t words[kMaxListCards];
    int n = list && g_cardListVTable && GetTickCount64() - g_cardListAt < 500 ? ReadListWords(list, words) : -1;
    bool fresh = n != lastCount || lastOpenAt != g_listAt;  // a new list: its cards aren't picks
    for (int i = 0; i < n && !fresh; ++i) fresh = (words[i] & 0x3FFF) != (last[i] & 0x3FFF);
    if (n > 0 && !fresh) {
        std::wstring say;
        int selected = 0;
        for (int i = 0; i < n; ++i) {
            selected += (words[i] >> 16) != 0;
            bool now = (words[i] >> 16) != 0, before = (last[i] >> 16) != 0;
            if (now != before) say = Name(IdOf(words[i])) + (now ? L" selected" : L" deselected");
        }
        if (!say.empty()) {
            if (selected > 1) say += L", " + std::to_wstring(selected) + L" selected";
            pending = say;
            pendingAt = GetTickCount64();
        }
    }
    // Said a moment later, queued: the same key often lights the list's OK button, whose speech interrupts.
    if (!pending.empty() && GetTickCount64() - pendingAt >= 150) {
        Say(pending, false);
        pending.clear();
    }
    RestoreListCardInfo(n, words);
    lastCount = n;
    lastOpenAt = g_listAt;
    for (int i = 0; i < n; ++i) last[i] = words[i];
}

// Effect targets are added through Record_AddSelectedTarget(record, side, zone). The record's word 11 is the
// activated card's instance; the chain-building flag keeps target picks made while an effect resolves from being
// mistaken for arrows. If a record does not carry the instance, the activation that just happened is the source.
using AddSelectedTargetFn = void(__fastcall*)(uint8_t* record, int side, int zone);
static AddSelectedTargetFn g_addSelectedTarget;
static void __fastcall AddSelectedTargetHook(uint8_t* record, int side, int zone) {
    g_addSelectedTarget(record, side, zone);
    if (!g_chainBuilding || !InDuel() || !record || zone < 0 || zone > 12) return;
    Loc source{};
    int instance = *(const uint16_t*)(record + 0x16);
    bool found = instance != 0 && FindInstance(instance, source);
    if (!found && GetTickCount64() - g_lastActivationAt < 10000 &&
        (*(const uint16_t*)record & 0x3FFF) == (g_lastActivationId & 0x3FFF) && FieldSlot(g_lastActivation)) {
        source = g_lastActivation;
        instance = g_lastActivationInstance;
        found = true;
    }
    if (!found || source.zone < 0 || source.zone > 12) return;
    int16_t sourceId = CardAt(source);
    Loc target{side & 1, zone, 0};
    int16_t targetId = CardAt(target);
    if (!sourceId || !targetId) return;
    int sourceInstance = InstanceOf(WordAt(source)), targetInstance = InstanceOf(WordAt(target));
    AddTargetLink(source, sourceId, sourceInstance, target, targetId, targetInstance, false, false, Known(source));
    Log("target link: %s (%d) targets %s (%d)", ToUtf8(Name(sourceId)).c_str(), sourceInstance,
        ToUtf8(Name(targetId)).c_str(), targetInstance);
}

using DuelDispatchFn = void(__fastcall*)(void* game, double dt);
static DuelDispatchFn g_duelDispatch;
static void __fastcall DuelDispatchHook(void* game, double dt) {
    g_duelFrameAt = GetTickCount64();
    g_duelDispatch(game, dt);
    CheckListSelection();
    FlushPendingPositions();
    RefreshCardInfoCounters();
}


bool DuelHooksInstall() {
    if (uint8_t* get = FindInGame("Get_EffectiveAtk",
            "48 83 EC 68 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 58 45 33 C9 C7 44 24 20 00 00 00 00 4C 8D 44 24 30 "
            "E8 ?? ?? ?? ?? 8B 44 24 34"))
        g_calcStats = (CalcStatsFn)(get + 0x23 + 5 + *(const int32_t*)(get + 0x24));  // its call
    g_zoneCounter = (ZoneCounterFn)FindInGame("ZoneCounterCount",
        "48 89 5C 24 08 57 48 83 EC 20 48 63 DA 8B F9 8B D3 41 83 F8 2E");
    if (uint8_t* fn = FindInGame("Get_CounterMax",
            "48 89 5C 24 08 48 89 7C 24 10 33 FF 48 8D 1D ?? ?? ?? ?? 44 8B DF 44 8B D1 41 B9 0F 00 00 00"))
        g_counterMax = (CounterMaxFn)fn;
    if (uint8_t* fn = FindInGame("Get_EffectiveRace",
            "40 53 55 56 57 41 54 41 55 41 57 48 81 EC 90 00 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 80 00 00 "
            "00 8B C1 4C 63 E2 83 E0 01 44 89 44 24"))
        g_effectiveRace = (EffectiveRaceFn)fn;
    if (uint8_t* fn = FindInGame("Get_EffectiveLevel",
            "4C 8B DC 49 89 5B 18 55 56 57 41 54 41 55 41 56 41 57 48 81 EC 10 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 "
            "48 89 84 24 08 01 00 00 8B C1 4C 63 FA"))
        g_effectiveLevel = (EffectiveLevelFn)fn;
    if (uint8_t* fn = FindInGame("Get_AttributeMask",
            "48 89 5C 24 18 48 89 74 24 20 57 48 83 EC 30 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 28 48 63 F2 4C 8D "
            "44 24 20 8B D6 8B F9"))
        g_attributeMask = (AttributeMaskFn)fn;
    if (uint8_t* fn = FindInGame("Get_CardCodeAtZone",
            "89 54 24 10 89 4C 24 08 53 41 54 41 55 41 56 41 57 48 83 EC 30 8B C1 4C 63 FA 83 E0 01 4C 8D 2D ?? ?? ?? "
            "?? 4C 69 C8 94 0D 00 00 4F 8D 04 7F"))
        g_cardCodeAtZone = (CardCodeAtZoneFn)fn;
    if (uint8_t* fn = FindInGame("Get_CardLevelInHand",
            "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 41 54 41 56 48 83 EC 20 48 63 EA 4C 8D 25"))
        g_cardLevelInHand = (CardLevelInHandFn)fn;
    if (uint8_t* fn = FindInGame("Get_ProxyCardId",
            "81 F9 E0 31 00 00 0F 8F D4 00 00 00 0F 84 C8 00 00 00 81 F9 F8 2B 00 00"))
        g_proxyCardId = (ProxyCardIdFn)fn;
    if (uint8_t* fn = FindInGame("Get_AttachedToZone",
            "48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 20 44 8B DA 48 8D 35 ?? ?? ?? ?? 8B D9 33 FF 0F 1F 00 45 33 D2"))
        g_attachedTo = (AttachedToFn)fn;
    if (void** vt = FindVTable(".?AVExGameDuel@@");
        vt && MH_CreateHook(vt[5], (void*)&DuelDispatchHook, (void**)&g_duelDispatch) == MH_OK)
        MH_EnableHook(vt[5]);
    else Log("Could not hook ExGameDuel::OnDispatch");
    // A struct in this build (.?AU); the class name (.?AV) is the fallback, so the found one is tried first.
    g_cardListVTable = FindVTable(".?AUDUEL_CARD_LIST_INFO@YGO_FRONT@@");
    g_effectDialogVTable = FindVTable(".?AUDUEL_DIALOG_SELECT_EFFECT@YGO_FRONT@@");
    if (!g_effectDialogVTable) g_effectDialogVTable = FindVTable(".?AVDUEL_DIALOG_SELECT_EFFECT@YGO_FRONT@@");
    if (!g_effectDialogVTable) Log("No vtable for DUEL_DIALOG_SELECT_EFFECT");
    if (void* setup = FindInGame("DUEL_DIALOG_SELECT_EFFECT::Setup",
            "40 55 53 56 57 41 55 41 57 48 8D AC 24 68 FF FF FF 48 81 EC 98 01 00 00 0F 29 B4 24 80 01 00 00 48 8B 05 "
            "?? ?? ?? ?? 48 33 C4 48 89 45 50 0F 57 F6 44 88 44 24 51");
        setup && MH_CreateHook(setup, (void*)&EffectDialogSetupHook, (void**)&g_effectDialogSetup) == MH_OK)
        MH_EnableHook(setup);
    void* show = FindInGame("CardDetailsDuel::ShowCard",
        "40 55 56 57 41 56 41 57 48 83 EC 60 48 C7 44 24 20 FE FF FF FF 48 89 9C 24 A0 00 00 00 0F 29 74 24 50");
    if (show && MH_CreateHook(show, (void*)&ShowCardHook, (void**)&g_showCard) == MH_OK) MH_EnableHook(show);
    if (uint8_t* addTarget = FindInGame("Record_AddSelectedTarget",
            "48 89 5C 24 18 48 89 6C 24 20 56 57 41 54 41 55 41 56 48 83 EC 20 0F B7 41 1C 8B EA 4D 63 E0 48 8B "
            "F9 66 83 F8 05 73 11 45 33 C9")) {
        if (MH_CreateHook(addTarget, (void*)&AddSelectedTargetHook, (void**)&g_addSelectedTarget) == MH_OK)
            MH_EnableHook(addTarget);
        else Log("Could not hook Record_AddSelectedTarget");
    }
    if (uint8_t* moved = FindInGame("DuelCursor::Moved",
            "40 57 48 83 EC 60 48 C7 44 24 30 FE FF FF FF 48 89 5C 24 70 0F 29 74 24 50 48 8B 05 ?? ?? ?? ?? 48 33 C4 "
            "48 89 44 24 40 48 8D 54 24 38 48 8D 0D ?? ?? ?? ?? E8")) {
        g_cursor = (const uint16_t*)(moved + 0x2D + 7 + *(const int32_t*)(moved + 0x2D + 3));  // lea rcx, cursor
        if (MH_CreateHook(moved, (void*)&CursorMovedHook, (void**)&g_cursorMoved) == MH_OK) MH_EnableHook(moved);
    }
    void* choose = FindInGame("Janken::Choose", "4C 8B DC 57 48 81 EC 80 00 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 50 80 B9 90 0E 00 00 00");
    if (choose && MH_CreateHook(choose, (void*)&JankenChooseHook, (void**)&g_jankenChoose) == MH_OK) MH_EnableHook(choose);
    if (uint8_t* at = FindInGame("PlayerState",
            "48 8D 2D ?? ?? ?? ?? 0F 1F 00 8B C6 83 E0 01 48 69 C8 94 0D 00 00 0F B7 05 ?? ?? ?? ??")) {
        g_state = at + 7 + *(const int32_t*)(at + 3);
    }
    void* anim = FindInGame("Draw_DuelAnimationFromId",
        "40 53 55 56 57 41 56 48 83 EC 60 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 30 8B 05 ?? ?? ?? ??");
    if (!anim || MH_CreateHook(anim, (void*)&DuelAnimHook, (void**)&g_duelAnim) != MH_OK || MH_EnableHook(anim) != MH_OK) {
        Log("Could not hook Draw_DuelAnimationFromId");
        return false;
    }
    return g_state != nullptr;
}
