#pragma once
// The Painter as the app sees it (Stage C): one worker that does ONE job at a time -
//   Shapes   makes shape pictures and has the converter (on the graphics chip) turn them into cards: the Painter's school books,
//   Train    teaches the Painter from those cards (the trunk on the chip, the heads on the processor; on the processor alone when the chip
//            or its programs are not usable), with a speed readout, a held-back learning score and a checkpoint every minute and a half,
//   Dream    lets the Painter invent pictures from nothing,
//   Image    lets the Painter carry on from the first part of a picture that is already in the Gallery ("image to image").
// What it makes is saved as ordinary cards (StrokeStore), marked as dreamed, so the Gallery and the downloads show them like any other.
// There is no Windows code in here, so it is tested natively (with the software chip).
//
// The chip is shared with the converter: a Shapes job, and a Train job that uses the chip, hold the same mutex a conversion holds
// (deps.engineMutex) and let go as soon as deps.chipStop is set (the chip is being restarted or swapped), so the two never run at the same
// time. A job that was cut short that way (or by the app being put to sleep) carries on by itself when the chip is back.

#include "Converter.h"
#include "GpuCore.h"
#include "Json.h"
#include "PainterData.h"
#include "PainterGpu.h"
#include "PainterNet.h"
#include "StrokeStore.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace XboxOTFM {

// CardInfo::preset of the cards the Painter makes (0..3 are the converter's detail levels).
constexpr uint32_t kPresetDreamed = 4;    // invented from nothing
constexpr uint32_t kPresetRemix = 5;      // made by carrying on from another card
inline bool IsPainterPreset(uint32_t preset) { return preset >= kPresetDreamed; }
// "Low" ... "Ultra" for 0..3, "Dreamed" and "Image to image" for the Painter's cards.
const char* CardPresetName(uint32_t preset);

enum class PainterJobKind : uint32_t { None = 0, Shapes = 1, Train = 2, Dream = 3, Image = 4 };
enum class PainterState : uint32_t { Idle = 0, Working = 1, Stopping = 2, Problem = 3 };
const char* PainterJobName(PainterJobKind kind);
const char* PainterStateName(PainterState state);

struct PainterShapeSettings {
    uint32_t seed = 1;
    uint32_t candidates = 64;
    uint32_t rounds = 3;
    uint32_t thinnest = 60;    // hundredths of a pixel
};

struct PainterDeps {
    std::string root;                                  // the data folder; everything of the Painter lives in <root>/painter
    GpuCore* gpu = nullptr;                            // the chip (may be null or not ready: training then runs on the processor)
    Converter* converter = nullptr;                    // makes the shape cards (needs the chip)
    StrokeStore* cards = nullptr;                      // where the Painter's pictures are saved, and where "image to image" reads from
    std::mutex* engineMutex = nullptr;                 // the chip's mutex (shared with the converter's worker)
    std::atomic<bool>* chipStop = nullptr;             // set while somebody needs the chip for themselves
    std::function<bool()> chipUsable;                  // true when the chip is started and passed its self-test
    std::function<bool()> chipHasPrograms;             // true when the chip has the Painter's six programs (cheap, any thread)
    std::function<bool()> converting;                  // true while pictures are being converted
    std::function<PainterShapeSettings()> shapeSettings;
    std::function<void(const std::string& level, const std::string& text)> toast;
    std::function<void(const std::string& line)> log;
    // A chip step failed: deviceLost = the system took the graphics device away (the screen code must rebuild it), faulted = the chip
    // stopped answering and stays off until the app is restarted.
    std::function<void(bool deviceLost, bool faulted)> onChipProblem;
};

struct DreamRequest {
    uint32_t count = 6;          // 1 .. 24
    uint32_t creativity = 65;    // 20 .. 300 (percent): the temperature of every choice
    uint32_t seed = 0;           // 0 = a different one every time
};
struct ImageRequest {
    std::string cardId;          // the card to carry on from
    uint32_t keep = 30;          // percent of its strokes to keep (0 .. 95)
    uint32_t count = 3;          // 1 .. 12 variations
    uint32_t creativity = 65;
    uint32_t seed = 0;
};
struct TrainRequest {
    uint32_t minutes = 0;        // 0 = until stopped
    uint64_t maxSteps = 0;       // 0 = no limit (the tests use this)
};
struct ShapesRequest {
    uint32_t total = 3000;       // cards the shape pack should have in the end (8 .. 20000)
};

