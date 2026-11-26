// The C file functions are not used here, but the Xbox build treats the "unsafe" warnings of Microsoft's compiler as errors, so the warning
// is switched off before any header is read (the same as in the other files).
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS 1
#endif

#include "PainterService.h"

#include "StrokeCodec.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <system_error>

namespace XboxOTFM {

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kMinTrainCards = 8;          // the least cards a training run needs (after the held-back ones)
constexpr uint32_t kBatchSize = 64;             // training blocks per step
constexpr uint32_t kBlocksPerCard = 8;          // blocks taken from one card for one batch
constexpr uint32_t kGpuMaxBatch = 128;          // the chip buffers are made for this many blocks (the held-back batches use it)
constexpr uint32_t kEvalSamples = 128;
constexpr uint32_t kEvalBatches = 2;
constexpr size_t kMaxHistory = 200;
constexpr uint64_t kChipBudgetBytes = 512ull * 1024 * 1024;   // chip memory one group of shape pictures may use (same as the converter's)
constexpr uint32_t kMaxGroup = 32;
constexpr double kPackSaveSeconds = 60.0;       // the shape pack is saved at least this often while it grows
constexpr double kLogEverySeconds = 30.0;
constexpr uint32_t kShapePictureSize = 128;
constexpr uint32_t kMaxKeptStrokes = 450;       // the Painter was taught on pictures of about 500 strokes: it never carries on from more
constexpr uint32_t kDreamMaxStrokes = 600;      // a dream stops at this many NEW strokes at the latest
constexpr uint32_t kBadBatchLimit = 25;         // this many unusable training steps in a row end the run

double SecondsBetween(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double>(b - a).count();
}
double SecondsSince(Clock::time_point t) {
    return SecondsBetween(t, Clock::now());
}

std::string CountText(uint64_t n) {
    std::string s = std::to_string(n);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<size_t>(i), ",");
    return s;
}

std::string FixedText(double v, int digits) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", digits, v);
    return buf;
}

std::string DurationText(double seconds) {
    char buf[64];
    if (seconds < 0.0) return "-";
    if (seconds < 60.0) {
        std::snprintf(buf, sizeof(buf), seconds < 10.0 ? "%.1f s" : "%.0f s", seconds);
        return buf;
    }
    const int total = static_cast<int>(seconds + 0.5);
    if (total < 3600) {
        std::snprintf(buf, sizeof(buf), "%d min %d s", total / 60, total % 60);
        return buf;
    }
    std::snprintf(buf, sizeof(buf), "%d h %d min", total / 3600, (total / 60) % 60);
    return buf;
}

std::string HexText(HRESULT hr) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned int>(hr));
    return buf;
}

uint64_t Mix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

uint32_t Mix32(uint64_t x) {
    return static_cast<uint32_t>(Mix64(x) >> 16);
}

// The seed of shape picture number `index` (the same index always gives the same picture, so a shape pack can be made in several runs).
uint64_t ShapeSeed(uint64_t index) {
    return 0x5348415045000000ull + index;
}

// A card that cannot be read is renamed (not deleted, not overwritten by the next save).
void MoveAside(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(path + ".bad", ec);
    ec.clear();
    std::filesystem::rename(path, path + ".bad", ec);
}

// A different number for every card the Painter makes (the card's file name comes from it).
uint64_t CardHash(uint32_t kind, uint32_t seed, uint64_t modelStep, uint32_t creativity, uint32_t keep, const std::string& source) {
    uint64_t h = Mix64(0x504E5452ull ^ kind);
    h = Mix64(h ^ seed);
    h = Mix64(h ^ modelStep);
    h = Mix64(h ^ ((static_cast<uint64_t>(creativity) << 16) | keep));
    for (unsigned char c : source) h = Mix64(h ^ c);
    return h;
}

} // namespace

const char* CardPresetName(uint32_t preset) {
    if (preset == kPresetDreamed) return "Dreamed";
    if (preset >= kPresetRemix) return "Image to image";
    return PresetName(preset);
}

const char* PainterJobName(PainterJobKind kind) {
    switch (kind) {
        case PainterJobKind::Shapes: return "shapes";
        case PainterJobKind::Train: return "train";
        case PainterJobKind::Dream: return "dream";
        case PainterJobKind::Image: return "image";
        default: return "none";
    }
}

const char* PainterStateName(PainterState state) {
    switch (state) {
        case PainterState::Working: return "working";
        case PainterState::Stopping: return "stopping";
        case PainterState::Problem: return "problem";
        default: return "idle";
    }
}

// ---------------------------------------------------------------------------------------------
// The examples for training are made on a thread of their own, a few batches ahead, so that the chip never waits for them
// ---------------------------------------------------------------------------------------------
class PainterService::BatchQueue {
public:
    enum class PopResult { Got, Timeout, Dead };

    BatchQueue(const PainterData::CardPack& pack, uint32_t first, uint32_t count, uint64_t seed, uint32_t batch, uint32_t perCard, size_t depth)
        : m_maker(pack, first, count, seed), m_batch(batch), m_perCard(perCard), m_depth(std::max<size_t>(1, depth)) {
        m_thread = std::thread([this]() { Producer(); });
    }
    ~BatchQueue() { Stop(); }
    BatchQueue(const BatchQueue&) = delete;
    BatchQueue& operator=(const BatchQueue&) = delete;

    void Stop() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_cv.notify_all();
        if (m_thread.joinable()) m_thread.join();
    }

    // Waits (at most about a tenth of a second) for the next batch.
    PopResult Pop(Painter::Batch& out, double* waitedSeconds) {
        const auto t0 = Clock::now();
        PopResult result = PopResult::Timeout;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait_for(lock, std::chrono::milliseconds(100), [this]() { return !m_queue.empty() || m_stop || m_failed; });
            if (!m_queue.empty()) {
                out = std::move(m_queue.front());
                m_queue.pop_front();
                result = PopResult::Got;
            } else if (m_failed || m_stop) {
                result = PopResult::Dead;
            }
        }
        m_cv.notify_all();
        if (waitedSeconds) *waitedSeconds = SecondsSince(t0);
        return result;
    }

private:
    void Producer() {
        try {
            for (;;) {
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_cv.wait(lock, [this]() { return m_stop || m_queue.size() < m_depth; });
                    if (m_stop) return;
                }
                Painter::Batch b;
                m_maker.Next(m_batch, m_perCard, b);
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_stop) return;
                    m_queue.push_back(std::move(b));
                }
                m_cv.notify_all();
            }
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_failed = true;
            }
            m_cv.notify_all();
        }
    }

    Painter::BatchMaker m_maker;
    uint32_t m_batch, m_perCard;
    size_t m_depth;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Painter::Batch> m_queue;
    bool m_stop = false;
    bool m_failed = false;
    std::thread m_thread;
};

// ---------------------------------------------------------------------------------------------
// Construction, files, status
// ---------------------------------------------------------------------------------------------
PainterService::PainterService(PainterDeps deps) : m_d(std::move(deps)) {
    m_folder = m_d.root + "/painter";
    const unsigned hw = std::thread::hardware_concurrency();
    m_threads = std::clamp<uint32_t>(hw > 1 ? hw - 1 : 1, 1, 6);
}

PainterService::~PainterService() {
    Shutdown();
}

template <class F> void PainterService::Update(F&& f) {
    std::lock_guard<std::mutex> lock(m_mutex);
    f(m_status);
    ++m_status.version;
}

void PainterService::LogLine(const std::string& line) const {
    if (m_d.log) m_d.log("[Painter] " + line);
}

