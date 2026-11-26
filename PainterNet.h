#pragma once
// The Painter's brain on the processor (Stage C). No Windows code, so everything is tested natively.
//
// What it learns: "given the canvas as painted so far, which strokes come next?" - the cards the converter made are the examples. A canvas
// of 64 x 64 pixels is cut into 16 x 16 cells of 4 x 4 pixels. Every cell becomes one input column (its 16 pixels, where the cell is, and
// how far the card is), a small stack of convolutions (the TRUNK: a 1 x 1 stem and a few dilated 3 x 3 layers with shortcuts) turns the
// columns into features, and two small heads read them:
//   * the WHERE head gives every cell a score for "the next stroke is centred in this cell" and one more score for "the painting is
//     finished" (257 choices in all). The next block of kBlock strokes is learned as a mix of those choices.
//   * the DIAL head takes the features of a chosen cell and writes the 12 dials of the stroke one dial after the other, every dial
//     knowing the dials before it (so colour, size and shape agree with each other). Each dial is a choice among 128 values.
// Dreaming picks cells and dials by chance (the Creativity number is the temperature of that chance), paints the strokes, looks at the
// new canvas and goes on. The trunk is the heavy part (it runs on the graphics chip when training, see Painter.hlsl and PainterGpu); the
// heads are small and always run here on the processor.
//
// Everything about the model that must not drift between this code, the chip code and the file is in Config / ParamLayout below.

