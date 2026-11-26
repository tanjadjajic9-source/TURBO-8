#include "PainterNet.h"

#include "ImageUtil.h"
#include "StrokeCodec.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <system_error>
#include <thread>

namespace XboxOTFM {
namespace Painter {

namespace {

// ---------------------------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------------------------
inline float Sigmoid(float x) { return 1.0f / (1.0f + std::exp(-x)); }
inline float Silu(float x) { return x * Sigmoid(x); }
inline float SiluGrad(float x) {
    const float s = Sigmoid(x);
    return s * (1.0f + x * (1.0f - s));
}

// A dot product with eight separate running sums (fixed order, so the answer never depends on how the compiler vectorises).
inline float Dot(const float* a, const float* b, uint32_t n) {
    float s0 = 0, s1 = 0, s2 = 0, s3 = 0, s4 = 0, s5 = 0, s6 = 0, s7 = 0;
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        s0 += a[i] * b[i];     s1 += a[i + 1] * b[i + 1]; s2 += a[i + 2] * b[i + 2]; s3 += a[i + 3] * b[i + 3];
        s4 += a[i + 4] * b[i + 4]; s5 += a[i + 5] * b[i + 5]; s6 += a[i + 6] * b[i + 6]; s7 += a[i + 7] * b[i + 7];
    }
    float s = ((s0 + s1) + (s2 + s3)) + ((s4 + s5) + (s6 + s7));
    for (; i < n; ++i) s += a[i] * b[i];
    return s;
}

// y += a * x
inline void Axpy(float a, const float* x, float* y, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) y[i] += a * x[i];
}

// Splits [0, n) into at most `threads` fixed pieces and runs f(begin, end, pieceIndex) on them (the first on the calling thread).
template <class F>
void ParallelRange(uint32_t threads, uint32_t n, F&& f) {
    threads = std::max(1u, std::min(threads, n));
    if (threads == 1) { f(0u, n, 0u); return; }
    std::vector<std::thread> pool;
    pool.reserve(threads - 1);
    for (uint32_t t = 1; t < threads; ++t) {
        const uint32_t b = static_cast<uint32_t>(static_cast<uint64_t>(n) * t / threads);
        const uint32_t e = static_cast<uint32_t>(static_cast<uint64_t>(n) * (t + 1) / threads);
        pool.emplace_back([&f, b, e, t] { f(b, e, t); });
    }
    f(0u, static_cast<uint32_t>(static_cast<uint64_t>(n) / threads), 0u);
    for (std::thread& th : pool) th.join();
}

// A small random generator that behaves the same on every machine.
struct Rand {
    uint64_t s;
    static uint64_t Mix(uint64_t z) {
        z += 0x9E3779B97F4A7C15ull;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    explicit Rand(uint64_t seed) : s(Mix(Mix(seed ^ 0xA5A5C3C3F00DBEEFull) + 0x7777ull)) { Next(); Next(); }
    uint64_t Next() {
        s += 0x9E3779B97F4A7C15ull;
        uint64_t z = s;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    float U() { return static_cast<float>(Next() >> 40) * (1.0f / 16777216.0f); }   // [0, 1)
    uint32_t Int(uint32_t n) { return static_cast<uint32_t>(Next() % n); }
    float Normal() {
        const float u1 = std::max(U(), 1e-7f), u2 = U();
        return std::sqrt(-2.0f * std::log(u1)) * std::cos(6.28318530718f * u2);
    }
};

// ---------------------------------------------------------------------------------------------
// the dial slots
// ---------------------------------------------------------------------------------------------
// The slots (kSlots = 10), in the order the dial head makes them:
//   0 Size, 1 Aspect, 2 Angle (a circle: 127 and 0 are neighbours), 3 Softness, 4 Opacity, 5 Red, 6 Green, 7 Blue, 8 X low bits, 9 Y low bits.
constexpr uint32_t kSlotDial[kSlots] = { StrokeCodec::kSize, StrokeCodec::kAspect, StrokeCodec::kAngle, StrokeCodec::kSoftness,
                                         StrokeCodec::kOpacity, StrokeCodec::kRed, StrokeCodec::kGreen, StrokeCodec::kBlue, 0, 0 };
constexpr uint32_t kMaxRange = 128;

// How the training value of a slot is spread over its neighbours ("the right answer is about here"): it makes the numbers learn from
// fewer examples and keeps the dreams from being over-sure. Sigma is in dial steps; 0 = exactly this value.
constexpr float kSlotSigma[kSlots] = { 1.0f, 1.5f, 1.5f, 1.5f, 1.5f, 1.5f, 1.5f, 1.5f, 0.0f, 0.0f };

struct SmoothKernel {
    int half = 0;
    float w[9] = {};
};
const SmoothKernel& KernelOf(uint32_t slot) {
    static SmoothKernel kernels[kSlots];
    static bool ready = false;
    if (!ready) {
        for (uint32_t k = 0; k < kSlots; ++k) {
            SmoothKernel& kr = kernels[k];
            if (kSlotSigma[k] <= 0.0f) { kr.half = 0; kr.w[0] = 1.0f; continue; }
            kr.half = 4;
            for (int d = -4; d <= 4; ++d) kr.w[d + 4] = std::exp(-0.5f * static_cast<float>(d * d) / (kSlotSigma[k] * kSlotSigma[k]));
        }
        ready = true;
    }
    return kernels[slot];
}

// The target distribution of one slot as (value, weight) pairs that sum to 1. Returns the number of pairs.
uint32_t SlotTarget(uint32_t slot, uint32_t value, uint32_t* idx, float* wt) {
    const SmoothKernel& kr = KernelOf(slot);
    const int range = static_cast<int>(SlotRange(slot));
    const bool circular = (slot == 2);
    uint32_t n = 0;
    float sum = 0.0f;
    for (int d = -kr.half; d <= kr.half; ++d) {
        int i = static_cast<int>(value) + d;
        if (circular) i = (i % range + range) % range;
        else if (i < 0 || i >= range) continue;
        // on a circle with a small range the same value could appear twice: merge
        uint32_t at = n;
        for (uint32_t j = 0; j < n; ++j) if (idx[j] == static_cast<uint32_t>(i)) { at = j; break; }
        if (at == n) { idx[n] = static_cast<uint32_t>(i); wt[n] = 0.0f; ++n; }
        wt[at] += kr.w[d + kr.half];
        sum += kr.w[d + kr.half];
    }
    for (uint32_t j = 0; j < n; ++j) wt[j] /= sum;
    return n;
}

// Writes the probabilities of logits[0..n) at temperature 1 / invT into p; returns the log of the sum of exponentials (of logits * invT,
// after the maximum is taken off, so log p_i = (logit_i - max) * invT - the return value).
float Softmax(const float* logits, uint32_t n, float invT, float* p, float* maxOut) {
    float mx = logits[0];
    for (uint32_t i = 1; i < n; ++i) mx = std::max(mx, logits[i]);
    double sum = 0.0;
    for (uint32_t i = 0; i < n; ++i) {
        const float e = std::exp((logits[i] - mx) * invT);
        p[i] = e;
        sum += e;
    }
    const float inv = static_cast<float>(1.0 / sum);
    for (uint32_t i = 0; i < n; ++i) p[i] *= inv;
    if (maxOut) *maxOut = mx;
    return static_cast<float>(std::log(sum));
}

uint32_t Choose(const float* p, uint32_t n, float u) {
    float acc = 0.0f;
    for (uint32_t i = 0; i < n; ++i) {
        acc += p[i];
        if (u < acc) return i;
    }
    // rounding: take the last choice that has some chance
    for (uint32_t i = n; i-- > 0;) if (p[i] > 0.0f) return i;
    return n - 1;
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Config, slots, layout
// ---------------------------------------------------------------------------------------------
bool Config::Valid() const {
    if (channels < 4 || channels > 256 || channels % 4 != 0) return false;
    if (layers < 1 || layers > kMaxLayers) return false;
    if (hidden < 8 || hidden > 512 || hidden % 4 != 0) return false;
    for (uint32_t l = 0; l < layers; ++l) if (dilation[l] < 1 || dilation[l] > 8) return false;
    return true;
}

bool Config::operator==(const Config& o) const {
    if (channels != o.channels || layers != o.layers || hidden != o.hidden) return false;
    for (uint32_t l = 0; l < layers; ++l) if (dilation[l] != o.dilation[l]) return false;
    return true;
}

uint32_t SlotRange(uint32_t slot) {
    if (slot >= kSlots) return 0;
    return slot < 8 ? 128u : 8u;
}

void SlotsFromStroke(const uint8_t* d, uint32_t* cell, uint8_t* slots) {
    using namespace StrokeCodec;
    const uint32_t cx = std::min<uint32_t>(kGrid - 1, d[kXCoarse] >> 3);
    const uint32_t cy = std::min<uint32_t>(kGrid - 1, d[kYCoarse] >> 3);
    *cell = cy * kGrid + cx;
    for (uint32_t k = 0; k < 8; ++k) slots[k] = d[kSlotDial[k]];
    slots[8] = static_cast<uint8_t>(d[kXCoarse] & 7);
    slots[9] = static_cast<uint8_t>(d[kYCoarse] & 7);
}

void StrokeFromSlots(uint32_t cell, const uint8_t* slots, uint8_t xFine, uint8_t yFine, uint8_t* d) {
    using namespace StrokeCodec;
    for (uint32_t k = 0; k < 8; ++k) d[kSlotDial[k]] = slots[k];
    d[kXCoarse] = static_cast<uint8_t>(((cell % kGrid) << 3) | (slots[8] & 7));
    d[kYCoarse] = static_cast<uint8_t>(((cell / kGrid) << 3) | (slots[9] & 7));
    d[kXFine] = xFine;
    d[kYFine] = yFine;
}

ParamLayout ParamLayout::Make(const Config& cfg) {
    ParamLayout l;
    const uint32_t C = cfg.channels, H = cfg.hidden;
    uint32_t at = 0;
    auto take = [&](uint32_t n) { const uint32_t r = at; at += n; return r; };
    l.stemW = take(C * kStemC);
    l.stemB = take(C);
    for (uint32_t i = 0; i < cfg.layers; ++i) {
        l.convW[i] = take(C * C * 9);
        l.convB[i] = take(C);
    }
    l.trunkCount = at;
    l.heatW = take(C);
    l.heatB = take(1);
    l.stopW = take(C);
    l.stopB = take(1);
    l.w0 = take(H * cfg.HeadIn());
    l.b0 = take(H);
    for (uint32_t k = 0; k + 1 < kSlots; ++k) l.emb[k] = take(SlotRange(k) * H);
    for (uint32_t k = 0; k < kSlots; ++k) {
        l.outW[k] = take(SlotRange(k) * H);
        l.outB[k] = take(SlotRange(k));
    }
    l.total = at;
    return l;
}

// ---------------------------------------------------------------------------------------------
// Inputs and targets
// ---------------------------------------------------------------------------------------------
void BuildStem(const float* canvas, float progress, float* stem) {
    const uint32_t W = kCanvas;
    for (uint32_t cy = 0; cy < kGrid; ++cy) {
        for (uint32_t cx = 0; cx < kGrid; ++cx) {
            const uint32_t cell = cy * kGrid + cx;
            for (uint32_t dy = 0; dy < kCellPx; ++dy) {
                for (uint32_t dx = 0; dx < kCellPx; ++dx) {
                    const float* px = canvas + (static_cast<size_t>(cy * kCellPx + dy) * W + cx * kCellPx + dx) * 3;
                    const uint32_t base = (dy * kCellPx + dx) * 3;
                    for (uint32_t ch = 0; ch < 3; ++ch) stem[(base + ch) * kCells + cell] = px[ch] * 2.0f - 1.0f;
                }
            }
            stem[48 * kCells + cell] = (static_cast<float>(cx) + 0.5f) * (2.0f / kGrid) - 1.0f;
            stem[49 * kCells + cell] = (static_cast<float>(cy) + 0.5f) * (2.0f / kGrid) - 1.0f;
            stem[50 * kCells + cell] = progress * 2.0f - 1.0f;
        }
    }
}

void MakeBlockTarget(const uint8_t* strokes12, uint32_t n, uint32_t first, BlockTarget& out) {
    out = BlockTarget();
    const uint32_t m = first >= n ? 0u : std::min(kBlock, n - first);
    out.strokes = m;
    for (uint32_t i = 0; i < m; ++i) {
        uint32_t cell;
        SlotsFromStroke(strokes12 + static_cast<size_t>(first + i) * PainterData::kStrokeBytes, &cell, out.slots[i]);
        out.cell[i] = static_cast<uint8_t>(cell);
    }
}

void RenderCanvas(const PainterData::CompactCard& card, uint32_t strokes, float* canvas) {
    const std::vector<float> f = PainterData::FloatCard(card);
    const uint32_t n = card.Count();
    StrokeCodec::PaintCard(f.data(), n, 0, std::min(strokes, n), kCanvas, true, canvas);
}

// ---------------------------------------------------------------------------------------------
// BatchMaker
// ---------------------------------------------------------------------------------------------
BatchMaker::BatchMaker(const PainterData::CardPack& pack, uint32_t first, uint32_t count, uint64_t seed) : m_pack(&pack) {
    m_first = std::min<uint32_t>(first, static_cast<uint32_t>(pack.Size()));
    m_count = std::min<uint32_t>(count, static_cast<uint32_t>(pack.Size()) - m_first);
    m_state = Rand(seed).s;
    for (uint32_t i = 0; i < m_count; ++i) m_strokes += pack.At(m_first + i).Count();
}

uint64_t BatchMaker::NextRand() {
    m_state += 0x9E3779B97F4A7C15ull;
    uint64_t z = m_state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

void BatchMaker::Next(uint32_t batchSize, uint32_t blocksPerCard, Batch& out) {
    out.n = batchSize;
    out.stem.assign(static_cast<size_t>(batchSize) * kStemC * kCells, 0.0f);
    out.targets.assign(batchSize, BlockTarget());
    if (m_count == 0) return;
    const uint32_t perCard = std::max(1u, blocksPerCard);
    std::vector<float> canvas(static_cast<size_t>(kCanvas) * kCanvas * 3);
    uint32_t made = 0;
    while (made < batchSize) {
        const PainterData::CompactCard& card = m_pack->At(m_first + static_cast<uint32_t>(NextRand() % m_count));
        const uint32_t nb = std::min(perCard, batchSize - made);
        const uint32_t n = card.Count();
        std::vector<uint32_t> starts(nb);
        // from 16 places past the end on, a block is "nothing more to paint", which is what teaches the Painter to stop
        for (uint32_t& s : starts) s = static_cast<uint32_t>(NextRand() % (static_cast<uint64_t>(n) + 16));
        std::sort(starts.begin(), starts.end());
        const std::vector<float> f = PainterData::FloatCard(card);
        StrokeCodec::PaintCard(f.data(), n, 0, 0, kCanvas, true, canvas.data());   // only the start colour
        uint32_t painted = 0;
        for (uint32_t b = 0; b < nb; ++b) {
            const uint32_t k = std::min(starts[b], n);
            if (k > painted) {
                StrokeCodec::PaintCard(f.data(), n, painted, k, kCanvas, false, canvas.data());
                painted = k;
            }
            BuildStem(canvas.data(), static_cast<float>(k) / kProgressNorm, out.stem.data() + static_cast<size_t>(made + b) * kStemC * kCells);
            MakeBlockTarget(card.strokes.data(), n, starts[b], out.targets[made + b]);
        }
        made += nb;
    }
}

// ---------------------------------------------------------------------------------------------
// Model: start values, file
// ---------------------------------------------------------------------------------------------
void Model::Init(const Config& config, uint32_t seed) {
    cfg = config;
    lay = ParamLayout::Make(cfg);
    params.assign(lay.total, 0.0f);
    adamM.assign(lay.total, 0.0f);
    adamV.assign(lay.total, 0.0f);
    step = 0;
    samples = 0;
    firstLoss = lastLoss = 0.0;
    startColours.clear();
    Rand rng(0x5EED0000ull + seed);
    const uint32_t C = cfg.channels, H = cfg.hidden;
    auto fill = [&](uint32_t at, uint32_t count, float stdev) { for (uint32_t i = 0; i < count; ++i) params[at + i] = rng.Normal() * stdev; };
    fill(lay.stemW, C * kStemC, std::sqrt(2.0f / kStemC));
    for (uint32_t l = 0; l < cfg.layers; ++l) fill(lay.convW[l], C * C * 9, 0.5f * std::sqrt(2.0f / (C * 9.0f)));
    fill(lay.heatW, C, 0.02f);
    fill(lay.stopW, C, 0.02f);
    fill(lay.w0, H * cfg.HeadIn(), std::sqrt(2.0f / cfg.HeadIn()));
    for (uint32_t k = 0; k + 1 < kSlots; ++k) fill(lay.emb[k], SlotRange(k) * H, 0.3f);
    for (uint32_t k = 0; k < kSlots; ++k) fill(lay.outW[k], SlotRange(k) * H, 0.01f);
}

void Model::CollectStartColours(const PainterData::CardPack& pack, uint32_t first, uint32_t count) {
    startColours.clear();
    first = std::min<uint32_t>(first, static_cast<uint32_t>(pack.Size()));
    count = std::min<uint32_t>(count, static_cast<uint32_t>(pack.Size()) - first);
    if (count == 0) return;
    const uint32_t keep = std::min(count, kMaxStartColours);
    startColours.reserve(keep * 3);
    for (uint32_t i = 0; i < keep; ++i) {
        const PainterData::CompactCard& c = pack.At(first + static_cast<uint32_t>(static_cast<uint64_t>(i) * count / keep));
        startColours.push_back(c.bg[0]);
        startColours.push_back(c.bg[1]);
        startColours.push_back(c.bg[2]);
    }
}

namespace {
struct Writer {
    std::vector<uint8_t> b;
    void U32(uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    void U64(uint64_t v) { for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    void F64(double v) { uint64_t u; std::memcpy(&u, &v, 8); U64(u); }
    void Floats(const std::vector<float>& f) {
        const size_t at = b.size();
        b.resize(at + f.size() * 4);
        for (size_t i = 0; i < f.size(); ++i) {
            uint32_t u;
            std::memcpy(&u, &f[i], 4);
            for (int k = 0; k < 4; ++k) b[at + i * 4 + k] = static_cast<uint8_t>(u >> (8 * k));
        }
    }
};
struct Reader {
    const uint8_t* p;
    size_t n, at = 0;
    bool ok = true;
    bool Need(size_t k) { if (!ok || n - at < k) { ok = false; return false; } return true; }
    uint32_t U32() {
        if (!Need(4)) return 0;
        const uint32_t v = static_cast<uint32_t>(p[at]) | (static_cast<uint32_t>(p[at + 1]) << 8) | (static_cast<uint32_t>(p[at + 2]) << 16) |
                           (static_cast<uint32_t>(p[at + 3]) << 24);
        at += 4;
        return v;
    }
    uint64_t U64() { const uint64_t lo = U32(); const uint64_t hi = U32(); return lo | (hi << 32); }
    double F64() { const uint64_t u = U64(); double v; std::memcpy(&v, &u, 8); return v; }
    bool Floats(std::vector<float>& f, size_t count) {
        if (!Need(count * 4)) return false;
        f.resize(count);
        for (size_t i = 0; i < count; ++i) {
            const uint32_t u = static_cast<uint32_t>(p[at + i * 4]) | (static_cast<uint32_t>(p[at + i * 4 + 1]) << 8) |
                               (static_cast<uint32_t>(p[at + i * 4 + 2]) << 16) | (static_cast<uint32_t>(p[at + i * 4 + 3]) << 24);
            std::memcpy(&f[i], &u, 4);
        }
        at += count * 4;
        return true;
    }
};
} // namespace

std::vector<uint8_t> Model::Serialize(bool withAdam) const {
    Writer w;
    w.b.reserve(64 + params.size() * (withAdam ? 12 : 4) + startColours.size());
    w.b.push_back('O'); w.b.push_back('T'); w.b.push_back('P'); w.b.push_back('N');
    w.U32(1);
    w.U32(cfg.channels);
    w.U32(cfg.layers);
    w.U32(cfg.hidden);
    for (uint32_t l = 0; l < kMaxLayers; ++l) w.U32(cfg.dilation[l]);
    w.U64(step);
    w.U64(samples);
    w.F64(firstLoss);
    w.F64(lastLoss);
    w.U32(static_cast<uint32_t>(startColours.size() / 3));
    w.b.insert(w.b.end(), startColours.begin(), startColours.begin() + (startColours.size() / 3) * 3);
    w.U32(static_cast<uint32_t>(params.size()));
    w.Floats(params);
    const bool adam = withAdam && adamM.size() == params.size() && adamV.size() == params.size();
    w.U32(adam ? 1u : 0u);
    if (adam) { w.Floats(adamM); w.Floats(adamV); }
    w.U32(Crc32(w.b.data(), w.b.size()));
    return std::move(w.b);
}

bool Model::Parse(const uint8_t* bytes, size_t size, Model& out, std::string* error) {
    auto fail = [&](const char* why) { if (error) *error = why; return false; };
    if (!bytes || size < 16) return fail("the Painter file is too short");
    if (std::memcmp(bytes, "OTPN", 4) != 0) return fail("this is not a Painter file");
    {
        Reader c{ bytes, size, size - 4 };
        if (c.U32() != Crc32(bytes, size - 4)) return fail("the Painter file is damaged (checksum)");
    }
    Reader r{ bytes, size - 4 };
    r.at = 4;
    if (r.U32() != 1) return fail("the Painter file has an unknown version");
    Model m;
    m.cfg.channels = r.U32();
    m.cfg.layers = r.U32();
    m.cfg.hidden = r.U32();
    for (uint32_t l = 0; l < kMaxLayers; ++l) m.cfg.dilation[l] = r.U32();
    if (!r.ok || !m.cfg.Valid()) return fail("the Painter file has a size this version cannot use");
    m.lay = ParamLayout::Make(m.cfg);
    m.step = r.U64();
    m.samples = r.U64();
    m.firstLoss = r.F64();
    m.lastLoss = r.F64();
    const uint32_t colours = r.U32();
    if (!r.ok || colours > kMaxStartColours || !r.Need(static_cast<size_t>(colours) * 3)) return fail("the Painter file ends too early");
    m.startColours.assign(bytes + r.at, bytes + r.at + static_cast<size_t>(colours) * 3);
    r.at += static_cast<size_t>(colours) * 3;
    for (uint8_t d : m.startColours) if (d > 127) return fail("the Painter file has a start colour above 127");
    const uint32_t count = r.U32();
    if (!r.ok || count != m.lay.total) return fail("the Painter file does not fit its own size");
    if (!r.Floats(m.params, count)) return fail("the Painter file ends too early");
    const uint32_t hasAdam = r.U32();
    if (!r.ok) return fail("the Painter file ends too early");
    if (hasAdam == 1) {
        if (!r.Floats(m.adamM, count) || !r.Floats(m.adamV, count)) return fail("the Painter file ends too early");
    } else {
        m.adamM.assign(count, 0.0f);
        m.adamV.assign(count, 0.0f);
    }
    if (r.at != size - 4) return fail("the Painter file has extra bytes");
    for (float v : m.params) if (!std::isfinite(v)) return fail("the Painter file holds a number that is not valid");
    for (float v : m.adamM) if (!std::isfinite(v)) return fail("the Painter file holds a number that is not valid");
    for (float v : m.adamV) if (!std::isfinite(v) || v < 0.0f) return fail("the Painter file holds a number that is not valid");
    out = std::move(m);
    return true;
}

bool Model::Save(const std::string& path, std::string* error) const {
    const std::vector<uint8_t> bytes = Serialize(true);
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

bool Model::Load(const std::string& path, std::string* error) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) { if (error) *error = "could not open " + path; return false; }
    const std::streamoff n = f.tellg();
    if (n <= 0 || n > (1ll << 30)) { if (error) *error = "the Painter file has an odd size"; return false; }
    std::vector<uint8_t> bytes(static_cast<size_t>(n));
    f.seekg(0);
    f.read(reinterpret_cast<char*>(bytes.data()), n);
    if (!f) { if (error) *error = "could not read " + path; return false; }
    Model m;
    if (!Parse(bytes.data(), bytes.size(), m, error)) return false;
    *this = std::move(m);
    return true;
}

// ---------------------------------------------------------------------------------------------
// The trunk
// ---------------------------------------------------------------------------------------------
namespace {

// out[co] = bias[co] + sum over ci and the 9 taps of w * in[ci] shifted by (tap - 1) * d, with zeros outside the 16 x 16 grid.
void Conv3x3Forward(const float* in, const float* w, const float* bias, uint32_t C, int d, float* out) {
    for (uint32_t co = 0; co < C; ++co) {
        float* row = out + static_cast<size_t>(co) * kCells;
        for (uint32_t i = 0; i < kCells; ++i) row[i] = bias[co];
        const float* wc = w + static_cast<size_t>(co) * C * 9;
        for (uint32_t ci = 0; ci < C; ++ci) {
            const float* src = in + static_cast<size_t>(ci) * kCells;
            for (int ky = 0; ky < 3; ++ky) {
                const int dy = (ky - 1) * d;
                const int y0 = std::max(0, -dy), y1 = std::min<int>(kGrid, kGrid - dy);
                for (int kx = 0; kx < 3; ++kx) {
                    const int dx = (kx - 1) * d;
                    const int x0 = std::max(0, -dx), x1 = std::min<int>(kGrid, kGrid - dx);
                    if (y0 >= y1 || x0 >= x1) continue;
                    const float wt = wc[ci * 9 + ky * 3 + kx];
                    for (int y = y0; y < y1; ++y) {
                        float* o = row + y * kGrid;
                        const float* s = src + (y + dy) * kGrid + dx;
                        for (int x = x0; x < x1; ++x) o[x] += wt * s[x];
                    }
                }
            }
        }
    }
}

// dPre = gradient at the output (before the activation was applied). Adds to dIn (the gradient of the input), dW and dB.
void Conv3x3Backward(const float* in, const float* w, const float* dPre, uint32_t C, int d, float* dIn, float* dW, float* dB) {
    for (uint32_t co = 0; co < C; ++co) {
        const float* g = dPre + static_cast<size_t>(co) * kCells;
        float bsum = 0.0f;
        for (uint32_t i = 0; i < kCells; ++i) bsum += g[i];
        dB[co] += bsum;
        const float* wc = w + static_cast<size_t>(co) * C * 9;
        float* dwc = dW + static_cast<size_t>(co) * C * 9;
        for (uint32_t ci = 0; ci < C; ++ci) {
            const float* src = in + static_cast<size_t>(ci) * kCells;
            float* dsrc = dIn + static_cast<size_t>(ci) * kCells;
            for (int ky = 0; ky < 3; ++ky) {
                const int dy = (ky - 1) * d;
                const int y0 = std::max(0, -dy), y1 = std::min<int>(kGrid, kGrid - dy);
                for (int kx = 0; kx < 3; ++kx) {
                    const int dx = (kx - 1) * d;
                    const int x0 = std::max(0, -dx), x1 = std::min<int>(kGrid, kGrid - dx);
                    if (y0 >= y1 || x0 >= x1) continue;
                    const float wt = wc[ci * 9 + ky * 3 + kx];
                    float acc[kGrid] = {};
                    for (int y = y0; y < y1; ++y) {
                        const float* gy = g + y * kGrid;
                        const float* s = src + (y + dy) * kGrid + dx;
                        float* ds = dsrc + (y + dy) * kGrid + dx;
                        for (int x = x0; x < x1; ++x) {
                            acc[x] += gy[x] * s[x];
                            ds[x] += wt * gy[x];
                        }
                    }
                    float sum = 0.0f;
                    for (uint32_t x = 0; x < kGrid; ++x) sum += acc[x];
                    dwc[ci * 9 + ky * 3 + kx] += sum;
                }
            }
        }
    }
}

} // namespace

void TrunkForward(const Model& m, const float* stem, uint32_t n, TrunkCache& cache, uint32_t threads) {
    const uint32_t C = m.cfg.channels, L = m.cfg.layers;
    const size_t plane = static_cast<size_t>(C) * kCells;
    cache.n = n;
    cache.stemPre.resize(n * plane);
    for (uint32_t l = 0; l <= L; ++l) cache.act[l].resize(n * plane);
    for (uint32_t l = 0; l < L; ++l) cache.pre[l].resize(n * plane);
    const float* P = m.params.data();
    const ParamLayout& lay = m.lay;
    ParallelRange(threads, n, [&](uint32_t b, uint32_t e, uint32_t) {
        for (uint32_t s = b; s < e; ++s) {
            const float* x = stem + static_cast<size_t>(s) * kStemC * kCells;
            float* sp = cache.stemPre.data() + s * plane;
            float* a0 = cache.act[0].data() + s * plane;
            for (uint32_t c = 0; c < C; ++c) {
                float* row = sp + static_cast<size_t>(c) * kCells;
                const float bias = P[lay.stemB + c];
                for (uint32_t i = 0; i < kCells; ++i) row[i] = bias;
                const float* wr = P + lay.stemW + static_cast<size_t>(c) * kStemC;
                for (uint32_t i = 0; i < kStemC; ++i) Axpy(wr[i], x + static_cast<size_t>(i) * kCells, row, kCells);
            }
            for (size_t i = 0; i < plane; ++i) a0[i] = Silu(sp[i]);
            for (uint32_t l = 0; l < L; ++l) {
                float* pre = cache.pre[l].data() + s * plane;
                const float* in = cache.act[l].data() + s * plane;
                float* out = cache.act[l + 1].data() + s * plane;
                Conv3x3Forward(in, P + lay.convW[l], P + lay.convB[l], C, static_cast<int>(m.cfg.dilation[l]), pre);
                for (size_t i = 0; i < plane; ++i) out[i] = in[i] + Silu(pre[i]);
            }
        }
    });
}

void TrunkBackward(const Model& m, const float* stem, const TrunkCache& cache, const float* dFeat, uint32_t n, float* grads, uint32_t threads) {
    const uint32_t C = m.cfg.channels, L = m.cfg.layers;
    const size_t plane = static_cast<size_t>(C) * kCells;
    const float* P = m.params.data();
    const ParamLayout& lay = m.lay;
    const uint32_t pieces = std::max(1u, std::min(threads, n));
    std::vector<std::vector<float>> local(pieces, std::vector<float>(lay.trunkCount, 0.0f));
    ParallelRange(pieces, n, [&](uint32_t b, uint32_t e, uint32_t t) {
        float* g = local[t].data();
        std::vector<float> dAct(plane), dPre(plane);
        for (uint32_t s = b; s < e; ++s) {
            std::memcpy(dAct.data(), dFeat + s * plane, plane * sizeof(float));
            for (uint32_t li = L; li-- > 0;) {
                const float* pre = cache.pre[li].data() + s * plane;
                for (size_t i = 0; i < plane; ++i) dPre[i] = dAct[i] * SiluGrad(pre[i]);
                Conv3x3Backward(cache.act[li].data() + s * plane, P + lay.convW[li], dPre.data(), C, static_cast<int>(m.cfg.dilation[li]),
                                dAct.data(), g + lay.convW[li], g + lay.convB[li]);
            }
            const float* sp = cache.stemPre.data() + s * plane;
            for (size_t i = 0; i < plane; ++i) dPre[i] = dAct[i] * SiluGrad(sp[i]);
            const float* x = stem + static_cast<size_t>(s) * kStemC * kCells;
            for (uint32_t c = 0; c < C; ++c) {
                const float* gr = dPre.data() + static_cast<size_t>(c) * kCells;
                float bs = 0.0f;
                for (uint32_t i = 0; i < kCells; ++i) bs += gr[i];
                g[lay.stemB + c] += bs;
                float* gw = g + lay.stemW + static_cast<size_t>(c) * kStemC;
                for (uint32_t i = 0; i < kStemC; ++i) gw[i] += Dot(gr, x + static_cast<size_t>(i) * kCells, kCells);
            }
        }
    });
    for (uint32_t t = 0; t < pieces; ++t) {
        const float* g = local[t].data();
        for (uint32_t i = 0; i < lay.trunkCount; ++i) grads[i] += g[i];
    }
}

// ---------------------------------------------------------------------------------------------
// The heads
// ---------------------------------------------------------------------------------------------
namespace {

// The numbers the dial head reads for a stroke centred in `cell`: the trunk's features there, the colour already on the canvas there, where
// the cell is, and how far the card is.
void DialInput(const Model& m, const float* feat, const float* stem, uint32_t cell, float* in) {
    const uint32_t C = m.cfg.channels;
    for (uint32_t c = 0; c < C; ++c) in[c] = feat[static_cast<size_t>(c) * kCells + cell];
    for (uint32_t ch = 0; ch < 3; ++ch) {
        float s = 0.0f;
        for (uint32_t px = 0; px < kCellPx * kCellPx; ++px) s += stem[static_cast<size_t>(px * 3 + ch) * kCells + cell];
        in[C + ch] = s * (1.0f / (kCellPx * kCellPx));
    }
    in[C + 3] = stem[48 * kCells + cell];
    in[C + 4] = stem[49 * kCells + cell];
    in[C + 5] = stem[50 * kCells + cell];
}

struct HeadScratch {
    std::vector<float> in, din, meanFeat, heatLogit, heatP, dl;
    std::vector<float> a, h;             // [kSlots][H]
    std::vector<float> p;                // [kSlots][kMaxRange]
    std::vector<float> dh, daNext;       // [H]
    std::vector<float> g;                // the gradients of this piece (the head parameters)
    double heatLoss = 0.0, dialLoss = 0.0;
    double slotLoss[kSlots] = {};
};

} // namespace

TrainStats HeadsStep(const Model& m, const float* feat, const float* stem, const BlockTarget* targets, uint32_t n, float* dFeat, float* headGrads,
                     uint32_t threads) {
    const uint32_t C = m.cfg.channels, H = m.cfg.hidden, HI = m.cfg.HeadIn();
    const ParamLayout& lay = m.lay;
    const float* P = m.params.data();
    const size_t plane = static_cast<size_t>(C) * kCells;
    const size_t headCount = lay.total - lay.trunkCount;
    const bool grads = dFeat != nullptr;
    uint32_t strokesTotal = 0;
    for (uint32_t s = 0; s < n; ++s) strokesTotal += targets[s].strokes;
    const float invHeat = n ? 1.0f / static_cast<float>(n) : 0.0f;
    const float invDial = strokesTotal ? 1.0f / (static_cast<float>(kSlots) * static_cast<float>(strokesTotal)) : 0.0f;
    const uint32_t pieces = std::max(1u, std::min(threads, n));
    std::vector<HeadScratch> scratch(pieces);
    for (HeadScratch& sc : scratch) {
        sc.in.resize(HI); sc.din.resize(HI); sc.meanFeat.resize(C); sc.heatLogit.resize(kWhere); sc.heatP.resize(kWhere); sc.dl.resize(kWhere);
        sc.a.resize(static_cast<size_t>(kSlots) * H); sc.h.resize(static_cast<size_t>(kSlots) * H);
        sc.p.resize(static_cast<size_t>(kSlots) * kMaxRange);
        sc.dh.resize(H); sc.daNext.resize(H);
        if (grads) sc.g.assign(headCount, 0.0f);
    }
    auto G = [&](HeadScratch& sc, uint32_t at) { return sc.g.data() + (at - lay.trunkCount); };

    ParallelRange(pieces, n, [&](uint32_t b, uint32_t e, uint32_t t) {
        HeadScratch& sc = scratch[t];
        for (uint32_t s = b; s < e; ++s) {
            const float* f = feat + s * plane;
            const float* st = stem + static_cast<size_t>(s) * kStemC * kCells;
            const BlockTarget& tg = targets[s];

            // ---- where: 256 cells and "finished"
            for (uint32_t c = 0; c < C; ++c) {
                float sum = 0.0f;
                const float* fc = f + static_cast<size_t>(c) * kCells;
                for (uint32_t j = 0; j < kCells; ++j) sum += fc[j];
                sc.meanFeat[c] = sum * (1.0f / kCells);
            }
            for (uint32_t j = 0; j < kCells; ++j) sc.heatLogit[j] = P[lay.heatB];
            for (uint32_t c = 0; c < C; ++c) Axpy(P[lay.heatW + c], f + static_cast<size_t>(c) * kCells, sc.heatLogit.data(), kCells);
            sc.heatLogit[kCells] = P[lay.stopB] + Dot(P + lay.stopW, sc.meanFeat.data(), C);
            const float lse = Softmax(sc.heatLogit.data(), kWhere, 1.0f, sc.heatP.data(), nullptr);
            float tcount[kWhere];   // how many strokes of the block are in each cell (and how many "finished")
            std::memset(tcount, 0, sizeof(tcount));
            for (uint32_t i = 0; i < tg.strokes; ++i) tcount[tg.cell[i]] += 1.0f;
            tcount[kCells] = static_cast<float>(kBlock - tg.strokes);
            {
                float mx = sc.heatLogit[0];
                for (uint32_t j = 1; j < kWhere; ++j) mx = std::max(mx, sc.heatLogit[j]);
                double loss = 0.0;
                for (uint32_t j = 0; j < kWhere; ++j) {
                    if (tcount[j] > 0.0f) loss -= static_cast<double>(tcount[j]) * (1.0 / kBlock) * (static_cast<double>(sc.heatLogit[j] - mx) - lse);
                }
                sc.heatLoss += loss;
            }
            float* dF = nullptr;
            if (grads) {
                dF = dFeat + s * plane;
                for (uint32_t j = 0; j < kWhere; ++j) sc.dl[j] = (sc.heatP[j] - tcount[j] * (1.0f / kBlock)) * invHeat;
                float dB = 0.0f;
                for (uint32_t j = 0; j < kCells; ++j) dB += sc.dl[j];
                G(sc, lay.heatB)[0] += dB;
                G(sc, lay.stopB)[0] += sc.dl[kCells];
                for (uint32_t c = 0; c < C; ++c) {
                    const float* fc = f + static_cast<size_t>(c) * kCells;
                    G(sc, lay.heatW)[c] += Dot(fc, sc.dl.data(), kCells);
                    G(sc, lay.stopW)[c] += sc.dl[kCells] * sc.meanFeat[c];
                    const float hw = P[lay.heatW + c];
                    const float extra = P[lay.stopW + c] * sc.dl[kCells] * (1.0f / kCells);
                    float* dfc = dF + static_cast<size_t>(c) * kCells;
                    for (uint32_t j = 0; j < kCells; ++j) dfc[j] = hw * sc.dl[j] + extra;
                }
            }

            // ---- the dials of every stroke of the block
            for (uint32_t i = 0; i < tg.strokes; ++i) {
                const uint32_t cell = tg.cell[i];
                DialInput(m, f, st, cell, sc.in.data());
                float* a = sc.a.data();
                float* hh = sc.h.data();
                // a[0] = b0 + W0 in
                for (uint32_t j = 0; j < H; ++j) a[j] = P[lay.b0 + j] + Dot(P + lay.w0 + static_cast<size_t>(j) * HI, sc.in.data(), HI);
                double strokeLoss = 0.0;
                for (uint32_t k = 0; k < kSlots; ++k) {
                    float* ak = a + static_cast<size_t>(k) * H;
                    float* hk = hh + static_cast<size_t>(k) * H;
                    if (k > 0) {
                        const float* prev = a + static_cast<size_t>(k - 1) * H;
                        const float* em = P + lay.emb[k - 1] + static_cast<size_t>(tg.slots[i][k - 1]) * H;
                        for (uint32_t j = 0; j < H; ++j) ak[j] = prev[j] + em[j];
                    }
                    for (uint32_t j = 0; j < H; ++j) hk[j] = Silu(ak[j]);
                    const uint32_t range = SlotRange(k);
                    float logits[kMaxRange];
                    for (uint32_t r = 0; r < range; ++r) logits[r] = P[lay.outB[k] + r] + Dot(P + lay.outW[k] + static_cast<size_t>(r) * H, hk, H);
                    float* pk = sc.p.data() + static_cast<size_t>(k) * kMaxRange;
                    float mx;
                    const float lse2 = Softmax(logits, range, 1.0f, pk, &mx);
                    uint32_t idx[9];
                    float wt[9];
                    const uint32_t nt = SlotTarget(k, tg.slots[i][k], idx, wt);
                    double slotNats = 0.0;
                    for (uint32_t q = 0; q < nt; ++q) slotNats -= static_cast<double>(wt[q]) * (static_cast<double>(logits[idx[q]] - mx) - lse2);
                    sc.slotLoss[k] += slotNats;
                    strokeLoss += slotNats;
                }
                sc.dialLoss += strokeLoss;
                if (!grads) continue;

                // ---- backward through the dial head, last slot first
                float* daNext = sc.daNext.data();
                std::fill(daNext, daNext + H, 0.0f);
                float* dh = sc.dh.data();
                for (uint32_t k = kSlots; k-- > 0;) {
                    const float* ak = a + static_cast<size_t>(k) * H;
                    const float* hk = hh + static_cast<size_t>(k) * H;
                    const uint32_t range = SlotRange(k);
                    float dl[kMaxRange];
                    const float* pk = sc.p.data() + static_cast<size_t>(k) * kMaxRange;
                    for (uint32_t r = 0; r < range; ++r) dl[r] = pk[r] * invDial;
                    uint32_t idx[9];
                    float wt[9];
                    const uint32_t nt = SlotTarget(k, tg.slots[i][k], idx, wt);
                    for (uint32_t q = 0; q < nt; ++q) dl[idx[q]] -= wt[q] * invDial;
                    float* gW = G(sc, lay.outW[k]);
                    float* gB = G(sc, lay.outB[k]);
                    std::fill(dh, dh + H, 0.0f);
                    for (uint32_t r = 0; r < range; ++r) {
                        gB[r] += dl[r];
                        Axpy(dl[r], hk, gW + static_cast<size_t>(r) * H, H);
                        Axpy(dl[r], P + lay.outW[k] + static_cast<size_t>(r) * H, dh, H);
                    }
                    // gradient into a[k]: what came back from the later slots plus what this slot's own hidden values need
                    for (uint32_t j = 0; j < H; ++j) daNext[j] += dh[j] * SiluGrad(ak[j]);
                    if (k > 0) {
                        float* gE = G(sc, lay.emb[k - 1]) + static_cast<size_t>(tg.slots[i][k - 1]) * H;
                        for (uint32_t j = 0; j < H; ++j) gE[j] += daNext[j];
                    }
                }
                // daNext is now the gradient into a[0] = b0 + W0 in
                float* gW0 = G(sc, lay.w0);
                float* gb0 = G(sc, lay.b0);
                std::fill(sc.din.begin(), sc.din.end(), 0.0f);
                for (uint32_t j = 0; j < H; ++j) {
                    gb0[j] += daNext[j];
                    Axpy(daNext[j], sc.in.data(), gW0 + static_cast<size_t>(j) * HI, HI);
                    Axpy(daNext[j], P + lay.w0 + static_cast<size_t>(j) * HI, sc.din.data(), HI);
                }
                for (uint32_t c = 0; c < C; ++c) dF[static_cast<size_t>(c) * kCells + cell] += sc.din[c];
            }
        }
    });

    TrainStats st;
    double heat = 0.0, dial = 0.0;
    for (uint32_t t = 0; t < pieces; ++t) {
        heat += scratch[t].heatLoss;
        dial += scratch[t].dialLoss;
        for (uint32_t k = 0; k < kSlots; ++k) st.slotLoss[k] += scratch[t].slotLoss[k];
    }
    if (strokesTotal) for (uint32_t k = 0; k < kSlots; ++k) st.slotLoss[k] /= strokesTotal;
    st.blocks = n;
    st.strokes = strokesTotal;
    st.heatLoss = n ? heat / n : 0.0;
    st.dialLoss = strokesTotal ? dial / (static_cast<double>(kSlots) * strokesTotal) : 0.0;
    st.loss = st.heatLoss + st.dialLoss;
    if (grads) {
        for (uint32_t t = 0; t < pieces; ++t) {
            const float* g = scratch[t].g.data();
            for (size_t i = 0; i < headCount; ++i) headGrads[i] += g[i];
        }
    }
    return st;
}

// ---------------------------------------------------------------------------------------------
// Adam and the trainer
// ---------------------------------------------------------------------------------------------
void AdamUpdate(float* p, const float* g, float* m, float* v, size_t count, float lr, float beta1, float beta2, float eps, double bias1,
                double bias2) {
    const float c1 = static_cast<float>(1.0 / bias1), c2 = static_cast<float>(1.0 / bias2);
    for (size_t i = 0; i < count; ++i) {
        m[i] = beta1 * m[i] + (1.0f - beta1) * g[i];
        v[i] = beta2 * v[i] + (1.0f - beta2) * g[i] * g[i];
        p[i] -= lr * (m[i] * c1) / (std::sqrt(v[i] * c2) + eps);
    }
}

float LearningRate(uint64_t step) {
    const double warm = std::min(1.0, static_cast<double>(step + 1) / 200.0);
    return static_cast<float>(0.001 * warm / (1.0 + static_cast<double>(step) / 30000.0));
}

TrainStats CpuTrainer::Evaluate(const Batch& b) {
    Model& m = m_model;
    TrunkForward(m, b.stem.data(), b.n, m_cache, m_threads);
    return HeadsStep(m, Features(m, m_cache), b.stem.data(), b.targets.data(), b.n, nullptr, nullptr, m_threads);
}

TrainStats CpuTrainer::Step(const Batch& b) {
    Model& m = m_model;
    const ParamLayout& lay = m.lay;
    TrunkForward(m, b.stem.data(), b.n, m_cache, m_threads);
    m_dFeat.resize(static_cast<size_t>(b.n) * m.cfg.channels * kCells);
    m_grads.assign(lay.total, 0.0f);
    TrainStats st = HeadsStep(m, Features(m, m_cache), b.stem.data(), b.targets.data(), b.n, m_dFeat.data(), m_grads.data() + lay.trunkCount, m_threads);
    TrunkBackward(m, b.stem.data(), m_cache, m_dFeat.data(), b.n, m_grads.data(), m_threads);
    double norm2 = 0.0;
    for (float g : m_grads) norm2 += static_cast<double>(g) * g;
    if (!std::isfinite(st.loss) || !std::isfinite(norm2)) {   // never let one bad batch poison the numbers
        st.loss = std::numeric_limits<double>::quiet_NaN();
        return st;
    }
    m.step += 1;
    const float lr = LearningRate(m.step) * lrScale;
    const double b1 = 1.0 - std::pow(0.9, static_cast<double>(m.step)), b2 = 1.0 - std::pow(0.999, static_cast<double>(m.step));
    AdamUpdate(m.params.data(), m_grads.data(), m.adamM.data(), m.adamV.data(), lay.total, lr, 0.9f, 0.999f, 1e-8f, b1, b2);
    m.samples += b.n;
    if (m.firstLoss == 0.0) m.firstLoss = st.loss;
    m.lastLoss = m.lastLoss == 0.0 ? st.loss : 0.98 * m.lastLoss + 0.02 * st.loss;
    return st;
}

// ---------------------------------------------------------------------------------------------
// Dreaming
// ---------------------------------------------------------------------------------------------
bool Dream(const Model& m, const DreamParams& dp, const PainterData::CompactCard* prefix, DreamResult& out,
           const std::function<bool(uint32_t)>& progress) {
    out = DreamResult();
    if (!m.Ready() || !m.cfg.Valid()) return false;
    const uint32_t C = m.cfg.channels, H = m.cfg.hidden, HI = m.cfg.HeadIn();
    const ParamLayout& lay = m.lay;
    const float* P = m.params.data();
    Rand rng(dp.seed);
    const float invT = 1.0f / std::min(3.0f, std::max(0.2f, dp.creativity));

    PainterData::CompactCard card;
    if (prefix) {
        card = *prefix;
    } else if (!m.startColours.empty()) {
        const uint32_t at = rng.Int(static_cast<uint32_t>(m.startColours.size() / 3));
        for (uint32_t i = 0; i < 3; ++i) card.bg[i] = m.startColours[at * 3 + i];
    } else {
        for (uint32_t i = 0; i < 3; ++i) card.bg[i] = static_cast<uint8_t>(rng.Int(128));
    }
    out.keptStrokes = card.Count();

    std::vector<float> canvas(static_cast<size_t>(kCanvas) * kCanvas * 3);
    {
        const std::vector<float> f = PainterData::FloatCard(card);
        StrokeCodec::PaintCard(f.data(), card.Count(), 0, card.Count(), kCanvas, true, canvas.data());
    }
    std::vector<float> stem(static_cast<size_t>(kStemC) * kCells);
    TrunkCache cache;
    std::vector<float> in(HI), a(H), hid(H), heatLogit(kWhere), heatP(kWhere), logits(kMaxRange), pk(kMaxRange);
    uint32_t k = card.Count();
    while (k < dp.maxStrokes) {
        BuildStem(canvas.data(), static_cast<float>(k) / kProgressNorm, stem.data());
        TrunkForward(m, stem.data(), 1, cache, 1);
        const float* f = Features(m, cache);
        // where: which cells get the next strokes, and is it finished
        std::vector<float> mean(C);
        for (uint32_t c = 0; c < C; ++c) {
            float sum = 0.0f;
            for (uint32_t j = 0; j < kCells; ++j) sum += f[static_cast<size_t>(c) * kCells + j];
            mean[c] = sum * (1.0f / kCells);
        }
        for (uint32_t j = 0; j < kCells; ++j) heatLogit[j] = P[lay.heatB];
        for (uint32_t c = 0; c < C; ++c) Axpy(P[lay.heatW + c], f + static_cast<size_t>(c) * kCells, heatLogit.data(), kCells);
        heatLogit[kCells] = P[lay.stopB] + Dot(P + lay.stopW, mean.data(), C);
        Softmax(heatLogit.data(), kWhere, invT, heatP.data(), nullptr);
        uint32_t cells[kBlock];
        uint32_t real = 0;
        for (uint32_t i = 0; i < kBlock; ++i) {
            const uint32_t j = Choose(heatP.data(), kWhere, rng.U());
            if (j < kCells) cells[real++] = j;
        }
        if (real == 0 || heatP[kCells] >= 0.8f) {
            out.finishedByModel = true;
            break;
        }
        real = std::min(real, dp.maxStrokes - k);
        std::vector<uint8_t> made;
        made.reserve(real * PainterData::kStrokeBytes);
        for (uint32_t i = 0; i < real; ++i) {
            DialInput(m, f, stem.data(), cells[i], in.data());
            uint8_t slots[kSlots];
            for (uint32_t j = 0; j < H; ++j) a[j] = P[lay.b0 + j] + Dot(P + lay.w0 + static_cast<size_t>(j) * HI, in.data(), HI);
            for (uint32_t s = 0; s < kSlots; ++s) {
                if (s > 0) {
                    const float* em = P + lay.emb[s - 1] + static_cast<size_t>(slots[s - 1]) * H;
                    for (uint32_t j = 0; j < H; ++j) a[j] += em[j];
                }
                for (uint32_t j = 0; j < H; ++j) hid[j] = Silu(a[j]);
                const uint32_t range = SlotRange(s);
                for (uint32_t r = 0; r < range; ++r) logits[r] = P[lay.outB[s] + r] + Dot(P + lay.outW[s] + static_cast<size_t>(r) * H, hid.data(), H);
                Softmax(logits.data(), range, invT, pk.data(), nullptr);
                slots[s] = static_cast<uint8_t>(Choose(pk.data(), range, rng.U()));
            }
            if (slots[4] == 0) slots[4] = 1;   // opacity 0 would be an empty stroke
            uint8_t d[PainterData::kStrokeBytes];
            const uint8_t xf = static_cast<uint8_t>(rng.Int(128)), yf = static_cast<uint8_t>(rng.Int(128));
            StrokeFromSlots(cells[i], slots, xf, yf, d);
            made.insert(made.end(), d, d + PainterData::kStrokeBytes);
        }
        // paint them on the canvas the Painter looks at
        {
            std::vector<float> f2(3 + made.size());
            f2[0] = f2[1] = f2[2] = 0.0f;
            for (size_t i = 0; i < made.size(); ++i) f2[3 + i] = made[i];
            StrokeCodec::PaintCard(f2.data(), real, 0, real, kCanvas, false, canvas.data());
        }
        card.strokes.insert(card.strokes.end(), made.begin(), made.end());
        k += real;
        out.madeStrokes += real;
        if (progress && !progress(k)) { out.cancelled = true; break; }
    }
    out.card = std::move(card);
    return true;
}

} // namespace Painter
} // namespace XboxOTFM