struct PainterPoint {
    uint64_t step = 0;
    float train = 0.0f;
    float held = -1.0f;          // negative: no held-back cards
};

struct PainterStatus {
    PainterState state = PainterState::Idle;
    PainterJobKind job = PainterJobKind::None;
    std::string text = "Ready";
    std::string problem;
    double fraction = -1.0;      // 0..1 of the job, negative when it has no end in sight
    double seconds = 0.0;        // since the job started
    double etaSeconds = -1.0;

    // the Painter
    bool modelReady = false;
    uint32_t channels = 0, layers = 0, hidden = 0;
    uint64_t params = 0, steps = 0, samples = 0;
    double loss = 0.0;           // smoothed learning score on the cards it learns from (lower is better), 0 = none yet
    double heldLoss = -1.0;      // the same on cards it has never learned from, negative = none
    uint32_t startColours = 0;

    // the school books
    uint32_t shapeCards = 0;
    uint64_t shapeStrokes = 0;
    uint32_t heldCards = 0;      // cards of the pack that are kept back for the held-back score

    // training readout
    bool onChip = false;
    std::string engineText;      // "graphics chip + processor" / "processor (4 threads)"
    std::string chipCheck;       // the line of the chip's own check for the Painter
    double blocksPerSecond = 0.0, stepsPerSecond = 0.0;
    double waitPercent = 0.0;    // share of the time the trainer waited for the next batch of examples
    uint64_t runSteps = 0;
    std::vector<PainterPoint> history;

    // what the last dream / image job did
    uint32_t madeCards = 0;
    std::string lastResult;

    bool programsLoaded = false; // the chip has the Painter's programs
    uint64_t version = 0;        // goes up with every change
};

class PainterService {
public:
    explicit PainterService(PainterDeps deps);
    ~PainterService();
    PainterService(const PainterService&) = delete;
    PainterService& operator=(const PainterService&) = delete;

    // Reads the saved Painter and shape pack (if there are any) and starts the worker. Shutdown() stops it (a running job saves first).
    void Start();
    void Shutdown();

    // ---- jobs: return at once. False (and `error`) when refused. Only one job runs at a time.
    bool StartShapes(const ShapesRequest& request, std::string* error);
    bool StartTrain(const TrainRequest& request, std::string* error);
    bool StartDream(const DreamRequest& request, std::string* error);
    bool StartImage(const ImageRequest& request, std::string* error);
    void StopJob();
    bool Busy() const;
    // True from the moment a Shapes or Train job is accepted until it is over (the converter must not start meanwhile).
    bool HoldsChip() const;
    // Called when the app is put to sleep: stops a running Shapes / Train job and remembers to carry on (waits at most maxMs).
    void PrepareForSuspend(int maxMs);
    // Carries on with a job that was cut short by a sleep or a chip reset, when the chip is usable again. True if it started again.
    bool ResumeAfterSuspend();
    bool ResumeAfterChipReset();

    // Forgets what the Painter learned (the shape pack stays). Refused while a job runs.
    bool ResetPainter(std::string* error);
    // Deletes the shape pack. Refused while a job runs.
    bool ClearShapes(std::string* error);

    PainterStatus Status() const;
    void WriteStatusJson(JsonWriter& w) const;

