#include "PainterData.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace XboxOTFM {
namespace PainterData {

// ---------------------------------------------------------------------------------------------
// Compact cards
// ---------------------------------------------------------------------------------------------
bool CompactFromFull(const uint8_t* dials, size_t dialCount, CompactCard& out) {
    out = CompactCard();
    if (!dials || dialCount < 3 || (dialCount - 3) % kStrokeBytes != 0) return false;
    for (size_t i = 0; i < dialCount; ++i) {
        if (dials[i] > 127) return false;
    }
    const size_t n = (dialCount - 3) / kStrokeBytes;
    for (int i = 0; i < 3; ++i) out.bg[i] = dials[i];
    out.strokes.reserve(n * kStrokeBytes);
    for (size_t s = 0; s < n; ++s) {
        const uint8_t* d = dials + 3 + s * kStrokeBytes;
        if (d[8] == 0) continue;                        // the opacity dial: 0 = an empty stroke
        out.strokes.insert(out.strokes.end(), d, d + kStrokeBytes);
    }
    return true;
}

std::vector<uint8_t> FullFromCompact(const CompactCard& card, uint32_t keep) {
    const uint32_t n = std::min(card.Count(), keep);
    std::vector<uint8_t> out(3 + static_cast<size_t>(n) * kStrokeBytes);
    for (int i = 0; i < 3; ++i) out[i] = card.bg[i];
    if (n) std::memcpy(out.data() + 3, card.strokes.data(), static_cast<size_t>(n) * kStrokeBytes);
    return out;
}

std::vector<float> FloatCard(const CompactCard& card) {
    std::vector<float> f(3 + card.strokes.size());
    for (int i = 0; i < 3; ++i) f[i] = card.bg[i];
    for (size_t i = 0; i < card.strokes.size(); ++i) f[3 + i] = card.strokes[i];
    return f;
}

// ---------------------------------------------------------------------------------------------
// Shapes
// ---------------------------------------------------------------------------------------------
namespace {

struct Rng {
    uint64_t s;
    // The seed is mixed first: with a plain "seed times a constant" the streams of neighbouring seeds would be the same stream shifted by one
    // step, and neighbouring pictures would share their shapes.
    static uint64_t Mix(uint64_t z) {
        z += 0x9E3779B97F4A7C15ull;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    explicit Rng(uint64_t seed) : s(Mix(Mix(seed ^ 0x5DEECE66Dull) + 0x1234567ull)) { for (int i = 0; i < 4; ++i) Next(); }
    uint64_t Next() {
        s += 0x9E3779B97F4A7C15ull;
        uint64_t z = s;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    float U() { return static_cast<float>(Next() >> 40) * (1.0f / 16777216.0f); }
    float Range(float a, float b) { return a + (b - a) * U(); }
    uint32_t Int(uint32_t n) { return static_cast<uint32_t>(Next() % n); }
};

void Hsv(float h, float s, float v, float* rgb) {
    h = h - std::floor(h);
    const float x = h * 6.0f;
    const int i = static_cast<int>(x);
    const float f = x - static_cast<float>(i);
    const float p = v * (1.0f - s), q = v * (1.0f - s * f), t = v * (1.0f - s * (1.0f - f));
    switch (i % 6) {
        case 0: rgb[0] = v; rgb[1] = t; rgb[2] = p; break;
        case 1: rgb[0] = q; rgb[1] = v; rgb[2] = p; break;
        case 2: rgb[0] = p; rgb[1] = v; rgb[2] = t; break;
        case 3: rgb[0] = p; rgb[1] = q; rgb[2] = v; break;
        case 4: rgb[0] = t; rgb[1] = p; rgb[2] = v; break;
        default: rgb[0] = v; rgb[1] = p; rgb[2] = q; break;
    }
}

enum ShapeType { kDisc = 0, kOval, kRect, kTriangle, kRing, kBar, kShapeTypes };

struct Shape {
    int type = kDisc;
    float cx = 0.5f, cy = 0.5f, a = 0.2f, b = 0.2f, c = 1.0f, s = 0.0f, inner = 0.5f;
    float vx[3] = { 0, 0, 0 }, vy[3] = { 0, 0, 0 };
    float rgb[3] = { 1, 1, 1 };
};

bool Inside(const Shape& sh, float px, float py) {
    const float dx = px - sh.cx, dy = py - sh.cy;
    const float u = dx * sh.c + dy * sh.s;
    const float v = dy * sh.c - dx * sh.s;
    switch (sh.type) {
        case kDisc:
        case kOval: {
            const float a = u / sh.a, b = v / sh.b;
            return a * a + b * b <= 1.0f;
        }
        case kRing: {
            const float a = u / sh.a, b = v / sh.b;
            const float r2 = a * a + b * b;
            return r2 <= 1.0f && r2 >= sh.inner * sh.inner;
        }
        case kRect:
        case kBar:
            return std::fabs(u) <= sh.a && std::fabs(v) <= sh.b;
        default: {   // triangle: the point is on the same side of all three edges
            float sgn[3];
            for (int i = 0; i < 3; ++i) {
                const int j = (i + 1) % 3;
                sgn[i] = (sh.vx[j] - sh.vx[i]) * (py - sh.vy[i]) - (sh.vy[j] - sh.vy[i]) * (px - sh.vx[i]);
            }
            return (sgn[0] >= 0 && sgn[1] >= 0 && sgn[2] >= 0) || (sgn[0] <= 0 && sgn[1] <= 0 && sgn[2] <= 0);
        }
    }
}

} // namespace

Rgb8Image MakeShapePicture(uint64_t seed, uint32_t size) {
    Rng rng(seed);
    constexpr float kTwoPi = 6.28318530718f;
    // background: flat (6 in 10) or a gradient between two colours
    float bg0[3], bg1[3];
    const bool gradient = rng.U() < 0.4f;
    Hsv(rng.U(), rng.Range(0.0f, 0.7f), rng.Range(0.15f, 1.0f), bg0);
    Hsv(rng.U(), rng.Range(0.0f, 0.7f), rng.Range(0.15f, 1.0f), bg1);
    const float gAng = rng.Range(0.0f, kTwoPi);
    const float gx = std::cos(gAng), gy = std::sin(gAng);

    const uint32_t roll = rng.Int(10);
    const uint32_t count = roll < 3 ? 1u : roll < 6 ? 2u : roll < 9 ? 3u : 4u;
    std::vector<Shape> shapes(count);
    for (Shape& sh : shapes) {
        sh.type = static_cast<int>(rng.Int(kShapeTypes));
        sh.cx = rng.Range(0.15f, 0.85f);
        sh.cy = rng.Range(0.15f, 0.85f);
        const float r = rng.Range(0.10f, 0.30f);
        sh.a = r;
        sh.b = (sh.type == kDisc || sh.type == kRing) ? r : r * rng.Range(0.45f, 1.0f);
        if (sh.type == kRect) sh.b = r * rng.Range(0.4f, 1.0f);
        if (sh.type == kBar) { sh.a = rng.Range(0.18f, 0.40f); sh.b = rng.Range(0.025f, 0.06f); }
        const float ang = rng.Range(0.0f, kTwoPi);
        sh.c = std::cos(ang);
        sh.s = std::sin(ang);
        sh.inner = rng.Range(0.35f, 0.7f);
        if (sh.type == kTriangle) {
            const float rr = r * 1.15f;
            float a0 = ang;
            for (int i = 0; i < 3; ++i) {
                const float rad = rr * rng.Range(0.75f, 1.0f);
                sh.vx[i] = sh.cx + rad * std::cos(a0);
                sh.vy[i] = sh.cy + rad * std::sin(a0);
                a0 += kTwoPi / 3.0f * rng.Range(0.85f, 1.15f);
            }
        }
        Hsv(rng.U(), rng.Range(0.35f, 1.0f), rng.Range(0.35f, 1.0f), sh.rgb);
    }

    Rgb8Image img;
    img.w = img.h = size;
    img.px.resize(static_cast<size_t>(size) * size * 3);
    constexpr int kSub = 3;
    for (uint32_t y = 0; y < size; ++y) {
        for (uint32_t x = 0; x < size; ++x) {
            float acc[3] = { 0, 0, 0 };
            for (int sy = 0; sy < kSub; ++sy) {
                for (int sx = 0; sx < kSub; ++sx) {
                    const float px = (static_cast<float>(x) + (static_cast<float>(sx) + 0.5f) / kSub) / static_cast<float>(size);
                    const float py = (static_cast<float>(y) + (static_cast<float>(sy) + 0.5f) / kSub) / static_cast<float>(size);
                    float col[3];
                    if (gradient) {
                        const float t = std::min(1.0f, std::max(0.0f, (px - 0.5f) * gx + (py - 0.5f) * gy + 0.5f));
                        for (int i = 0; i < 3; ++i) col[i] = bg0[i] + (bg1[i] - bg0[i]) * t;
                    } else {
                        for (int i = 0; i < 3; ++i) col[i] = bg0[i];
                    }
                    for (const Shape& sh : shapes) {
                        if (Inside(sh, px, py)) for (int i = 0; i < 3; ++i) col[i] = sh.rgb[i];
                    }
                    for (int i = 0; i < 3; ++i) acc[i] += col[i];
                }
            }
            uint8_t* p = &img.px[(static_cast<size_t>(y) * size + x) * 3];
            for (int i = 0; i < 3; ++i) {
                const float v = acc[i] / (kSub * kSub);
                p[i] = static_cast<uint8_t>(std::min(255.0f, std::max(0.0f, std::floor(v * 255.0f + 0.5f))));
            }
        }
    }
    return img;
}

// ---------------------------------------------------------------------------------------------
// The pack file
// ---------------------------------------------------------------------------------------------
uint64_t CardPack::TotalStrokes() const {
    uint64_t n = 0;
    for (const CompactCard& c : m_cards) n += c.Count();
    return n;
}

std::vector<uint8_t> CardPack::Serialize(const std::vector<CompactCard>& cards) {
    std::vector<uint8_t> out;
    size_t total = 16;
    for (const CompactCard& c : cards) total += 5 + c.strokes.size();
    out.reserve(total);
    auto put32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i))); };
    out.push_back('O'); out.push_back('T'); out.push_back('C'); out.push_back('P');
    put32(1);
    put32(static_cast<uint32_t>(cards.size()));
    for (const CompactCard& c : cards) {
        out.push_back(c.bg[0]); out.push_back(c.bg[1]); out.push_back(c.bg[2]);
        const uint32_t n = c.Count();
        out.push_back(static_cast<uint8_t>(n & 0xFF));
        out.push_back(static_cast<uint8_t>(n >> 8));
        out.insert(out.end(), c.strokes.begin(), c.strokes.end());
    }
    put32(Crc32(out.data(), out.size()));
    return out;
}

