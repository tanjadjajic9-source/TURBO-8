#pragma once
// Data for the Painter (Stage C): cards without their empty strokes, the picture maker for shapes, and the file that keeps many cards
// together for training. No Windows code in here, so everything is tested natively.
//
// A card from the converter always has the same number of strokes (500 for Low), and the strokes that could not lower the error are
// stored as "empty" (all dials 0). The Painter never needs those: it learns to write only real strokes, and stops by itself. So a
// card for the Painter is a "compact card": the 3 start-colour dials and the real strokes, in the order they were painted.

#include "ImageUtil.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace XboxOTFM {
namespace PainterData {

constexpr uint32_t kStrokeBytes = 12;
constexpr uint32_t kMaxPackStrokes = 6000;   // no card of a pack holds more real strokes than this

struct CompactCard {
    uint8_t bg[3] = { 0, 0, 0 };
    std::vector<uint8_t> strokes;            // 12 dials per stroke, real strokes only (opacity dial > 0), in painting order
    uint32_t Count() const { return static_cast<uint32_t>(strokes.size() / kStrokeBytes); }
};

// Takes a card as the converter writes it (3 + 12 * N numbers, every one 0..127) and leaves out the empty strokes (opacity dial 0).
// False when the numbers do not make a card (wrong length, a dial above 127).
bool CompactFromFull(const uint8_t* dials, size_t dialCount, CompactCard& out);
// The card as it is stored in the Gallery: 3 + 12 * n numbers. `keep` limits it to the first so many strokes.
std::vector<uint8_t> FullFromCompact(const CompactCard& card, uint32_t keep = 0xFFFFFFFFu);
// The same as floats, in the layout StrokeCodec::PaintCard wants (3 + 12 * n numbers).
std::vector<float> FloatCard(const CompactCard& card);

// A picture of a few plain shapes (discs, ovals, bars, triangles, rings) on a flat or gradient background, size x size pixels. The same
// seed always gives the same picture.
Rgb8Image MakeShapePicture(uint64_t seed, uint32_t size = 128);

// Many compact cards in one file:  "OTCP" | u32 version (1) | u32 count | per card: u8 r, g, b | u16 strokes | strokes * 12 bytes |
// u32 CRC-32 of every byte before it.
class CardPack {
public:
    size_t Size() const { return m_cards.size(); }
    const CompactCard& At(size_t i) const { return m_cards[i]; }
    void Add(CompactCard card) { m_cards.push_back(std::move(card)); }
    void Clear() { m_cards.clear(); }
    uint64_t TotalStrokes() const;
    // Writes through a temporary file and a rename, so a power cut never leaves half a pack.
    bool Save(const std::string& path, std::string* error = nullptr) const;
    // Replaces the cards with the file's (nothing is kept when it fails). Checks the checksum and every length.
    bool Load(const std::string& path, std::string* error = nullptr);
    static std::vector<uint8_t> Serialize(const std::vector<CompactCard>& cards);
    static bool Parse(const uint8_t* bytes, size_t size, std::vector<CompactCard>& cards, std::string* error);
private:
    std::vector<CompactCard> m_cards;
};

} // namespace PainterData
} // namespace XboxOTFM
