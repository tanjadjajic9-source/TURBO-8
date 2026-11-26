#pragma once
// The Painter's trunk on the graphics chip (Stage C): the heavy part of one training step - the forward pass, the backward pass and the
// Adam update of the trunk's numbers - runs as the programs of Painter.hlsl, through the same chip plumbing (GpuCore) as the converter.
// The two small heads stay on the processor (PainterNet.cpp). One step looks like this (GpuTrainer::Step):
//   1. the input columns of the batch go to the chip, the chip runs the trunk and the features come back,
//   2. the processor works out the loss, the gradient at the features and the heads' own gradients,
//   3. that gradient goes to the chip, which runs the trunk backwards and applies Adam to the trunk's weights.
// While the chip trains, IT owns the trunk's numbers (weights and Adam state): the copy in the Model is old until DownloadTo() is called
// (before saving, and before the processor dreams). Everything here is plain C++ over GpuCore, so the developer tests run it against the
// software chip.

#include "GpuCore.h"
#include "PainterNet.h"

#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

namespace XboxOTFM {
namespace Painter {

// 27 DWORDs. Must match `cbuffer PainterConstants` in Painter.hlsl field for field.
struct PainterConstants {
    uint32_t n = 0;          // gN
    uint32_t inC = 0;        // gInC
    uint32_t outC = 0;       // gOutC
    uint32_t taps = 1;       // gTaps
    uint32_t dil = 0;        // gDil
    uint32_t res = 0;        // gRes
    uint32_t wOff = 0;       // gWOff
    uint32_t bOff = 0;       // gBOff
    uint32_t count = 0;      // gCount
    uint32_t off = 0;        // gOff
    uint32_t partials = 0;   // gPartials
    uint32_t spare[4] = {};  // gSpare11 .. gSpare14
    float lr = 0.0f;         // gLr
    float beta1 = 0.0f;      // gBeta1
    float beta2 = 0.0f;      // gBeta2
    float eps = 0.0f;        // gEps
    float invBias1 = 0.0f;   // gInvBias1
    float invBias2 = 0.0f;   // gInvBias2
    float spareF[6] = {};    // gSpareF21 .. gSpareF26
};
static_assert(sizeof(PainterConstants) == sizeof(StrokeConstants), "PainterConstants must be exactly 27 DWORDs (it is sent as root constants)");

constexpr uint32_t kMaxGpuBatch = 256;   // the largest batch the chip buffers are made for

class PainterGpu {
public:
    explicit PainterGpu(GpuCore& gpu) : m_gpu(gpu) {}
    ~PainterGpu() { Release(); }
    PainterGpu(const PainterGpu&) = delete;
    PainterGpu& operator=(const PainterGpu&) = delete;

    // True when the chip is up and all six Painter programs are loaded (nothing is made yet).
    bool Available() const { return m_gpu.PainterKernelsReady(); }

    // Makes the buffers for batches of up to maxBatch samples (<= kMaxGpuBatch) and copies the trunk's numbers (weights and Adam state) of
    // the model to the chip. Releases what it had before. On failure nothing stays allocated and Error() says why.
    bool Setup(const Model& model, uint32_t maxBatch);
    void Release();
    bool Ready() const { return m_ready; }
    uint32_t MaxBatch() const { return m_maxBatch; }
    const Config& Cfg() const { return m_cfg; }
    uint64_t BytesInUse() const { return m_bytes; }

    // The trunk's forward pass for n samples (n <= MaxBatch). stem: n * kStemC * kCells numbers. features: gets n * channels * kCells numbers.
    bool Forward(const float* stem, uint32_t n, std::vector<float>& features);
    // The trunk's backward pass and Adam update for the n samples of the last Forward. dFeat: n * channels * kCells numbers, the gradient at
    // the features. bias1 / bias2 are 1 - beta^step (as the processor's Adam uses them). The gradients stay on the chip (DownloadGradients).
    bool Backward(const float* dFeat, uint32_t n, float lr, double bias1, double bias2);

    // The trunk's numbers (the first lay.trunkCount of params, adamM, adamV) between the chip and the model. The model must have the
    // configuration that Setup() was given.
    bool DownloadTo(Model& model);
    bool UploadFrom(const Model& model);
    // The trunk gradients of the last Backward (lay.trunkCount numbers).
    bool DownloadGradients(std::vector<float>& out);

    // Words for the screen / the log when something returned false.
    const std::string& Error() const { return m_error; }

    // A quick check that the chip computes the trunk like the processor does: a small model, a few samples, forward features, gradients and
    // the Adam step compared with the processor's. Fills `report` with one line either way. Uses its own small buffers.
    static bool SelfTest(GpuCore& gpu, std::string* report);

private:
    bool Launch(GpuKernel kernel, const PainterConstants& pc, std::initializer_list<GpuBuffer*> srv, std::initializer_list<GpuBuffer*> uav,
                uint64_t threads, double work);
    bool Fail(const std::string& what);
    bool Make(uint64_t floats, GpuBuffer& out, const char* what);

    GpuCore& m_gpu;
    bool m_ready = false;
    Config m_cfg;
    ParamLayout m_lay;
    uint32_t m_maxBatch = 0;
    uint32_t m_lastN = 0;
    uint64_t m_bytes = 0;
    std::string m_error;

    GpuBuffer m_params, m_adamM, m_adamV, m_grad;
    GpuBuffer m_stem, m_stemPre;
    GpuBuffer m_act[kMaxLayers + 1];
    GpuBuffer m_pre[kMaxLayers];
    GpuBuffer m_dAct[2], m_dPre, m_partial;
};

// The training step of the Painter with the trunk on the chip and the heads on the processor. The same contract as CpuTrainer.
class GpuTrainer {
public:
    GpuTrainer(Model& model, PainterGpu& gpu, uint32_t threads) : m_model(model), m_gpu(gpu), m_threads(threads) {}
    // One step. When the chip fails, ok is set to false and the model is NOT changed by that step (the stats are empty).
    TrainStats Step(const Batch& batch, bool* ok);
    // Loss only.
    TrainStats Evaluate(const Batch& batch, bool* ok);
    float lrScale = 1.0f;
private:
    Model& m_model;
    PainterGpu& m_gpu;
    uint32_t m_threads;
    std::vector<float> m_features, m_dFeat, m_headGrads;
};

} // namespace Painter
} // namespace XboxOTFM