bool CardPack::Parse(const uint8_t* bytes, size_t size, std::vector<CompactCard>& cards, std::string* error) {
    auto fail = [&](const char* why) { if (error) *error = why; cards.clear(); return false; };
    cards.clear();
    if (!bytes || size < 16) return fail("the card pack is too short");
    if (std::memcmp(bytes, "OTCP", 4) != 0) return fail("this is not a card pack");
    auto get32 = [&](size_t at) { return static_cast<uint32_t>(bytes[at]) | (static_cast<uint32_t>(bytes[at + 1]) << 8) |
                                        (static_cast<uint32_t>(bytes[at + 2]) << 16) | (static_cast<uint32_t>(bytes[at + 3]) << 24); };
    if (get32(4) != 1) return fail("the card pack has an unknown version");
    if (get32(size - 4) != Crc32(bytes, size - 4)) return fail("the card pack is damaged (checksum)");
    const uint32_t count = get32(8);
    size_t pos = 12;
    const size_t end = size - 4;
    std::vector<CompactCard> out;
    out.reserve(std::min<size_t>(count, 1000000));
    for (uint32_t i = 0; i < count; ++i) {
        if (pos + 5 > end) return fail("the card pack ends in the middle of a card");
        CompactCard c;
        c.bg[0] = bytes[pos]; c.bg[1] = bytes[pos + 1]; c.bg[2] = bytes[pos + 2];
        const uint32_t n = static_cast<uint32_t>(bytes[pos + 3]) | (static_cast<uint32_t>(bytes[pos + 4]) << 8);
        pos += 5;
        if (n > kMaxPackStrokes || pos + static_cast<size_t>(n) * kStrokeBytes > end) return fail("a card of the pack has a wrong length");
        c.strokes.assign(bytes + pos, bytes + pos + static_cast<size_t>(n) * kStrokeBytes);
        pos += static_cast<size_t>(n) * kStrokeBytes;
        for (uint8_t d : c.bg) if (d > 127) return fail("a card of the pack has a dial above 127");
        for (uint8_t d : c.strokes) if (d > 127) return fail("a card of the pack has a dial above 127");
        out.push_back(std::move(c));
    }
    if (pos != end) return fail("the card pack has extra bytes at its end");
    cards = std::move(out);
    return true;
}

bool CardPack::Save(const std::string& path, std::string* error) const {
    const std::vector<uint8_t> bytes = Serialize(m_cards);
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) { if (error) *error = "could not write " + tmp; return false; }
        f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        f.flush();
        if (!f) { if (error) *error = "could not write " + tmp; return false; }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        std::filesystem::rename(tmp, path, ec);
        if (ec) { if (error) *error = "could not replace " + path; return false; }
    }
    return true;
}

bool CardPack::Load(const std::string& path, std::string* error) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) { if (error) *error = "could not open " + path; m_cards.clear(); return false; }
    const std::streamoff n = f.tellg();
    if (n <= 0 || n > (1ll << 31)) { if (error) *error = "the card pack file has an odd size"; m_cards.clear(); return false; }
    std::vector<uint8_t> bytes(static_cast<size_t>(n));
    f.seekg(0);
    f.read(reinterpret_cast<char*>(bytes.data()), n);
    if (!f) { if (error) *error = "could not read " + path; m_cards.clear(); return false; }
    return Parse(bytes.data(), bytes.size(), m_cards, error);
}

} // namespace PainterData
} // namespace XboxOTFM