#include "PainterData.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace XboxOTFM {
namespace Painter {

// ---- the fixed geometry of this version ----
constexpr uint32_t kCanvas = 64;                 // canvas pixels on a side
constexpr uint32_t kCellPx = 4;                  // pixels on a side of one cell
constexpr uint32_t kGrid = kCanvas / kCellPx;    // 16 cells on a side
constexpr uint32_t kCells = kGrid * kGrid;       // 256
constexpr uint32_t kStemC = 3 * kCellPx * kCellPx + 3;   // 51: 16 pixels x RGB, the cell's x and y, the progress
constexpr uint32_t kSlots = 10;                  // choices the dial head makes for one stroke, in the order it makes them (see SlotsFromStroke)
constexpr uint32_t kBlock = 8;                   // strokes in one training block
constexpr uint32_t kMaxLayers = 4;
constexpr uint32_t kWhere = kCells + 1;          // 256 cells + "finished"
constexpr float kProgressNorm = 500.0f;          // progress = strokes painted so far / this
constexpr uint32_t kMaxStartColours = 4096;

struct Config {
    uint32_t channels = 64;                      // C: width of the trunk
    uint32_t layers = 3;                         // dilated 3 x 3 layers (1 .. kMaxLayers)
    uint32_t hidden = 128;                       // H: width of the dial head
    uint32_t dilation[kMaxLayers] = { 1, 2, 4, 8 };
    uint32_t HeadIn() const { return channels + 6; }   // features of the cell, its mean colour (3), its x and y, the progress
    bool Valid() const;
    bool operator==(const Config& o) const;
};

// How many values slot `slot` of the dial head can take (the slots are not in card order, see SlotsFromStroke).
uint32_t SlotRange(uint32_t slot);
// A stroke's 12 dials (card order) -> the cell it is centred in (the top 4 bits of both coarse position dials) and its 10 slot values:
// Size, Aspect, Angle, Softness, Opacity, Red, Green, Blue, then the low 3 bits of X coarse and of Y coarse (where inside the cell).
// The two fine position dials are left out on purpose: they move the stroke by less than a hundredth of a pixel, there is nothing to learn.
void SlotsFromStroke(const uint8_t* d12, uint32_t* cell, uint8_t* slots);
// The other way round: the 12 dials in card order. The fine position dials are given by the caller (a dream picks them by chance).
void StrokeFromSlots(uint32_t cell, const uint8_t* slots, uint8_t xFine, uint8_t yFine, uint8_t* d12);

// Where every parameter lives in the one flat list (the trunk first, so the chip can own the first trunkCount numbers).
struct ParamLayout {
    uint32_t stemW = 0, stemB = 0;               // [C][kStemC], [C]
    uint32_t convW[kMaxLayers] = {}, convB[kMaxLayers] = {};   // [C][C][3][3], [C]
    uint32_t trunkCount = 0;
    uint32_t heatW = 0, heatB = 0;               // [C], 1
    uint32_t stopW = 0, stopB = 0;               // [C], 1
    uint32_t w0 = 0, b0 = 0;                     // [H][HeadIn], [H]
    uint32_t emb[kSlots] = {};                   // [range][H]   (the last slot has none: what a slot chose is fed to the slots after it)
    uint32_t outW[kSlots] = {}, outB[kSlots] = {};   // [range][H], [range]
    uint32_t total = 0;
    static ParamLayout Make(const Config& cfg);
};

// ---- one block of the card as a training target ----
struct BlockTarget {
    uint32_t strokes = 0;                        // real strokes in the block (0 .. kBlock); the rest of the block counts as "finished"
    uint8_t cell[kBlock] = {};
    uint8_t slots[kBlock][kSlots] = {};
};

struct Batch {
    uint32_t n = 0;
    std::vector<float> stem;                     // n * kStemC * kCells
    std::vector<BlockTarget> targets;            // n
};

struct TrainStats {
    double heatLoss = 0.0;                       // nats per block
    double dialLoss = 0.0;                       // nats per dial
    double loss = 0.0;                           // what is trained: heatLoss + dialLoss
    uint32_t blocks = 0;
    uint32_t strokes = 0;
    double slotLoss[kSlots] = {};                // nats per stroke of every dial slot (Size, Aspect, Angle, Softness, Opacity, Red, Green, Blue, X, Y)
};

// The canvas (kCanvas x kCanvas x 3 floats, 0..1) and the progress -> the input columns [kStemC][kGrid][kGrid].
void BuildStem(const float* canvas, float progress, float* stem);
// The training block that starts at stroke `first` of a card (floats: 3 + 12 * n numbers are in `card`, n = strokes).
void MakeBlockTarget(const uint8_t* strokes12, uint32_t n, uint32_t first, BlockTarget& out);

// Draws batches from the cards first .. first + count - 1 of a pack: for every card a few blocks at random places; the canvas of a block is
// the card painted up to its start. The pack must stay unchanged (and alive) while the BatchMaker is used. The same seed gives the same
// batches. Not thread-safe (use one BatchMaker per thread).
class BatchMaker {
public:
    BatchMaker(const PainterData::CardPack& pack, uint32_t first, uint32_t count, uint64_t seed);
    // Makes `batchSize` samples out of batchSize / blocksPerCard cards.
    void Next(uint32_t batchSize, uint32_t blocksPerCard, Batch& out);
    size_t Cards() const { return m_count; }
    uint64_t StrokesInCards() const { return m_strokes; }
private:
    const PainterData::CardPack* m_pack;
    uint32_t m_first = 0, m_count = 0;
    uint64_t m_state;
    uint64_t m_strokes = 0;
    uint64_t NextRand();
};

// ---- the model ----
class Model {
public:
    Config cfg;
    ParamLayout lay;
    std::vector<float> params;
    std::vector<float> adamM, adamV;
    uint64_t step = 0;                           // training steps done
    uint64_t samples = 0;                        // training blocks seen
    std::vector<uint8_t> startColours;           // red, green, blue triples taken from the training cards (the start colours of dreams, at most kMaxStartColours)
    double firstLoss = 0.0, lastLoss = 0.0;      // for the screens

    // Random start (He-style weights). Keeps nothing of the old values.
    void Init(const Config& config, uint32_t seed);
    bool Ready() const { return !params.empty(); }

    // The file: "OTPN" | u32 version (1) | config | step, samples, losses | start colours | params | Adam m, v | CRC-32.
    std::vector<uint8_t> Serialize(bool withAdam = true) const;
    static bool Parse(const uint8_t* bytes, size_t size, Model& out, std::string* error);
    bool Save(const std::string& path, std::string* error = nullptr) const;   // through a temporary file and a rename
    bool Load(const std::string& path, std::string* error = nullptr);

