#pragma once
#include <cstdint>
#include <string>

// A monster's values as the duel currently sees them. A negative/zero field keeps the printed value.
struct CardCurrentValues {
    unsigned attributeMask = 0;  // 1 << attribute (1 LIGHT ... 7 DIVINE), 0 = printed
    int type = -1;               // 1 Dragon ... 24 Cyberse, -1 = printed
    int level = -1;              // Level/Rank/Link rating, -1 = printed
    int atk = -1;                // actual ATK, -1 = printed
    int def = -1;                // actual DEF, -1 = printed
};

// A card's kind, attribute, type, level and ATK/DEF in words, from its CARD_Prop.bin record
// (format: tools/cards.py). E.g. "Effect monster, DARK Fiend, Level 1, ATK 300, DEF 200" or "Quick-Play Spell".
std::wstring DescribeProp(uint32_t first, uint32_t second);

// The same, with current field values in place of the printed ones. A changed attribute/type, level/rating or
// stat is followed by "(original ...)".
std::wstring DescribeProp(uint32_t first, uint32_t second, const CardCurrentValues& current);

// The same for a card id, reading CARD_Prop.bin from the game's YGO_2020.dat on first use. Empty if unknown.
std::wstring CardSummary(int16_t cardId);
std::wstring CardSummary(int16_t cardId, const CardCurrentValues& current);

// True if bin\pd_limits.bin (the deck editor's forbidden list, read from YGO_2020.dat) contains the card.
bool IsForbiddenCard(int16_t cardId);
