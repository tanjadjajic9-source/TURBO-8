#include "PainterGpu.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

namespace XboxOTFM {
namespace Painter {

namespace {

PainterConstants Base(uint32_t n, uint32_t inC, uint32_t outC, uint32_t taps, uint32_t dil) {
    PainterConstants pc;
    pc.n = n;
    pc.inC = inC;
    pc.outC = outC;
    pc.taps = taps;
    pc.dil = dil;
    return pc;
}

std::string HexHr(HRESULT hr) {
    char buf[16] = {};
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned int>(hr));
    return std::string(buf);
}

} // namespace

bool PainterGpu::Fail(const std::string& what) {
    m_error = what;
    return false;
}

bool PainterGpu::Make(uint64_t floats, GpuBuffer& out, const char* what) {
    const HRESULT hr = m_gpu.CreateBuffer(std::max<uint64_t>(floats, 1) * 4, out);
    if (FAILED(hr)) return Fail(std::string("the graphics chip could not make the buffer for ") + what + " (HRESULT " + HexHr(hr) + ")");
    m_bytes += out.bytes;
    return true;
}

void PainterGpu::Release() {
    GpuBuffer* all[] = { &m_params, &m_adamM, &m_adamV, &m_grad, &m_stem, &m_stemPre, &m_dAct[0], &m_dAct[1], &m_dPre, &m_partial };
    for (GpuBuffer* b : all) {
        if (b->res) m_gpu.DestroyBuffer(*b);
    }
    for (GpuBuffer& b : m_act) {
        if (b.res) m_gpu.DestroyBuffer(b);
    }
    for (GpuBuffer& b : m_pre) {
        if (b.res) m_gpu.DestroyBuffer(b);
    }
    m_ready = false;
    m_maxBatch = 0;
    m_lastN = 0;
    m_bytes = 0;
}

bool PainterGpu::Setup(const Model& model, uint32_t maxBatch) {
    Release();
    m_error.clear();
    if (!model.Ready() || !model.cfg.Valid()) return Fail("the Painter has no numbers yet");
    if (maxBatch == 0 || maxBatch > kMaxGpuBatch) return Fail("the batch size is not supported by the chip buffers");
    if (!m_gpu.Ready()) return Fail("the graphics chip is not running");
    if (!m_gpu.PainterKernelsReady()) return Fail("the Painter's graphics programs are not loaded");
    m_cfg = model.cfg;
    m_lay = model.lay;
    m_maxBatch = maxBatch;
    const uint64_t C = m_cfg.channels;
    const uint64_t plane = static_cast<uint64_t>(maxBatch) * C * kCells;
    const uint64_t P = std::max<uint64_t>(C * C * 9 + C, C * kStemC + C);
    bool ok = Make(m_lay.trunkCount, m_params, "the trunk's weights") && Make(m_lay.trunkCount, m_adamM, "Adam m") &&
              Make(m_lay.trunkCount, m_adamV, "Adam v") && Make(m_lay.trunkCount, m_grad, "the gradients") &&
              Make(static_cast<uint64_t>(maxBatch) * kStemC * kCells, m_stem, "the input columns") && Make(plane, m_stemPre, "the stem") &&
              Make(plane, m_dAct[0], "the gradient (A)") && Make(plane, m_dAct[1], "the gradient (B)") && Make(plane, m_dPre, "the layer gradient") &&
              Make(static_cast<uint64_t>(maxBatch) * P, m_partial, "the partial sums");
    for (uint32_t l = 0; ok && l <= m_cfg.layers; ++l) ok = Make(plane, m_act[l], "a layer's output");
    for (uint32_t l = 0; ok && l < m_cfg.layers; ++l) ok = Make(plane, m_pre[l], "a layer's input sums");
    if (!ok) {
        const std::string why = m_error;
        Release();
        m_error = why;
        return false;
    }
    if (!UploadFrom(model)) {
        const std::string why = m_error;
        Release();
        m_error = why;
        return false;
    }
    m_ready = true;
    return true;
}

bool PainterGpu::UploadFrom(const Model& model) {
    if (!m_params.res) return Fail("the chip buffers are not made");
    if (!(model.cfg == m_cfg) || model.params.size() < m_lay.trunkCount || model.adamM.size() < m_lay.trunkCount ||
        model.adamV.size() < m_lay.trunkCount) {
        return Fail("the Painter does not fit the chip buffers");
    }
    const uint64_t bytes = static_cast<uint64_t>(m_lay.trunkCount) * 4;
    HRESULT hr = m_gpu.Upload(m_params, 0, model.params.data(), bytes);
    if (SUCCEEDED(hr)) hr = m_gpu.Upload(m_adamM, 0, model.adamM.data(), bytes);
    if (SUCCEEDED(hr)) hr = m_gpu.Upload(m_adamV, 0, model.adamV.data(), bytes);
    if (FAILED(hr)) return Fail("copying the trunk's numbers to the graphics chip failed (HRESULT " + HexHr(hr) + ")");
    return true;
}

bool PainterGpu::DownloadTo(Model& model) {
    if (!m_params.res) return Fail("the chip buffers are not made");
    if (!(model.cfg == m_cfg) || model.params.size() < m_lay.trunkCount || model.adamM.size() < m_lay.trunkCount ||
        model.adamV.size() < m_lay.trunkCount) {
        return Fail("the Painter does not fit the chip buffers");
    }
    const uint64_t bytes = static_cast<uint64_t>(m_lay.trunkCount) * 4;
    std::vector<float> p(m_lay.trunkCount), m(m_lay.trunkCount), v(m_lay.trunkCount);
    HRESULT hr = m_gpu.Download(m_params, 0, p.data(), bytes);
    if (SUCCEEDED(hr)) hr = m_gpu.Download(m_adamM, 0, m.data(), bytes);
    if (SUCCEEDED(hr)) hr = m_gpu.Download(m_adamV, 0, v.data(), bytes);
    if (FAILED(hr)) return Fail("copying the trunk's numbers from the graphics chip failed (HRESULT " + HexHr(hr) + ")");
    // never hand a broken set of numbers to the model (a chip that went wrong must not overwrite good numbers)
    for (uint32_t i = 0; i < m_lay.trunkCount; ++i) {
        if (!std::isfinite(p[i]) || !std::isfinite(m[i]) || !std::isfinite(v[i])) return Fail("the trunk's numbers on the graphics chip are not valid numbers");
    }
    std::memcpy(model.params.data(), p.data(), bytes);
    std::memcpy(model.adamM.data(), m.data(), bytes);
    std::memcpy(model.adamV.data(), v.data(), bytes);
    return true;
}

bool PainterGpu::DownloadGradients(std::vector<float>& out) {
    if (!m_grad.res) return Fail("the chip buffers are not made");
    out.resize(m_lay.trunkCount);
    const HRESULT hr = m_gpu.Download(m_grad, 0, out.data(), static_cast<uint64_t>(m_lay.trunkCount) * 4);
    if (FAILED(hr)) return Fail("copying the gradients from the graphics chip failed (HRESULT " + HexHr(hr) + ")");
    return true;
}

bool PainterGpu::Launch(GpuKernel kernel, const PainterConstants& pc, std::initializer_list<GpuBuffer*> srv,
                        std::initializer_list<GpuBuffer*> uav, uint64_t threads, double work) {
    GpuDispatch d;
    d.kernel = kernel;
    std::memcpy(static_cast<void*>(&d.cb), &pc, sizeof(pc));
    uint32_t i = 0;
    for (GpuBuffer* b : srv) d.srv[i++].buf = b;
    i = 0;
    for (GpuBuffer* b : uav) d.uav[i++].buf = b;
    GpuCore::SetLinearGrid(d, threads);
    d.work = work;
    const HRESULT hr = m_gpu.Dispatch(d);
    if (FAILED(hr)) return Fail(std::string("the graphics chip refused the program ") + GpuKernelName(kernel) + " (HRESULT " + HexHr(hr) + ")");
    return true;
}

bool PainterGpu::Forward(const float* stem, uint32_t n, std::vector<float>& features) {
    if (!m_ready) return Fail("the Painter's chip buffers are not ready");
    if (n == 0 || n > m_maxBatch) return Fail("the batch is larger than the chip buffers");
    const uint32_t C = m_cfg.channels, L = m_cfg.layers;
    HRESULT hr = m_gpu.Upload(m_stem, 0, stem, static_cast<uint64_t>(n) * kStemC * kCells * 4);
    if (FAILED(hr)) return Fail("copying the batch to the graphics chip failed (HRESULT " + HexHr(hr) + ")");
    // the stem: 51 numbers per cell -> C channels
    {
        PainterConstants pc = Base(n, kStemC, C, 1, 0);
        pc.res = 0;
        pc.wOff = m_lay.stemW;
        pc.bOff = m_lay.stemB;
        const uint64_t threads = static_cast<uint64_t>(n) * (C / 4) * kCells;
        if (!Launch(GpuKernel::PnConvFwd, pc, { &m_params, &m_stem }, { &m_stemPre, &m_act[0] }, threads, 2.0 * n * C * kCells * kStemC)) return false;
    }
    for (uint32_t l = 0; l < L; ++l) {
        PainterConstants pc = Base(n, C, C, 9, m_cfg.dilation[l]);
        pc.res = 1;
        pc.wOff = m_lay.convW[l];
        pc.bOff = m_lay.convB[l];
        const uint64_t threads = static_cast<uint64_t>(n) * (C / 4) * kCells;
        if (!Launch(GpuKernel::PnConvFwd, pc, { &m_params, &m_act[l] }, { &m_pre[l], &m_act[l + 1] }, threads, 2.0 * n * C * kCells * C * 9)) return false;
    }
    features.resize(static_cast<size_t>(n) * C * kCells);
    hr = m_gpu.Download(m_act[L], 0, features.data(), static_cast<uint64_t>(features.size()) * 4);
    if (FAILED(hr)) return Fail("copying the features from the graphics chip failed (HRESULT " + HexHr(hr) + ")");
    m_lastN = n;
    return true;
}

bool PainterGpu::Backward(const float* dFeat, uint32_t n, float lr, double bias1, double bias2) {
    if (!m_ready) return Fail("the Painter's chip buffers are not ready");
    if (n == 0 || n > m_maxBatch || n != m_lastN) return Fail("the batch of the backward pass is not the batch of the forward pass");
    const uint32_t C = m_cfg.channels, L = m_cfg.layers;
    const uint64_t elems = static_cast<uint64_t>(n) * C * kCells;
    HRESULT hr = m_gpu.Upload(m_dAct[0], 0, dFeat, elems * 4);
    if (FAILED(hr)) return Fail("copying the gradient to the graphics chip failed (HRESULT " + HexHr(hr) + ")");
    uint32_t cur = 0;   // m_dAct[cur] holds the gradient at the output of the layer that is handled next
    for (uint32_t li = L; li-- > 0;) {
        {
            PainterConstants pc = Base(n, C, C, 9, m_cfg.dilation[li]);
            pc.count = static_cast<uint32_t>(elems);
            if (!Launch(GpuKernel::PnPreGrad, pc, { &m_dAct[cur], &m_pre[li] }, { &m_dPre }, elems, 12.0 * elems)) return false;
        }
        {
            PainterConstants pc = Base(n, C, C, 9, m_cfg.dilation[li]);
            pc.wOff = m_lay.convW[li];
            const uint64_t threads = static_cast<uint64_t>(n) * (C / 4) * kCells;
            if (!Launch(GpuKernel::PnConvBwdIn, pc, { &m_dAct[cur], &m_dPre, &m_params }, { &m_dAct[1 - cur] }, threads, 2.0 * n * C * kCells * C * 9)) return false;
        }
        {
            PainterConstants pc = Base(n, C, C, 9, m_cfg.dilation[li]);
            const uint64_t P = static_cast<uint64_t>(C) * C * 9 + C;
            if (!Launch(GpuKernel::PnConvDW, pc, { &m_dPre, &m_act[li] }, { &m_partial }, static_cast<uint64_t>(n) * P, 2.0 * n * C * C * 9 * kCells)) return false;
            PainterConstants rc;
            rc.count = static_cast<uint32_t>(P);
            rc.off = m_lay.convW[li];
            rc.partials = n;
            if (!Launch(GpuKernel::PnReduce, rc, { &m_partial }, { &m_grad }, P, 2.0 * n * P)) return false;
        }
        cur = 1 - cur;
    }
    // the stem
    {
        PainterConstants pc = Base(n, kStemC, C, 1, 0);
        pc.count = static_cast<uint32_t>(elems);
        if (!Launch(GpuKernel::PnPreGrad, pc, { &m_dAct[cur], &m_stemPre }, { &m_dPre }, elems, 12.0 * elems)) return false;
        const uint64_t P = static_cast<uint64_t>(C) * kStemC + C;
        if (!Launch(GpuKernel::PnConvDW, pc, { &m_dPre, &m_stem }, { &m_partial }, static_cast<uint64_t>(n) * P, 2.0 * n * C * kStemC * kCells)) return false;
        PainterConstants rc;
        rc.count = static_cast<uint32_t>(P);
        rc.off = m_lay.stemW;
        rc.partials = n;
        if (!Launch(GpuKernel::PnReduce, rc, { &m_partial }, { &m_grad }, P, 2.0 * n * P)) return false;
    }
    // Adam over all the trunk's numbers
    {
        PainterConstants pc;
        pc.count = m_lay.trunkCount;
        pc.off = 0;
        pc.lr = lr;
        pc.beta1 = 0.9f;
        pc.beta2 = 0.999f;
        pc.eps = 1e-8f;
        pc.invBias1 = static_cast<float>(1.0 / bias1);
        pc.invBias2 = static_cast<float>(1.0 / bias2);
        if (!Launch(GpuKernel::PnAdam, pc, { &m_grad }, { &m_params, &m_adamM, &m_adamV }, m_lay.trunkCount, 12.0 * m_lay.trunkCount)) return false;
    }
    hr = m_gpu.FinishAndWait();
    if (FAILED(hr)) return Fail("the graphics chip did not finish the backward pass (HRESULT " + HexHr(hr) + ")");
    return true;
}

// ---------------------------------------------------------------------------------------------
// The step with the heads on the processor
// ---------------------------------------------------------------------------------------------
TrainStats GpuTrainer::Evaluate(const Batch& b, bool* ok) {
    if (ok) *ok = true;
    TrainStats st;
    if (b.n == 0 || b.n > m_gpu.MaxBatch() || !m_gpu.Ready() || !(m_model.cfg == m_gpu.Cfg())) {
        if (ok) *ok = false;
        return st;
    }
    if (!m_gpu.Forward(b.stem.data(), b.n, m_features)) {
        if (ok) *ok = false;
        return st;
    }
    return HeadsStep(m_model, m_features.data(), b.stem.data(), b.targets.data(), b.n, nullptr, nullptr, m_threads);
}

TrainStats GpuTrainer::Step(const Batch& b, bool* ok) {
    Model& m = m_model;
    const ParamLayout& lay = m.lay;
    if (ok) *ok = true;
    TrainStats st;
    if (b.n == 0 || b.n > m_gpu.MaxBatch() || !m_gpu.Ready() || !(m.cfg == m_gpu.Cfg())) {
        if (ok) *ok = false;
        return st;
    }
    if (!m_gpu.Forward(b.stem.data(), b.n, m_features)) {
        if (ok) *ok = false;
        return st;
    }
    m_dFeat.resize(static_cast<size_t>(b.n) * m.cfg.channels * kCells);
    m_headGrads.assign(lay.total - lay.trunkCount, 0.0f);
    st = HeadsStep(m, m_features.data(), b.stem.data(), b.targets.data(), b.n, m_dFeat.data(), m_headGrads.data(), m_threads);
    double norm2 = 0.0;
    for (float g : m_headGrads) norm2 += static_cast<double>(g) * g;
    for (float g : m_dFeat) norm2 += static_cast<double>(g) * g;
    if (!std::isfinite(st.loss) || !std::isfinite(norm2)) {   // never let one bad batch poison the numbers
        st.loss = std::numeric_limits<double>::quiet_NaN();
        return st;
    }
    const uint64_t step = m.step + 1;
    const float lr = LearningRate(step) * lrScale;
    const double b1 = 1.0 - std::pow(0.9, static_cast<double>(step)), b2 = 1.0 - std::pow(0.999, static_cast<double>(step));
    if (!m_gpu.Backward(m_dFeat.data(), b.n, lr, b1, b2)) {
        if (ok) *ok = false;
        return TrainStats();
    }
    m.step = step;
    AdamUpdate(m.params.data() + lay.trunkCount, m_headGrads.data(), m.adamM.data() + lay.trunkCount, m.adamV.data() + lay.trunkCount,
               lay.total - lay.trunkCount, lr, 0.9f, 0.999f, 1e-8f, b1, b2);
    m.samples += b.n;
    if (m.firstLoss == 0.0) m.firstLoss = st.loss;
    m.lastLoss = m.lastLoss == 0.0 ? st.loss : 0.98 * m.lastLoss + 0.02 * st.loss;
    return st;
}

// ---------------------------------------------------------------------------------------------
// Self-test
// ---------------------------------------------------------------------------------------------
bool PainterGpu::SelfTest(GpuCore& gpu, std::string* report) {
    auto say = [&](const std::string& s) { if (report) *report = s; };
    if (!gpu.Ready()) { say("the graphics chip is not running"); return false; }
    if (!gpu.PainterKernelsReady()) { say("the Painter's graphics programs are not loaded"); return false; }
    Config cfg;
    cfg.channels = 8;
    cfg.layers = 2;
    cfg.hidden = 8;
    Model m;
    m.Init(cfg, 12345);
    const uint32_t n = 3;
    // fixed pseudo-random input and output gradient (the same on every machine)
    uint64_t state = 0x9E3779B97F4A7C15ull;
    auto next = [&]() {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<float>((state >> 40) & 0xFFFFFF) / 16777216.0f;
    };
    std::vector<float> stem(static_cast<size_t>(n) * kStemC * kCells);
    for (float& v : stem) v = next() * 2.0f - 1.0f;
    std::vector<float> dFeat(static_cast<size_t>(n) * cfg.channels * kCells);
    for (float& v : dFeat) v = (next() - 0.5f) * 0.02f;

    TrunkCache cache;
    TrunkForward(m, stem.data(), n, cache, 1);
    const float* cpuFeat = Features(m, cache);
    std::vector<float> cpuGrad(m.lay.trunkCount, 0.0f);
    TrunkBackward(m, stem.data(), cache, dFeat.data(), n, cpuGrad.data(), 1);

    PainterGpu pg(gpu);
    if (!pg.Setup(m, n)) { say("the Painter's chip check could not start: " + pg.Error()); return false; }
    std::vector<float> gpuFeat;
    if (!pg.Forward(stem.data(), n, gpuFeat)) { say("the Painter's chip check failed in the forward pass: " + pg.Error()); return false; }
    double featErr = 0.0;
    for (size_t i = 0; i < gpuFeat.size(); ++i) {
        if (!std::isfinite(gpuFeat[i])) { say("the Painter's chip check: the chip produced a number that is not valid"); return false; }
        featErr = std::max(featErr, static_cast<double>(std::fabs(gpuFeat[i] - cpuFeat[i])) / (1.0 + std::fabs(cpuFeat[i])));
    }
    const float lr = 0.01f;
    const double b1 = 1.0 - 0.9, b2 = 1.0 - 0.999;
    if (!pg.Backward(dFeat.data(), n, lr, b1, b2)) { say("the Painter's chip check failed in the backward pass: " + pg.Error()); return false; }
    std::vector<float> gpuGrad;
    if (!pg.DownloadGradients(gpuGrad)) { say("the Painter's chip check could not read the gradients: " + pg.Error()); return false; }
    double gradMax = 0.0, gradErr = 0.0;
    for (float g : cpuGrad) gradMax = std::max(gradMax, static_cast<double>(std::fabs(g)));
    for (size_t i = 0; i < gpuGrad.size(); ++i) {
        if (!std::isfinite(gpuGrad[i])) { say("the Painter's chip check: the chip produced a gradient that is not valid"); return false; }
        gradErr = std::max(gradErr, static_cast<double>(std::fabs(gpuGrad[i] - cpuGrad[i])));
    }
    gradErr /= (gradMax + 1e-12);
    // the Adam step: the chip's new weights against the processor's Adam applied to the chip's own gradients
    Model after = m;
    if (!pg.DownloadTo(after)) { say("the Painter's chip check could not read the weights: " + pg.Error()); return false; }
    std::vector<float> expect(m.params.begin(), m.params.begin() + m.lay.trunkCount);
    std::vector<float> em(m.lay.trunkCount, 0.0f), ev(m.lay.trunkCount, 0.0f);
    AdamUpdate(expect.data(), gpuGrad.data(), em.data(), ev.data(), m.lay.trunkCount, lr, 0.9f, 0.999f, 1e-8f, b1, b2);
    double adamErr = 0.0;
    for (uint32_t i = 0; i < m.lay.trunkCount; ++i) adamErr = std::max(adamErr, static_cast<double>(std::fabs(after.params[i] - expect[i])));
    char buf[320];
    std::snprintf(buf, sizeof(buf), "features differ by %.1e, gradients by %.1e (relative to the largest), Adam step by %.1e", featErr, gradErr, adamErr);
    if (featErr > 2e-3 || gradErr > 5e-3 || adamErr > 1e-4) {
        say(std::string("the Painter's chip check FAILED: ") + buf);
        return false;
    }
    say(std::string("the Painter's chip check passed: ") + buf);
    return true;
}

} // namespace Painter
} // namespace XboxOTFM