void PainterService::ToastLine(const std::string& level, const std::string& text) const {
    if (m_d.toast) m_d.toast(level, text);
}

void PainterService::NotifyChipProblem(bool deviceLost, bool faulted) const {
    if (m_d.onChipProblem) m_d.onChipProblem(deviceLost, faulted);
}

bool PainterService::StopRequested() const {
    return m_stopJob.load() || m_quit.load();
}

bool PainterService::ChipStopRequested() const {
    return m_d.chipStop && m_d.chipStop->load();
}

void PainterService::LoadFiles() {
    std::error_code ec;
    if (std::filesystem::exists(ModelPath(), ec)) {
        std::string err;
        Painter::Model loaded;
        if (loaded.Load(ModelPath(), &err)) {
            m_model = std::move(loaded);
            LogLine("The Painter was loaded: " + CountText(m_model.step) + " learning steps so far.");
        } else {
            LogLine("The saved Painter could not be read (" + err + "). It was set aside as model.otpn.bad and the Painter starts from scratch.");
            ToastLine("warn", "The saved Painter could not be read, so it starts again from scratch.");
            MoveAside(ModelPath());
        }
    }
    ec.clear();
    if (std::filesystem::exists(ShapesPath(), ec)) {
        std::string err;
        if (m_pack.Load(ShapesPath(), &err)) {
            LogLine("The shape pictures were loaded: " + CountText(m_pack.Size()) + " pictures.");
        } else {
            m_pack.Clear();
            LogLine("The saved shape pictures could not be read (" + err + "). They were set aside as shapes.otcp.bad.");
            ToastLine("warn", "The saved shape pictures could not be read. Make them again from the Painter page.");
            MoveAside(ShapesPath());
        }
    }
}

// Copies what the screens show from the model and the pack. Only for the worker (or when no job runs).
void PainterService::RefreshFacts() {
    const uint32_t held = HeldCount(m_pack.Size());
    const uint32_t cards = static_cast<uint32_t>(m_pack.Size());
    const uint64_t strokes = m_pack.TotalStrokes();
    const bool ready = m_model.Ready();
    Update([&](PainterStatus& s) {
        s.modelReady = ready;
        s.channels = ready ? m_model.cfg.channels : 0;
        s.layers = ready ? m_model.cfg.layers : 0;
        s.hidden = ready ? m_model.cfg.hidden : 0;
        s.params = m_model.params.size();
        s.steps = m_model.step;
        s.samples = m_model.samples;
        s.loss = m_model.lastLoss;
        s.startColours = static_cast<uint32_t>(m_model.startColours.size() / 3);
        s.shapeCards = cards;
        s.shapeStrokes = strokes;
        s.heldCards = held;
    });
}

bool PainterService::SavePack(std::string* error) {
    std::error_code ec;
    std::filesystem::create_directories(m_folder, ec);
    return m_pack.Save(ShapesPath(), error);
}

bool PainterService::SaveModel(std::string* error) {
    std::error_code ec;
    std::filesystem::create_directories(m_folder, ec);
    return m_model.Save(ModelPath(), error);
}

// The numbers on the chip could not be brought back: the processor's copy of the trunk is older than its copy of the heads, so the pair is
// not a Painter that ever existed. The last saved checkpoint is one (it was written together); without one the Painter starts over.
void PainterService::RestoreLastCheckpoint() {
    std::string err;
    Painter::Model fresh;
    if (fresh.Load(ModelPath(), &err)) {
        m_model = std::move(fresh);
        LogLine("Went back to the last saved checkpoint (" + CountText(m_model.step) + " steps).");
        return;
    }
    m_model = Painter::Model();
    m_model.Init(m_config, 1);
    LogLine("There was no saved checkpoint to go back to; the Painter starts again from scratch.");
}

PainterStatus PainterService::Status() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    PainterStatus s = m_status;
    if (s.state == PainterState::Working || s.state == PainterState::Stopping) s.seconds = SecondsSince(m_jobStart);
    s.programsLoaded = m_d.chipHasPrograms ? m_d.chipHasPrograms() : false;
    return s;
}

void PainterService::SetText(const std::string& text, double fraction, double eta) {
    Update([&](PainterStatus& s) {
        if (s.state == PainterState::Working) s.text = text;
        s.fraction = fraction;
        s.etaSeconds = eta;
    });
}

void PainterService::Finish(PainterState state, const std::string& text, const std::string& problem) {
    Update([&](PainterStatus& s) {
        s.state = state;
        s.job = PainterJobKind::None;
        s.text = text;
        s.problem = problem;
        s.fraction = -1.0;
        s.etaSeconds = -1.0;
    });
}

void PainterService::WriteStatusJson(JsonWriter& w) const {
    const PainterStatus s = Status();
    w.BeginObject();
    w.Field("state", PainterStateName(s.state));
    w.Field("job", PainterJobName(s.job));
    w.Field("text", s.text);
    w.Field("problem", s.problem);
    w.Key("fraction");
    if (s.fraction >= 0.0) w.Value(s.fraction); else w.Null();
    w.Field("seconds", s.seconds);
    w.Key("eta");
    if (s.etaSeconds >= 0.0) w.Value(s.etaSeconds); else w.Null();
    w.Key("model").BeginObject();
    w.Field("ready", s.modelReady);
    w.Field("channels", s.channels);
    w.Field("layers", s.layers);
    w.Field("hidden", s.hidden);
    w.Field("params", s.params);
    w.Field("steps", s.steps);
    w.Field("samples", s.samples);
    w.Field("loss", s.loss);
    w.Key("heldLoss");
    if (s.heldLoss >= 0.0) w.Value(s.heldLoss); else w.Null();
    w.Field("startColours", s.startColours);
    w.EndObject();
    w.Key("shapes").BeginObject();
    w.Field("cards", s.shapeCards);
    w.Field("strokes", s.shapeStrokes);
    w.Field("held", s.heldCards);
    w.EndObject();
    w.Key("train").BeginObject();
    w.Field("onChip", s.onChip);
    w.Field("engine", s.engineText);
    w.Field("chipCheck", s.chipCheck);
    w.Field("blocksPerSecond", s.blocksPerSecond);
    w.Field("stepsPerSecond", s.stepsPerSecond);
    w.Field("waitPercent", s.waitPercent);
    w.Field("runSteps", s.runSteps);
    w.Key("history").BeginArray();
    for (const PainterPoint& p : s.history) {
        w.BeginArray().Value(p.step).Value(p.train);
        if (p.held >= 0.0f) w.Value(p.held); else w.Null();
        w.EndArray();
    }
    w.EndArray();
    w.EndObject();
    w.Key("last").BeginObject();
    w.Field("made", s.madeCards);
    w.Field("text", s.lastResult);
    w.EndObject();
    w.Field("programs", s.programsLoaded);
    w.Field("version", s.version);
    w.EndObject();
}

// ---------------------------------------------------------------------------------------------
// Lifecycle and job intake
// ---------------------------------------------------------------------------------------------
void PainterService::Start() {
    if (m_started.exchange(true)) return;
    std::error_code ec;
    std::filesystem::create_directories(m_folder, ec);
    if (ec) LogLine("The Painter's folder could not be created: " + ec.message());
    LoadFiles();
    RefreshFacts();
    m_worker = std::thread(&PainterService::WorkerMain, this);
}

void PainterService::Shutdown() {
    m_quit.store(true);
    m_stopJob.store(true);
    {
        std::lock_guard<std::mutex> lock(m_jobMutex);
    }
    m_jobCv.notify_all();
    if (m_worker.joinable()) m_worker.join();
}

bool PainterService::Busy() const {
    return m_busy.load();
}