    // Fills startColours with the start colours of the cards first .. first + count - 1 of a pack (at most kMaxStartColours, evenly spread).
    void CollectStartColours(const PainterData::CardPack& pack, uint32_t first, uint32_t count);
};

// ---- the trunk on the processor ----
struct TrunkCache {
    uint32_t n = 0;
    std::vector<float> stemPre;                  // [n][C][cells]
    std::vector<float> act[kMaxLayers + 1];      // act[0] = after the stem, act[l + 1] = after layer l
    std::vector<float> pre[kMaxLayers];
};
// Runs the trunk for n columns sets; the features (act[layers]) stay in the cache. threads <= 1 runs on the calling thread.
void TrunkForward(const Model& m, const float* stem, uint32_t n, TrunkCache& cache, uint32_t threads);
// Adds the gradients of the trunk parameters to grads (size lay.trunkCount, zero it first). dFeat = gradient of the features.
void TrunkBackward(const Model& m, const float* stem, const TrunkCache& cache, const float* dFeat, uint32_t n, float* grads, uint32_t threads);
inline const float* Features(const Model& m, const TrunkCache& c) { return c.act[m.cfg.layers].data(); }

// ---- the heads on the processor ----
// Loss (and, when dFeat is not null, the gradients) of both heads for n samples. headGrads has lay.total - lay.trunkCount numbers (zero it
// first; the numbers are for params[lay.trunkCount ...]). dFeat (n * C * kCells) is overwritten. Returns the averages over the samples.
TrainStats HeadsStep(const Model& m, const float* feat, const float* stem, const BlockTarget* targets, uint32_t n, float* dFeat,
                     float* headGrads, uint32_t threads);

// ---- Adam ----
void AdamUpdate(float* p, const float* g, float* m, float* v, size_t count, float lr, float beta1, float beta2, float eps, double bias1,
                double bias2);
float LearningRate(uint64_t step);               // the schedule used by every trainer (warm-up, then a slow decay)

// ---- the whole step on the processor (used when the chip is not there, and by the tests) ----
class CpuTrainer {
public:
    CpuTrainer(Model& model, uint32_t threads) : m_model(model), m_threads(threads) {}
    TrainStats Step(const Batch& batch);
    // Loss only (no change to the model).
    TrainStats Evaluate(const Batch& batch);
    float lrScale = 1.0f;                        // multiplies the learning rate of LearningRate() (the tests and experiments use it)
private:
    Model& m_model;
    uint32_t m_threads;
    TrunkCache m_cache;
    std::vector<float> m_dFeat, m_grads;
};

// ---- dreaming ----
struct DreamParams {
    uint32_t seed = 1;
    float creativity = 1.0f;                     // the temperature of every choice: below 1 plays safe, above 1 is adventurous
    uint32_t maxStrokes = 600;                   // stops at this many strokes at the latest (the cards of the Low level have about 500)
};
struct DreamResult {
    PainterData::CompactCard card;               // the finished card (kept strokes first)
    uint32_t keptStrokes = 0;                    // strokes taken over from the prefix
    uint32_t madeStrokes = 0;                    // strokes the Painter wrote
    bool finishedByModel = false;                // it chose to stop (otherwise it ran into maxStrokes or was cancelled)
    bool cancelled = false;
};
// Paints on from `prefix` (a start colour and the strokes to keep) or from a start colour of the model when prefix is null. progress is
// called after every block with the number of strokes so far; return false to cancel. The result depends only on the model and the
// parameters (never on timing or threads).
bool Dream(const Model& m, const DreamParams& params, const PainterData::CompactCard* prefix, DreamResult& out,
           const std::function<bool(uint32_t)>& progress = std::function<bool(uint32_t)>());

// The canvas of a card prefix painted at kCanvas pixels (floats 0..1), as the Painter sees it.
void RenderCanvas(const PainterData::CompactCard& card, uint32_t strokes, float* canvas);

} // namespace Painter
} // namespace XboxOTFM