    // ---- for the developer tests
    void SetShapeOverrideForTests(uint32_t strokes, uint32_t fit) { m_testStrokes = strokes; m_testFit = fit; }
    void SetBatchForTests(uint32_t batch) { m_testBatch = batch; }
    void SetCheckpointSecondsForTests(double seconds) { m_checkpointSeconds = seconds; }
    void SetEvalSecondsForTests(double seconds) { m_evalSeconds = seconds; }
    void SetConfigForTests(const Painter::Config& cfg) { m_config = cfg; }
    void SetThreadsForTests(uint32_t threads) { m_threads = threads; }
    void SetTailDelayForTests(double seconds) { m_tailDelaySeconds = seconds; }   // a slow end of a learning job (final check + save), to test the timing
    void SetHeldForTests(uint32_t minPack, uint32_t cards) { m_heldMinPack = minPack; m_heldCards = cards; }
    void WaitIdleForTests(int maxMs);
    Painter::Model ModelForTests() const;               // only while no job runs
    std::string ModelPath() const { return m_folder + "/model.otpn"; }
    std::string ShapesPath() const { return m_folder + "/shapes.otcp"; }
    bool ResumeWaitingForTests() const;

private:
    struct Job {
        PainterJobKind kind = PainterJobKind::None;
        ShapesRequest shapes;
        TrainRequest train;
        DreamRequest dream;
        ImageRequest image;
    };
    class BatchQueue;

    void WorkerMain();
    void Run(const Job& job);
    void RunShapes(const ShapesRequest& request);
    void RunTrain(const TrainRequest& request);
    void RunDreams(const DreamRequest& dream, const ImageRequest* image);
    uint32_t HeldCount(size_t packSize) const { return packSize >= m_heldMinPack ? m_heldCards : 0; }
    bool Submit(const Job& job, std::string* error);
    void Finish(PainterState state, const std::string& text, const std::string& problem);
    void SetText(const std::string& text, double fraction, double eta);
    void LogLine(const std::string& line) const;
    void ToastLine(const std::string& level, const std::string& text) const;
    void NotifyChipProblem(bool deviceLost, bool faulted) const;
    bool StopRequested() const;
    bool ChipStopRequested() const;
    void RefreshFacts();
    void LoadFiles();
    bool SavePack(std::string* error);
    bool SaveModel(std::string* error);
    void RestoreLastCheckpoint();
    void NoteResume(bool interruptedByChip, bool completed, double remainingSeconds);
    uint32_t NextDreamNumber(const std::string& prefix) const;
    template <class F> void Update(F&& f);

    PainterDeps m_d;
    std::string m_folder;
    Painter::Config m_config;
    uint32_t m_threads = 1;
    uint32_t m_testStrokes = 0, m_testFit = 0, m_testBatch = 0;
    double m_checkpointSeconds = 90.0;
    double m_evalSeconds = 30.0;
    double m_tailDelaySeconds = 0.0;     // tests only
    uint32_t m_heldMinPack = 100;        // packs with fewer cards keep none back
    uint32_t m_heldCards = 40;           // the first so many cards of a bigger pack are kept back: the Painter never learns from them
    std::atomic<bool> m_gpuTrainingBroken{ false };   // a chip step failed: the chip is not used for training until it was restarted

    // the worker
    std::thread m_worker;
    std::mutex m_jobMutex;               // guards m_haveJob, m_job, m_current, m_resume*, and the busy flags' changes
    std::condition_variable m_jobCv;
    bool m_haveJob = false;
    Job m_job;
    Job m_current;                       // the job that runs (or was accepted last)
    bool m_resumeValid = false;          // a Shapes / Train job was cut short by a sleep or a chip reset and should carry on
    Job m_resumeJob;
    bool m_chipBackWhileBusy = false;    // the chip came back while a job was still ending: if that job wants to carry on, it does as soon as it is over
    std::atomic<bool> m_quit{ false };
    std::atomic<bool> m_stopJob{ false };
    std::atomic<bool> m_started{ false };
    std::atomic<bool> m_busy{ false };
    std::atomic<bool> m_chipJob{ false };

    // what the worker owns while a job runs (the screens only see the copies in m_status)
    Painter::Model m_model;
    PainterData::CardPack m_pack;

    mutable std::mutex m_mutex;          // guards m_status and m_jobStart
    PainterStatus m_status;
    std::chrono::steady_clock::time_point m_jobStart = std::chrono::steady_clock::now();
};

} // namespace XboxOTFM