bool PainterService::HoldsChip() const {
    return m_chipJob.load();
}

bool PainterService::ResumeWaitingForTests() const {
    std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(m_jobMutex));
    return m_resumeValid;
}

void PainterService::WaitIdleForTests(int maxMs) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(maxMs);
    while (Clock::now() < deadline) {
        bool pending;
        {
            std::lock_guard<std::mutex> lock(m_jobMutex);
            pending = m_haveJob;
        }
        if (!pending && !m_busy.load()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

Painter::Model PainterService::ModelForTests() const {
    return m_model;
}

bool PainterService::Submit(const Job& job, std::string* error) {
    auto fail = [&](const std::string& text) {
        if (error) *error = text;
        return false;
    };
    if (!m_started.load() || m_quit.load()) return fail("The app is shutting down.");
    {
        std::lock_guard<std::mutex> lock(m_jobMutex);
        if (m_busy.load() || m_haveJob) {
            const PainterStatus s = Status();
            return fail("The Painter is busy (" + s.text + "). Stop it first, or wait until it is done.");
        }
        const bool resumeWas = m_resumeValid;
        m_resumeValid = false;              // a new job replaces one that was waiting to carry on
        m_job = job;
        m_current = job;
        m_haveJob = true;
        m_busy.store(true);
        m_stopJob.store(false);
        m_chipJob.store(job.kind == PainterJobKind::Shapes || job.kind == PainterJobKind::Train);
        // Only now, with the job claimed, look for a conversion: the converter looks for a busy Painter after it has claimed its own state,
        // so when a conversion and a Painter job are asked for at the very same moment at least one of the two notices the other.
        if (m_d.converting && m_d.converting()) {
            m_haveJob = false;
            m_busy.store(false);
            m_chipJob.store(false);
            m_resumeValid = resumeWas;
            return fail("Pictures are being converted right now. Wait until that is finished.");
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_jobStart = Clock::now();
        m_status.state = PainterState::Working;
        m_status.job = job.kind;
        m_status.text = "Starting...";
        m_status.problem.clear();
        m_status.fraction = -1.0;
        m_status.etaSeconds = -1.0;
        if (job.kind == PainterJobKind::Train) {   // the readout of the run before is not this run's
            m_status.runSteps = 0;
            m_status.blocksPerSecond = m_status.stepsPerSecond = m_status.waitPercent = 0.0;
        }
        if (job.kind == PainterJobKind::Dream || job.kind == PainterJobKind::Image) m_status.madeCards = 0;   // (a job that is stopped at once made none)
        ++m_status.version;
    }
    m_jobCv.notify_all();
    return true;
}

bool PainterService::StartShapes(const ShapesRequest& request, std::string* error) {
    if (!m_d.chipUsable || !m_d.chipUsable()) {
        if (error) *error = "Making shape pictures needs the graphics chip, and it is not ready (see Settings > About).";
        return false;
    }
    if (m_d.converting && m_d.converting()) {
        if (error) *error = "Pictures are being converted right now. Wait until that is finished.";
        return false;
    }
    Job job;
    job.kind = PainterJobKind::Shapes;
    job.shapes.total = std::clamp(request.total, 8u, 20000u);
    return Submit(job, error);
}

bool PainterService::StartTrain(const TrainRequest& request, std::string* error) {
    const PainterStatus s = Status();
    if (s.shapeCards < kMinTrainCards + HeldCount(s.shapeCards)) {
        if (error) *error = "Make the shape pictures first. The Painter learns from them.";
        return false;
    }
    if (m_d.converting && m_d.converting()) {
        if (error) *error = "Pictures are being converted right now. Wait until that is finished.";
        return false;
    }
    Job job;
    job.kind = PainterJobKind::Train;
    job.train.minutes = std::min(request.minutes, 24u * 60u);
    job.train.maxSteps = request.maxSteps;
    const bool ok = Submit(job, error);
    if (ok) m_gpuTrainingBroken.store(false);   // asked for by the owner: the chip gets another chance
    return ok;
}

bool PainterService::StartDream(const DreamRequest& request, std::string* error) {
    const PainterStatus s = Status();
    if (!s.modelReady || s.steps < 1) {
        if (error) *error = "The Painter has not learned anything yet. Make the shape pictures and train it first.";
        return false;
    }
    Job job;
    job.kind = PainterJobKind::Dream;
    job.dream = request;
    job.dream.count = std::clamp(request.count, 1u, 24u);
    job.dream.creativity = std::clamp(request.creativity, 20u, 300u);
    return Submit(job, error);
}

bool PainterService::StartImage(const ImageRequest& request, std::string* error) {
    const PainterStatus s = Status();
    if (!s.modelReady || s.steps < 1) {
        if (error) *error = "The Painter has not learned anything yet. Make the shape pictures and train it first.";
        return false;
    }
    CardInfo info;
    if (!m_d.cards || !IsSafeCardId(request.cardId) || !m_d.cards->Get(request.cardId, info)) {
        if (error) *error = "That picture is not in the Gallery any more.";
        return false;
    }
    Job job;
    job.kind = PainterJobKind::Image;
    job.image = request;
    job.image.keep = std::min(request.keep, 95u);
    job.image.count = std::clamp(request.count, 1u, 12u);
    job.image.creativity = std::clamp(request.creativity, 20u, 300u);
    return Submit(job, error);
}

void PainterService::StopJob() {
    {
        std::lock_guard<std::mutex> lock(m_jobMutex);
        m_resumeValid = false;                  // the owner stopped it: it does not carry on by itself
        if (!m_busy.load() && !m_haveJob) return;
    }
    m_stopJob.store(true);
    Update([](PainterStatus& s) {
        if (s.state == PainterState::Working) {
            s.state = PainterState::Stopping;
            s.text = "Stopping...";
        }
    });
    m_jobCv.notify_all();
}

void PainterService::PrepareForSuspend(int maxMs) {
    if (!m_started.load() || m_quit.load()) return;
    {
        std::lock_guard<std::mutex> lock(m_jobMutex);
        if (!m_busy.load() || !m_chipJob.load()) return;
        m_resumeValid = true;
    }
    m_stopJob.store(true);
    Update([](PainterStatus& s) {
        if (s.state == PainterState::Working) {
            s.state = PainterState::Stopping;
            s.text = "Pausing...";
        }
    });
    m_jobCv.notify_all();
    const auto deadline = Clock::now() + std::chrono::milliseconds(maxMs);
    while (m_busy.load() && Clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    LogLine("The Painter's work was paused because the app is being put to sleep. What it learned is saved.");
}

bool PainterService::ResumeAfterChipReset() {
    Job job;
    {
        std::lock_guard<std::mutex> lock(m_jobMutex);
        if (m_busy.load() || m_haveJob) {
            // A job that was cut short by the chip swap is still finishing (its last check and its save take a moment after it let go of the
            // chip), so the chip can be back before the job is over. The worker looks at this note when the job is over.
            m_chipBackWhileBusy = true;
            return false;
        }
        if (!m_resumeValid) return false;
        job = m_resumeJob;
    }
    m_gpuTrainingBroken.store(false);           // the chip was started again: it may be used for training again
    if (!m_d.chipUsable || !m_d.chipUsable()) return false;     // the chip is not back yet; the next call will do it
    if (m_d.converting && m_d.converting()) return false;
    std::string err;
    if (!Submit(job, &err)) {
        LogLine("Could not carry on: " + err);
        return false;
    }
    ToastLine("info", job.kind == PainterJobKind::Shapes ? "Welcome back. The shape pictures carry on where they stopped."
                                                         : "Welcome back. The Painter carries on learning where it stopped.");
    return true;
}

bool PainterService::ResumeAfterSuspend() {
    return ResumeAfterChipReset();
}

// At the end of a Shapes / Train job: should it carry on by itself later? interruptedByChip = the chip was taken away; remainingSeconds >= 0 =
// the job had a time limit and this much of it was left.
void PainterService::NoteResume(bool interruptedByChip, bool completed, double remainingSeconds) {
    std::lock_guard<std::mutex> lock(m_jobMutex);
    if (completed) {
        m_resumeValid = false;
        return;
    }
    if (interruptedByChip && !m_stopJob.load()) m_resumeValid = true;   // a stop (the owner's or a sleep) has decided by itself before
    if (!m_resumeValid) return;
    m_resumeJob = m_current;
    if (m_resumeJob.kind == PainterJobKind::Train && remainingSeconds >= 0.0) {
        if (remainingSeconds <= 5.0) {
            m_resumeValid = false;
        } else {
            m_resumeJob.train.minutes = static_cast<uint32_t>(std::ceil(remainingSeconds / 60.0));
        }
    }
}

bool PainterService::ResetPainter(std::string* error) {
    std::lock_guard<std::mutex> lock(m_jobMutex);
    if (m_busy.load() || m_haveJob) {
        if (error) *error = "The Painter is busy. Stop it first.";
        return false;
    }
    m_model = Painter::Model();
    m_resumeValid = false;
    std::error_code ec;
    std::filesystem::remove(ModelPath(), ec);
    Update([](PainterStatus& s) {
        s.history.clear();
        s.heldLoss = -1.0;
        s.blocksPerSecond = s.stepsPerSecond = s.waitPercent = 0.0;
        s.runSteps = 0;
        s.lastResult.clear();
        s.text = "Ready";
        s.problem.clear();
    });
    RefreshFacts();
    LogLine("The Painter was reset: it forgot everything it learned.");
    return true;
}

bool PainterService::ClearShapes(std::string* error) {
    std::lock_guard<std::mutex> lock(m_jobMutex);
    if (m_busy.load() || m_haveJob) {
        if (error) *error = "The Painter is busy. Stop it first.";
        return false;
    }
    m_pack.Clear();
    m_resumeValid = false;
    std::error_code ec;
    std::filesystem::remove(ShapesPath(), ec);
    RefreshFacts();
    LogLine("The shape pictures were deleted.");
    return true;
}

// ---------------------------------------------------------------------------------------------
// The worker
// ---------------------------------------------------------------------------------------------
void PainterService::WorkerMain() {
    while (!m_quit.load()) {
        Job job;
        bool have = false;
        {
            std::unique_lock<std::mutex> lock(m_jobMutex);
            m_jobCv.wait_for(lock, std::chrono::milliseconds(200), [this]() { return m_quit.load() || m_haveJob; });
            if (m_haveJob) {
                have = true;
                job = m_job;
                m_haveJob = false;
            }
        }
        if (!have) continue;
        if (m_quit.load()) {
            Finish(PainterState::Idle, "Stopped", "");
        } else {
            try {
                Run(job);
            } catch (const std::exception& ex) {
                const std::string text = std::string("An unexpected error stopped the Painter: ") + ex.what();
                LogLine(text);
                ToastLine("error", text);
                Finish(PainterState::Problem, "Needs attention", text);
            } catch (...) {
                const std::string text = "An unexpected error stopped the Painter.";
                LogLine(text);
                ToastLine("error", text);
                Finish(PainterState::Problem, "Needs attention", text);
            }
        }
        m_chipJob.store(false);
        bool carryOn = false;
        {
            std::lock_guard<std::mutex> lock(m_jobMutex);
            m_busy.store(false);
            carryOn = m_chipBackWhileBusy && m_resumeValid && !m_quit.load();
            m_chipBackWhileBusy = false;
        }
        if (carryOn) ResumeAfterChipReset();   // the chip came back while this job was still ending
    }
    // the app is closing while a job was waiting to start
    {
        std::lock_guard<std::mutex> lock(m_jobMutex);
        m_haveJob = false;
        m_busy.store(false);
        m_chipJob.store(false);
    }
}

void PainterService::Run(const Job& job) {
    switch (job.kind) {
        case PainterJobKind::Shapes:
            RunShapes(job.shapes);
            break;
        case PainterJobKind::Train:
            RunTrain(job.train);
            break;
        case PainterJobKind::Dream: {
            RunDreams(job.dream, nullptr);
            break;
        }
        case PainterJobKind::Image: {
            DreamRequest d;
            d.count = job.image.count;
            d.creativity = job.image.creativity;
            d.seed = job.image.seed;
            RunDreams(d, &job.image);
            break;
        }
        default:
            Finish(PainterState::Idle, "Ready", "");
            break;
    }
}

// ---------------------------------------------------------------------------------------------
// Shapes: pictures of plain shapes, painted into cards by the converter (Low level), kept as the Painter's school books
// ---------------------------------------------------------------------------------------------
void PainterService::RunShapes(const ShapesRequest& request) {
    if (!m_d.converter || !m_d.gpu || !m_d.engineMutex) {
        Finish(PainterState::Problem, "Needs attention", "Making shape pictures is not available here.");
        return;
    }
    if (StopRequested()) {
        Finish(PainterState::Idle, "Stopped", "");
        return;
    }
    std::unique_lock<std::mutex> engine(*m_d.engineMutex, std::try_to_lock);
    if (!engine.owns_lock()) {
        const std::string text = "The graphics chip is busy converting pictures. Start again when that is finished.";
        ToastLine("warn", text);
        Finish(PainterState::Idle, "Not started", "");
        return;
    }
    if (!m_d.gpu->Ready() || (m_d.chipUsable && !m_d.chipUsable())) {
        const std::string text = "Making shape pictures needs the graphics chip, and it is not ready.";
        ToastLine("error", text);
        Finish(PainterState::Problem, "Needs attention", text);
        return;
    }

    const uint32_t total = std::clamp(request.total, 8u, 20000u);
    const uint32_t have = static_cast<uint32_t>(m_pack.Size());
    if (have >= total) {
        const std::string text = "The shape pack already has " + CountText(have) + " pictures.";
        Update([&](PainterStatus& s) { s.lastResult = text; });
        ToastLine("info", text);
        Finish(PainterState::Idle, "Ready", "");
        return;
    }

    const PainterShapeSettings ss = m_d.shapeSettings ? m_d.shapeSettings() : PainterShapeSettings();
    ConvertParams cp;
    const PresetInfo low = PresetFor(DetailPreset::Low);
    cp.strokes = m_testStrokes ? m_testStrokes : low.strokes;
    cp.fit = m_testFit ? m_testFit : low.fit;
    cp.seed = ss.seed;
    cp.candidates = ss.candidates;
    cp.rounds = ss.rounds;
    cp.minWidth = static_cast<float>(ss.thinnest) / 100.0f;
    cp.chunk = 0;

    const uint32_t need = total - have;
    const uint32_t perGroup = std::max(1u, Converter::MaxPictures(cp, kChipBudgetBytes, kMaxGroup));
    LogLine("Making shape pictures: " + CountText(need) + " more (" + CountText(have) + " of " + CountText(total) + " are there), " +
            std::to_string(cp.strokes) + " strokes each, working size " + std::to_string(cp.fit) + " px, " + std::to_string(perGroup) +
            " at a time.");

    const auto start = Clock::now();
    auto lastSave = start;
    uint32_t made = 0;
    bool stopped = false, interrupted = false, problem = false, lost = false;
    std::string problemText;

    while (have + made < total) {
        if (StopRequested()) { stopped = true; break; }
        if (ChipStopRequested()) { interrupted = true; break; }
        const uint32_t take = std::min(perGroup, total - (have + made));
        std::vector<PictureIn> inputs(take);
        for (uint32_t i = 0; i < take; ++i) {
            inputs[i].id = have + made + i;
            inputs[i].image = PainterData::MakeShapePicture(ShapeSeed(have + made + i), kShapePictureSize);
        }
        auto progress = [&](const ConvertProgress& p) -> bool {
            if (StopRequested() || ChipStopRequested()) return false;
            const double groupFraction = p.strokesTotal ? static_cast<double>(p.strokesDone) / p.strokesTotal : 0.0;
            const double done = made + groupFraction * take;
            const double elapsed = SecondsSince(start);
            const double eta = done > 0.5 ? elapsed * (static_cast<double>(need) - done) / done : -1.0;
            SetText("Making shape pictures: " + CountText(have + made) + " of " + CountText(total), std::min(1.0, done / need), eta);
            return true;
        };
        std::vector<PictureOut> outs;
        const HRESULT hr = m_d.converter->Convert(inputs, cp, outs, progress);
        if (hr == E_ABORT) {
            if (StopRequested()) stopped = true; else interrupted = true;
            break;
        }
        if (FAILED(hr)) {
            ID3D12Device* dev = m_d.gpu->Device();
            if (dev && FAILED(dev->GetDeviceRemovedReason())) {
                lost = true;
                NotifyChipProblem(true, false);
            } else {
                problem = true;
                problemText = "The graphics chip reported an error (" + HexText(hr) + ") while making shape pictures." +
                              (m_d.gpu->Faulted() ? " It stopped answering, so it is switched off until the app is restarted." : "");
                if (m_d.gpu->Faulted()) NotifyChipProblem(false, true);
            }
            break;
        }
        if (outs.size() != inputs.size()) {
            problem = true;
            problemText = "The graphics chip gave back the wrong number of shape pictures.";
            break;
        }
        for (PictureOut& o : outs) {
            PainterData::CompactCard c;
            if (!PainterData::CompactFromFull(o.dials.data(), o.dials.size(), c)) continue;
            m_pack.Add(std::move(c));
            ++made;
        }
        RefreshFacts();
        if (SecondsSince(lastSave) >= kPackSaveSeconds) {
            std::string err;
            if (!SavePack(&err)) LogLine("The shape pictures could not be saved: " + err);
            lastSave = Clock::now();
        }
    }
    m_d.converter->Free();
    engine.unlock();

    std::string saveError;
    bool saved = true;
    if (made > 0) saved = SavePack(&saveError);
    RefreshFacts();
    const double seconds = SecondsSince(start);
    const uint32_t packSize = static_cast<uint32_t>(m_pack.Size());
    NoteResume(interrupted || lost, !(stopped || interrupted || lost || problem), -1.0);

    if (!saved) {
        const std::string text = "The shape pictures could not be saved: " + saveError;
        LogLine(text);
        ToastLine("error", text);
        Finish(PainterState::Problem, "Needs attention", text);
        return;
    }
    if (lost) {
        LogLine("The system reset the graphics chip while making shape pictures; they carry on when the chip is back.");
        ToastLine("warn", "The graphics chip was reset by the system. The shape pictures carry on as soon as it is back.");
        Finish(PainterState::Idle, "Waiting for the graphics chip", "");
        return;
    }
    if (problem) {
        LogLine(problemText);
        ToastLine("error", problemText);
        Finish(PainterState::Problem, "Needs attention", problemText);
        return;
    }
    if (interrupted) {
        LogLine("Making shape pictures paused for the graphics chip; it carries on when the chip is back.");
        Finish(PainterState::Idle, "Waiting for the graphics chip", "");
        return;
    }
    const std::string text = std::string(stopped ? "Stopped. " : "") + CountText(made) + (made == 1 ? " shape picture was" : " shape pictures were") +
                             " made in " + DurationText(seconds) + ". The pack has " + CountText(packSize) + ".";
    LogLine(text);
    Update([&](PainterStatus& s) { s.lastResult = text; });
    ToastLine(stopped ? "info" : "good", text);
    Finish(PainterState::Idle, stopped ? "Stopped" : "Shape pictures ready", "");
}

// ---------------------------------------------------------------------------------------------
// Train: the Painter learns from the shape cards. The trunk runs on the chip when it can, the heads on the processor.
// ---------------------------------------------------------------------------------------------
void PainterService::RunTrain(const TrainRequest& request) {
    const uint32_t cards = static_cast<uint32_t>(m_pack.Size());
    const uint32_t held = HeldCount(cards);
    if (cards < held + kMinTrainCards) {
        ToastLine("warn", "Make the shape pictures first. The Painter learns from them.");
        Finish(PainterState::Idle, "Make the shape pictures first", "");
        return;
    }
    if (StopRequested()) {
        Finish(PainterState::Idle, "Stopped", "");
        return;
    }
    const uint32_t trainCards = cards - held;

    // ---- the Painter itself
    if (!m_model.Ready()) {
        m_model.Init(m_config, 1);
        LogLine("A new Painter was made: " + std::to_string(m_model.cfg.channels) + " channels, " + std::to_string(m_model.cfg.layers) +
                " layers, " + CountText(m_model.params.size()) + " numbers.");
    }
    m_model.CollectStartColours(m_pack, 0, cards);
    RefreshFacts();   // the screens show the Painter's size (and not "not started") from the first moment of the very first run

    // ---- who does the heavy part
    std::unique_lock<std::mutex> engine;
    std::unique_ptr<Painter::PainterGpu> pg;
    std::unique_ptr<Painter::GpuTrainer> gt;
    std::unique_ptr<Painter::CpuTrainer> ct;
    bool onChip = false;
    std::string chipCheck;
    const bool wantChip = m_d.gpu && m_d.engineMutex && m_d.chipUsable && m_d.chipUsable() && m_d.chipHasPrograms && m_d.chipHasPrograms() &&
                          !m_gpuTrainingBroken.load();
    if (wantChip) {
        engine = std::unique_lock<std::mutex>(*m_d.engineMutex, std::try_to_lock);
        if (!engine.owns_lock()) {
            ToastLine("warn", "The graphics chip is busy converting pictures. Start again when that is finished.");
            Finish(PainterState::Idle, "Not started", "");
            return;
        }
        if (!m_d.gpu->Ready() || !m_d.gpu->PainterKernelsReady()) {
            chipCheck = m_d.gpu->Ready() ? "The Painter's graphics programs are not loaded." : "The graphics chip is not running.";
            engine.unlock();
        } else {
            std::string report;
            const bool passed = Painter::PainterGpu::SelfTest(*m_d.gpu, &report);
            chipCheck = report;
            LogLine("Chip check: " + report);
            if (passed) {
                pg = std::make_unique<Painter::PainterGpu>(*m_d.gpu);
                if (pg->Setup(m_model, kGpuMaxBatch)) {
                    onChip = true;
                    gt = std::make_unique<Painter::GpuTrainer>(m_model, *pg, m_threads);
                } else {
                    chipCheck += " | could not use the chip: " + pg->Error();
                    LogLine("Could not set up the chip for training: " + pg->Error());
                    pg.reset();
                }
            }
            if (!onChip) engine.unlock();
        }
        if (!onChip) {
            ToastLine("warn", "The graphics chip is not used for learning (" + chipCheck + "). The processor does it instead, which is slower.");
        }
    } else {
        if (m_d.chipUsable && m_d.chipUsable()) {
            chipCheck = (m_d.chipHasPrograms && !m_d.chipHasPrograms()) ? "The Painter's graphics programs are not loaded." :
                        "The chip was not used (it failed during an earlier run; start training again to give it another try).";
        } else {
            chipCheck = "The graphics chip is not ready.";
        }
    }
    if (!onChip) ct = std::make_unique<Painter::CpuTrainer>(m_model, m_threads);
    const std::string engineText = onChip ? std::string("graphics chip (trunk) + processor (heads)")
                                          : "processor, " + std::to_string(m_threads) + (m_threads == 1 ? " thread" : " threads");
    LogLine("Learning starts: " + CountText(trainCards) + " shape pictures to learn from, " + std::to_string(held) + " kept back; engine: " + engineText +
            "; step " + CountText(m_model.step) + ".");
    Update([&](PainterStatus& s) {
        s.onChip = onChip;
        s.engineText = engineText;
        s.chipCheck = chipCheck;
        s.blocksPerSecond = s.stepsPerSecond = s.waitPercent = 0.0;
        s.runSteps = 0;
        s.text = "Learning from " + CountText(trainCards) + " shape pictures";
        s.fraction = -1.0;
    });

    // ---- examples, and the held-back examples for the "new pictures" score
    const uint32_t batchSize = m_testBatch ? m_testBatch : kBatchSize;
    std::unique_ptr<BatchQueue> queue =
        std::make_unique<BatchQueue>(m_pack, held, trainCards, 1000 + m_model.step, batchSize, kBlocksPerCard, 3);
    std::vector<Painter::Batch> val;
    if (held > 0) {
        Painter::BatchMaker vm(m_pack, 0, held, 4242);
        for (uint32_t i = 0; i < kEvalBatches; ++i) {
            Painter::Batch b;
            vm.Next(std::min(kEvalSamples, kGpuMaxBatch), kBlocksPerCard, b);
            val.push_back(std::move(b));
        }
    }

    bool chipLost = false;
    // The chip failed (a launch was refused, a copy failed...). True when the run can go on (on the processor), false when it must end.
    auto chipFailed = [&](const std::string& why) -> bool {
        LogLine("The graphics chip failed during learning: " + why);
        ID3D12Device* dev = m_d.gpu ? m_d.gpu->Device() : nullptr;
        const bool removed = dev && FAILED(dev->GetDeviceRemovedReason());
        const bool faulted = m_d.gpu && m_d.gpu->Faulted();
        bool haveNumbers = false;
        if (!removed && !faulted && pg) haveNumbers = pg->DownloadTo(m_model);   // the chip's copy of the trunk is the newest one
        gt.reset();
        if (pg) pg->Release();
        pg.reset();
        if (engine.owns_lock()) engine.unlock();
        onChip = false;
        if (!haveNumbers) RestoreLastCheckpoint();
        if (removed) {
            chipLost = true;
            NotifyChipProblem(true, false);
            return false;
        }
        if (faulted) NotifyChipProblem(false, true);
        m_gpuTrainingBroken.store(true);
        ct = std::make_unique<Painter::CpuTrainer>(m_model, m_threads);
        Update([&](PainterStatus& s) {
            s.onChip = false;
            s.engineText = "processor, " + std::to_string(m_threads) + (m_threads == 1 ? " thread" : " threads") + " (the chip failed)";
            s.chipCheck = "The chip failed during learning: " + why;
        });
        ToastLine("warn", "The graphics chip stopped helping with learning. The processor carries on (slower).");
        return true;
    };

    // the learning score on the held-back cards; negative when there is none
    auto evalHeld = [&]() -> double {
        if (val.empty()) return -1.0;
        double sum = 0.0;
        uint32_t used = 0;
        for (const Painter::Batch& vb : val) {
            Painter::TrainStats st;
            bool ok = true;
            if (onChip) st = gt->Evaluate(vb, &ok); else st = ct->Evaluate(vb);
            if (!ok) {
                if (!chipFailed(pg ? pg->Error() : std::string("the chip refused the check on new pictures"))) return -1.0;
                return -1.0;
            }
            if (!(st.loss == st.loss)) continue;
            sum += st.loss;
            ++used;
        }
        return used ? sum / used : -1.0;
    };

    auto addPoint = [&](double heldLoss) {
        Update([&](PainterStatus& s) {
            PainterPoint p;
            p.step = m_model.step;
            p.train = m_model.lastLoss > 0.0 ? static_cast<float>(m_model.lastLoss) : -1.0f;
            p.held = heldLoss >= 0.0 ? static_cast<float>(heldLoss) : -1.0f;
            s.history.push_back(p);
            if (s.history.size() > kMaxHistory) {   // thin out the old part, keep the newest
                std::vector<PainterPoint> thin;
                for (size_t i = 0; i < s.history.size(); ++i) {
                    if (i % 2 == 0 || i + 1 == s.history.size()) thin.push_back(s.history[i]);
                }
                s.history.swap(thin);
            }
            if (heldLoss >= 0.0) s.heldLoss = heldLoss;
        });
    };

    const auto t0 = Clock::now();
    const double limitSeconds = request.minutes > 0 ? request.minutes * 60.0 : 0.0;
    double heldNow = evalHeld();
    if (!chipLost) addPoint(heldNow);

    uint64_t runSteps = 0, consecutiveBad = 0, skippedBatches = 0;
    uint64_t winSteps = 0, winBlocks = 0;
    double winWaited = 0.0, bps = 0.0, sps = 0.0, waitPct = 0.0;
    auto winStart = t0, lastEval = t0, lastCheckpoint = t0, lastStatus = t0, lastLogged = t0;
    bool timeUp = false, stepsDone = false, problem = false, interrupted = false;
    std::string problemText;
    bool saveWarned = false;

    while (!chipLost) {
        if (StopRequested()) break;
        if (onChip && ChipStopRequested()) { interrupted = true; break; }
        if (limitSeconds > 0.0 && SecondsSince(t0) >= limitSeconds) { timeUp = true; break; }
        if (request.maxSteps && runSteps >= request.maxSteps) { stepsDone = true; break; }

        Painter::Batch batch;
        double waited = 0.0;
        const BatchQueue::PopResult pr = queue->Pop(batch, &waited);
        winWaited += waited;
        if (pr == BatchQueue::PopResult::Timeout) continue;
        if (pr == BatchQueue::PopResult::Dead) {
            if (StopRequested()) break;
            problem = true;
            problemText = "The examples for learning could not be made (the app may be out of memory).";
            break;
        }

        bool ok = true;
        Painter::TrainStats st;
        if (onChip) st = gt->Step(batch, &ok); else st = ct->Step(batch);
        if (!ok) {
            if (!chipFailed(pg ? pg->Error() : std::string("a step on the chip failed"))) break;
            continue;
        }
        if (!(st.loss == st.loss)) {   // a bad batch: the numbers were not touched
            ++skippedBatches;
            if (++consecutiveBad >= kBadBatchLimit) {
                problem = true;
                problemText = "The Painter's numbers stopped making sense (" + std::to_string(kBadBatchLimit) +
                              " steps in a row were unusable). The last saved checkpoint is kept.";
                break;
            }
            continue;
        }
        consecutiveBad = 0;
        ++runSteps;
        ++winSteps;
        winBlocks += batch.n;

        const auto now = Clock::now();
        const double winSecs = SecondsBetween(winStart, now);
        if (winSecs >= 2.0) {
            const double instBps = winBlocks / winSecs, instSps = winSteps / winSecs, instWait = 100.0 * std::min(1.0, winWaited / winSecs);
            bps = bps > 0.0 ? 0.5 * bps + 0.5 * instBps : instBps;
            sps = sps > 0.0 ? 0.5 * sps + 0.5 * instSps : instSps;
            waitPct = waitPct > 0.0 ? 0.5 * waitPct + 0.5 * instWait : instWait;
            winStart = now;
            winSteps = winBlocks = 0;
            winWaited = 0.0;
        }
        if (SecondsBetween(lastStatus, now) >= 0.5) {
            lastStatus = now;
            const double elapsed = SecondsBetween(t0, now);
            Update([&](PainterStatus& s) {
                s.steps = m_model.step;
                s.samples = m_model.samples;
                s.loss = m_model.lastLoss;
                s.blocksPerSecond = bps;
                s.stepsPerSecond = sps;
                s.waitPercent = waitPct;
                s.runSteps = runSteps;
                if (limitSeconds > 0.0) {
                    s.fraction = std::min(1.0, elapsed / limitSeconds);
                    s.etaSeconds = std::max(0.0, limitSeconds - elapsed);
                }
            });
        }
        if (SecondsBetween(lastEval, now) >= m_evalSeconds) {
            lastEval = Clock::now();
            const double h = evalHeld();
            if (chipLost) break;
            heldNow = h >= 0.0 ? h : heldNow;
            addPoint(h);
        }
        if (SecondsBetween(lastCheckpoint, now) >= m_checkpointSeconds) {
            lastCheckpoint = Clock::now();
            bool numbersOk = true;
            if (onChip && !pg->DownloadTo(m_model)) {
                numbersOk = false;
                if (!chipFailed(pg->Error())) break;
            }
            if (numbersOk) {
                std::string err;
                if (!SaveModel(&err)) {
                    LogLine("The Painter could not be saved: " + err);
                    if (!saveWarned) ToastLine("warn", "The Painter could not be saved: " + err);
                    saveWarned = true;
                }
            }
        }
        if (SecondsBetween(lastLogged, now) >= kLogEverySeconds) {
            lastLogged = now;
            LogLine("Step " + CountText(m_model.step) + ": " + FixedText(sps, 1) + " steps/s, " + CountText(static_cast<uint64_t>(bps)) +
                    " blocks/s, waiting for examples " + FixedText(waitPct, 0) + " %, learning score " + FixedText(m_model.lastLoss, 3) +
                    (heldNow >= 0.0 ? ", on new pictures " + FixedText(heldNow, 3) : std::string()) + ".");
        }
    }
    queue->Stop();
    queue.reset();

    // ---- bring the chip's numbers home, let the chip go, save
    bool numbersHome = true;
    if (onChip) {
        numbersHome = pg->DownloadTo(m_model);
        if (!numbersHome) LogLine("The Painter's numbers could not be read back from the chip: " + pg->Error());
        gt.reset();
        pg->Release();
        pg.reset();
        onChip = false;
    }
    if (engine.owns_lock()) engine.unlock();
    if (!numbersHome) RestoreLastCheckpoint();
    if (m_tailDelaySeconds > 0.0) std::this_thread::sleep_for(std::chrono::duration<double>(m_tailDelaySeconds));   // (tests only)

    double finalHeld = -1.0;
    if (!val.empty() && !chipLost && !problem) {
        if (!ct) ct = std::make_unique<Painter::CpuTrainer>(m_model, m_threads);
        double sum = 0.0;
        uint32_t used = 0;
        for (const Painter::Batch& vb : val) {
            const Painter::TrainStats st = ct->Evaluate(vb);
            if (st.loss == st.loss) { sum += st.loss; ++used; }
        }
        if (used) finalHeld = sum / used;
    }
    if (finalHeld >= 0.0) { heldNow = finalHeld; addPoint(finalHeld); }

    std::string saveError;
    const bool saved = SaveModel(&saveError);
    RefreshFacts();
    const double elapsed = SecondsSince(t0);
    const double remaining = limitSeconds > 0.0 ? std::max(0.0, limitSeconds - elapsed) : -1.0;
    NoteResume(interrupted || chipLost, timeUp || stepsDone || problem, remaining);
    Update([&](PainterStatus& s) {
        s.blocksPerSecond = bps;
        s.stepsPerSecond = sps;
        s.waitPercent = waitPct;
        s.runSteps = runSteps;
        s.onChip = false;
        if (heldNow >= 0.0) s.heldLoss = heldNow;
    });

    if (skippedBatches > 0) LogLine(std::to_string(skippedBatches) + " unusable training step(s) were skipped (the numbers were not touched).");
    if (!saved) {
        const std::string text = "The Painter could not be saved: " + saveError;
        LogLine(text);
        ToastLine("error", text);
        Finish(PainterState::Problem, "Needs attention", text);
        return;
    }
    if (problem) {
        LogLine(problemText);
        ToastLine("error", problemText);
        Finish(PainterState::Problem, "Needs attention", problemText);
        return;
    }
    if (chipLost) {
        LogLine("The system reset the graphics chip while the Painter was learning; it carries on when the chip is back.");
        ToastLine("warn", "The graphics chip was reset by the system. Learning carries on as soon as it is back.");
        Finish(PainterState::Idle, "Waiting for the graphics chip", "");
        return;
    }
    if (interrupted) {
        LogLine("Learning paused for the graphics chip; it carries on when the chip is back.");
        Finish(PainterState::Idle, "Waiting for the graphics chip", "");
        return;
    }
    std::string text = std::string(timeUp || stepsDone ? "Learning finished: " : "Paused: ") + CountText(runSteps) + " steps in " + DurationText(elapsed) +
                       ", " + CountText(static_cast<uint64_t>(bps)) + " blocks/s. In all " + CountText(m_model.step) + " steps. Learning score " +
                       FixedText(m_model.lastLoss, 2);
    if (heldNow >= 0.0) text += ", on pictures it never learned from " + FixedText(heldNow, 2);
    text += " (lower is better).";
    LogLine(text);
    Update([&](PainterStatus& s) { s.lastResult = text; });
    ToastLine("good", text);
    Finish(PainterState::Idle, timeUp || stepsDone ? "Learning finished" : "Paused", "");
}

// ---------------------------------------------------------------------------------------------
// Dream and Image: the Painter paints new pictures; they are saved as cards
// ---------------------------------------------------------------------------------------------
uint32_t PainterService::NextDreamNumber(const std::string& prefix) const {
    uint32_t best = 0;
    if (!m_d.cards) return 1;
    for (const CardInfo& c : m_d.cards->List()) {
        if (!IsPainterPreset(c.preset)) continue;
        if (c.name.compare(0, prefix.size(), prefix) != 0) continue;
        const char* p = c.name.c_str() + prefix.size();
        char* end = nullptr;
        const unsigned long v = std::strtoul(p, &end, 10);
        if (end != p && v > best && v < 100000000ul) best = static_cast<uint32_t>(v);
    }
    return best + 1;
}

void PainterService::RunDreams(const DreamRequest& req, const ImageRequest* image) {
    const bool remix = image != nullptr;
    if (!m_model.Ready() || m_model.step < 1) {
        const std::string text = "The Painter has not learned anything yet. Make the shape pictures and train it first.";
        ToastLine("warn", text);
        Finish(PainterState::Idle, "Train the Painter first", "");
        return;
    }
    if (!m_d.cards) {
        Finish(PainterState::Problem, "Needs attention", "There is no place to save the pictures.");
        return;
    }
    if (StopRequested()) {
        Finish(PainterState::Idle, "Stopped", "");
        return;
    }
    const uint32_t count = std::clamp(req.count, 1u, remix ? 12u : 24u);
    const float creativity = static_cast<float>(std::clamp(req.creativity, 20u, 300u)) / 100.0f;
    const uint32_t baseSeed = req.seed ? req.seed : Mix32(static_cast<uint64_t>(Clock::now().time_since_epoch().count()));

    // ---- the first part of a picture to carry on from
    PainterData::CompactCard prefix;
    std::string sourceName;
    std::string sourceId;
    uint32_t keepPercent = 0;
    if (remix) {
        CardInfo info;
        std::vector<uint8_t> dials;
        std::string err;
        if (!m_d.cards->Load(image->cardId, &info, &dials, &err)) {
            const std::string text = "That picture could not be read: " + err;
            ToastLine("error", text);
            Finish(PainterState::Problem, "Needs attention", text);
            return;
        }
        PainterData::CompactCard whole;
        if (!PainterData::CompactFromFull(dials.data(), dials.size(), whole)) {
            const std::string text = "That picture is not a card the Painter can read.";
            ToastLine("error", text);
            Finish(PainterState::Problem, "Needs attention", text);
            return;
        }
        keepPercent = std::min(image->keep, 95u);
        const uint32_t keepStrokes = std::min<uint32_t>(
            static_cast<uint32_t>(std::lround(static_cast<double>(whole.Count()) * keepPercent / 100.0)), kMaxKeptStrokes);
        prefix = whole;
        prefix.strokes.resize(static_cast<size_t>(keepStrokes) * PainterData::kStrokeBytes);
        sourceName = info.name;
        sourceId = info.id;
    }
    const uint32_t keptStrokes = prefix.Count();

    // ---- dream, several at a time (every dream only reads the Painter, and gives the same picture whatever the timing)
    struct Slot {
        Painter::DreamResult res;
        bool ok = false;
    };
    std::vector<Slot> slots(count);
    std::unique_ptr<std::atomic<uint32_t>[]> progress(new std::atomic<uint32_t>[count]);
    for (uint32_t i = 0; i < count; ++i) progress[i].store(0);
    std::atomic<uint32_t> nextIndex{ 0 }, finished{ 0 };
    std::atomic<bool> cancel{ false };
    const uint32_t workers = std::min(count, std::clamp<uint32_t>(m_threads, 1, 4));
    std::atomic<uint32_t> active{ workers };
    const auto start = Clock::now();
    auto body = [&]() {
        for (;;) {
            if (cancel.load()) return;
            const uint32_t i = nextIndex.fetch_add(1);
            if (i >= count) return;
            try {
                Painter::DreamParams dp;
                dp.seed = Mix32(static_cast<uint64_t>(baseSeed) * 1315423911ull + i);
                dp.creativity = creativity;
                dp.maxStrokes = keptStrokes + kDreamMaxStrokes;
                slots[i].ok = Painter::Dream(m_model, dp, remix ? &prefix : nullptr, slots[i].res, [&, i](uint32_t strokes) -> bool {
                    progress[i].store(strokes);
                    return !cancel.load();
                });
            } catch (...) {
                slots[i].ok = false;
            }
            finished.fetch_add(1);
        }
    };
    auto work = [&]() {
        body();
        active.fetch_sub(1);
    };
    // every dream runs on a thread of its own; this thread keeps the status fresh and watches for a stop
    std::vector<std::thread> pool;
    for (uint32_t t = 0; t < workers; ++t) pool.emplace_back(work);
    while (active.load() > 0) {
        if (StopRequested()) cancel.store(true);
        double done = 0.0;
        const double expected = static_cast<double>(keptStrokes) + 500.0;
        for (uint32_t i = 0; i < count; ++i) done += std::min(1.0, static_cast<double>(progress[i].load()) / expected);
        const uint32_t now = std::min(count, finished.load() + 1);
        const double fraction = std::min(1.0, done / count);
        const double elapsed = SecondsSince(start);
        const double eta = fraction > 0.02 ? elapsed * (1.0 - fraction) / fraction : -1.0;
        SetText(std::string(remix ? "Painting version " : "Dreaming picture ") + std::to_string(now) + " of " + std::to_string(count), fraction, eta);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
    for (std::thread& t : pool) {
        if (t.joinable()) t.join();
    }
    const double seconds = SecondsSince(start);

    // ---- save what was finished
    const std::string prefixName = remix ? "Remix " : "Dream ";
    uint32_t number = NextDreamNumber(prefixName);
    uint32_t made = 0, tooSmall = 0, saveFailed = 0, byItself = 0;
    uint64_t strokesSum = 0;
    std::string firstSaveError;
    for (uint32_t i = 0; i < count; ++i) {
        Slot& s = slots[i];
        if (!s.ok || s.res.cancelled) continue;
        if (s.res.card.Count() < 3) { ++tooSmall; continue; }
        CardInfo ci;
        ci.key.pictureHash = CardHash(remix ? 2 : 1, Mix32(static_cast<uint64_t>(baseSeed) * 1315423911ull + i), m_model.step, req.creativity,
                                      keepPercent, sourceId);
        ci.key.strokes = s.res.card.Count();
        ci.key.fit = Painter::kCanvas;
        ci.key.seed = Mix32(static_cast<uint64_t>(baseSeed) * 1315423911ull + i);
        ci.key.candidates = req.creativity;
        ci.key.rounds = keepPercent;
        ci.key.engine = 100;
        ci.key.minWidth = 0;
        ci.name = prefixName + std::to_string(number) + (remix && !sourceName.empty() ? " (" + sourceName + ")" : std::string());
        ci.preset = remix ? kPresetRemix : kPresetDreamed;
        ci.seconds = seconds;
        ci.groupSize = count;
        const std::vector<uint8_t> dials = PainterData::FullFromCompact(s.res.card);
        std::string err;
        if (!m_d.cards->Save(ci, dials.data(), dials.size(), &err)) {
            ++saveFailed;
            if (firstSaveError.empty()) firstSaveError = err;
            continue;
        }
        ++number;
        ++made;
        strokesSum += s.res.card.Count();
        if (s.res.finishedByModel) ++byItself;
    }

    const bool stopped = StopRequested() || cancel.load();
    std::string text;
    if (remix) {
        text = std::to_string(made) + (made == 1 ? " new version of \"" : " new versions of \"") + sourceName + "\" " + (made == 1 ? "is" : "are") +
               " in the Gallery, marked Image to image.";
    } else {
        text = std::to_string(made) + (made == 1 ? " dreamed picture is" : " dreamed pictures are") + " in the Gallery, marked Dreamed.";
    }
    if (made > 0) text += " Average " + CountText(strokesSum / made) + " strokes, made in " + DurationText(seconds) + ".";
    if (stopped) text = "Stopped. " + text;
    if (tooSmall > 0) text += " " + std::to_string(tooSmall) + " had almost nothing on them and were left out.";
    LogLine(text + (byItself > 0 ? " " + std::to_string(byItself) + " finished by themselves." : std::string()));
    Update([&](PainterStatus& s) {
        s.madeCards = made;
        s.lastResult = text;
    });
    if (saveFailed > 0) {
        const std::string why = "Pictures could not be saved: " + firstSaveError;
        LogLine(why);
        ToastLine("error", why);
        Finish(PainterState::Problem, "Needs attention", why);
        return;
    }
    ToastLine(made > 0 ? (stopped ? "info" : "good") : "warn", made > 0 ? text : std::string("The Painter made no picture this time."));
    Finish(PainterState::Idle, stopped ? "Stopped" : "Done", "");
}

} // namespace XboxOTFM
