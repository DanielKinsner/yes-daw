// YES DAW - H11 headless app model.
//
// Keeps the JUCE shell and smoke tests on the same action IDs while Project loading and transport are
// wired to the real bundle reader and PlaybackEngine.

#pragma once

#if defined (YESDAW_LISTENING_BUILD)
#include "app/MusicalAudioListeningOpen.h"
#endif

#include "io/AudioImportFormat.h"

#include "io/PathText.h"   // file names as UTF-8 (never through the ANSI code page)
#include "analysis/LoudnessMeter.h"   // ADR-0053: the streaming meter behind the live readout (message thread)
#include "app/RecordingAssetCommit.h"
#include "app/ExportJob.h"   // G5.3 / ADR-0058
#include "app/StretchPreparationJob.h"
#include "app/AudioImportJob.h"
#include "engine/AuditionVoice.h"   // G5.2 cp2 / ADR-0056
#include "engine/ClipSilence.h"
#include "engine/LoudnessTap.h"
#include "engine/MidiSchedule.h"
#include "engine/OfflineRenderer.h"
#include "engine/PlaybackEngine.h"
#include "engine/RateMatchedView.h"   // ADR-0055: cross-rate Assets read through rate-matched views
#include "engine/ProjectMixerProjection.h"   // M13: the shared FX-insert node factory
#include "engine/ProjectUndo.h"
#include "engine/Recording.h"
#include "interchange/Smf.h"   // G3.7
#include "interchange/SmfSourceTracks.h"
#include "interchange/ProjectSmf.h"
#include "io/WavFile.h"
#include "persistence/AutosaveRecovery.h"
#include "persistence/ProjectBundle.h"
#include "ui/AutomationRide.h"   // G4.6 / ADR-0052
#include "ui/MissingAudio.h"   // ADR-0069 §3: a refused Restore names its asset as ADR-0062 does
#include "ui/UiActions.h"
#include "ui/TimelineCoordinates.h"
#include "ui/MidiCreationGeometry.h"
#include "ui/UiMixerSurface.h"   // ADR-0053: the loudness readout the header and mixer paint
#include "ui/UiPianoRollSurface.h"
#include "ui/UiPreferences.h"   // G5.6 / ADR-0061
#include "ui/UiColourValues.h"   // ADR-0063
#include "ui/UiThemeLayout.h"
#include "ui/WaveformPeakService.h"

#include <algorithm>
#include <iomanip>
#include <locale>
#include <random>
#include <sstream>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace yesdaw::ui {

struct UiDecodedAsset
{
    engine::EntityId      assetId;
    engine::SampleRate    sampleRate;
    std::uint64_t         frames = 0;
    std::uint16_t         channels = 0;
    // ADR-0059: the Asset's one decoded buffer — made once, never written again, held by reference by the model, the
    // engine's schedules and pads, export jobs and peak builds. Copying a UiDecodedAsset copies the pointer.
    std::shared_ptr<const engine::AssetSamples> samples;

    [[nodiscard]] std::span<const float> interleaved() const noexcept
    {
        return samples != nullptr ? std::span<const float> (samples->interleaved.data(), samples->interleaved.size())
                                  : std::span<const float> {};
    }

    // The one way to make one: the vector moves into a new immutable buffer (no copy); frames follow from it.
    [[nodiscard]] static UiDecodedAsset fromInterleaved (engine::EntityId assetId, engine::SampleRate sampleRate,
                                                         std::uint16_t channels, std::vector<float>&& interleaved)
    {
        UiDecodedAsset out;
        out.assetId = assetId;
        out.sampleRate = sampleRate;
        out.channels = channels;
        out.frames = channels > 0u ? static_cast<std::uint64_t> (interleaved.size() / channels) : 0u;
        auto buffer = std::make_shared<engine::AssetSamples>();
        buffer->channels = std::max<int> (1, channels);
        buffer->frames = out.frames;
        buffer->interleaved = std::move (interleaved);
        out.samples = std::move (buffer);
        return out;
    }

    // ADR-0059: the creation sites' finiteness pass (a published buffer is trusted by every reader).
    [[nodiscard]] static bool allFinite (std::span<const float> interleaved) noexcept
    {
        for (const float sample : interleaved)
            if (! std::isfinite (sample))
                return false;
        return true;
    }
};

enum class UiAppLoadStatus : std::uint8_t
{
    Ok = 0,
    BundleOpenFailed,
    ProjectReadFailed,
    PlaybackBuildFailed
};

struct UiAppLoadResult
{
    UiAppLoadStatus              status = UiAppLoadStatus::Ok;
    persistence::BundleResult    bundleResult;
    engine::OfflineRenderStatus  playbackStatus = engine::OfflineRenderStatus::Ok;
    engine::ProjectMixerProjectionError projectError;
    engine::MixerProjectionError mixerError;
    const char* listeningFailure = nullptr;

    [[nodiscard]] bool ok() const noexcept { return status == UiAppLoadStatus::Ok; }
};

// R5: one shared sentence for every open path that refuses — the launch, File > Open and the
// recents share the same words, named by `status` and the underlying playback refusal when the
// engine was the one who said no. An empty string for a successful load.
[[nodiscard]] inline std::string describeUiAppLoadFailure (const UiAppLoadResult& result)
{
    if (result.listeningFailure) return result.listeningFailure;
    switch (result.status)
    {
        case UiAppLoadStatus::Ok:
            return {};
        case UiAppLoadStatus::BundleOpenFailed:
            return result.bundleResult.message.empty()
                ? std::string { "the project bundle could not be opened" }
                : result.bundleResult.message;
        case UiAppLoadStatus::ProjectReadFailed:
            return result.bundleResult.message.empty()
                ? std::string { "the project data is invalid or corrupt" }
                : result.bundleResult.message;
        case UiAppLoadStatus::PlaybackBuildFailed:
            switch (result.playbackStatus)
            {
                case engine::OfflineRenderStatus::InvalidProject:           return "the project data is invalid";
                case engine::OfflineRenderStatus::InvalidTimeline:          return "the timeline is invalid";
                case engine::OfflineRenderStatus::EmptyTimeline:            return "the project is empty";
                case engine::OfflineRenderStatus::MissingAssetAudio:        return "missing audio for an asset";
                case engine::OfflineRenderStatus::AssetMetadataMismatch:    return "an audio file no longer matches its asset";
                case engine::OfflineRenderStatus::UnsupportedAssetChannels: return "an audio asset has an unsupported channel count";
                case engine::OfflineRenderStatus::UnsupportedTimeBase:      return "an unsupported clip time base";
                case engine::OfflineRenderStatus::SourceDecodeFailed:       return "an audio asset could not be decoded";
                case engine::OfflineRenderStatus::MidiProjectionFailed:     return "the MIDI graph could not be built";
                case engine::OfflineRenderStatus::ProjectProjectionFailed:  return "the project graph could not be built";
                case engine::OfflineRenderStatus::MixerProjectionFailed:    return "the mixer graph could not be built";
                case engine::OfflineRenderStatus::OutputTooLarge:           return "the project is too long";
                case engine::OfflineRenderStatus::RenderProducedNonFinite:  return "the project produced non-finite audio";
                case engine::OfflineRenderStatus::PreparationRequired:      return "musical audio needs preparation";
                case engine::OfflineRenderStatus::MusicalLinkedTakeUnsupported: return "a linked recording take cannot follow tempo";
                case engine::OfflineRenderStatus::TimeStretchFailed:        return "a time-stretched clip could not be prepared";
                case engine::OfflineRenderStatus::GraphNotBlockParallelSafe:return "the project graph is not safe for playback";
                case engine::OfflineRenderStatus::Cancelled:                return "the audio engine build was cancelled";
                case engine::OfflineRenderStatus::RangeOutsideRender:       return "the export range is outside the render";
                case engine::OfflineRenderStatus::Ok:                       return "the audio engine refused the project";
            }
            return "the audio engine refused the project";
    }
    return "unknown failure";
}

// A successfully opened bundle and its validated snapshot travel together until adoption.
// The shell can decode the snapshot's assets without reopening and rehashing the same bundle.
class UiPreparedProjectBundle final
{
public:
    UiPreparedProjectBundle() = default;
    UiPreparedProjectBundle (UiPreparedProjectBundle&&) = default;
    UiPreparedProjectBundle& operator= (UiPreparedProjectBundle&&) = default;
    UiPreparedProjectBundle (const UiPreparedProjectBundle&) = delete;
    UiPreparedProjectBundle& operator= (const UiPreparedProjectBundle&) = delete;

    [[nodiscard]] static UiAppLoadResult open (const std::filesystem::path& path,
                                              UiPreparedProjectBundle& out)
    {
        UiAppLoadResult result;
        UiPreparedProjectBundle prepared;
        result.bundleResult = persistence::ProjectBundleDb::openExistingBundle (path, prepared.db_);
        if (! result.bundleResult.ok())
        {
            result.status = UiAppLoadStatus::BundleOpenFailed;
            return result;
        }
        result.bundleResult = prepared.db_.readProjectSnapshot (prepared.project_);
        if (! result.bundleResult.ok())
        {
            result.status = UiAppLoadStatus::ProjectReadFailed;
            return result;
        }
        out = std::move (prepared);
        return result;
    }

    [[nodiscard]] const engine::Project& project() const noexcept { return project_; }

private:
    friend class UiAppModel;
    persistence::ProjectBundleDb db_;
    engine::Project project_;
};

enum class UiAppImportStatus : std::uint8_t
{
    Ok = 0,
    NoBundleOpen,
    InvalidDecodedAudio,
    AssetImportFailed,
    ProjectWriteFailed,
    PlaybackBuildFailed,
    // R7: the decoded audio is valid but at another sample rate — no resampler exists (and
    // never a silent hack), so importing it would play pitched/fast. Refused with the fact.
    SampleRateMismatch
};

// ADR-0054: one dropped audio file, decoded by the shell; and what a drop of several did.
struct UiAudioImportItem
{
    std::filesystem::path sourcePath;
    UiDecodedAsset decoded;
};

struct UiAudioDropResult
{
    std::size_t landed = 0;
    std::size_t tracksCreated = 0;
    std::size_t nextLane = 0;             // synchronous drops only; background receipts use captured IDs + landed
    std::vector<std::string> refusals;    // "<file>: <reason>" for each file the model refused
};

enum class UiAudioImportDisposition : std::uint8_t { Completed, Cancelled, Stale, Failed };

struct UiAudioImportStart
{
    bool accepted = false;
    std::uint64_t requestId = 0;
    std::string reason;
};

// A shell continues a mixed drop from these captured slots, never from current selection/lane indices.
// Refused audio consumes no slot. Cancellation, stale intent and adoption failure suppress its MIDI tail.
struct UiAudioImportCompletion
{
    app::AudioImportKey key;
    UiAudioImportDisposition disposition = UiAudioImportDisposition::Failed;
    bool samplerPad = false;
    bool selectionMayChange = false;
    bool selectedImportedClips = false;
    UiAudioDropResult placement;
    std::vector<engine::EntityId> landedTrackIds;
    double ownerBatchMilliseconds = 0.0;

    [[nodiscard]] bool allowsMidiTail() const noexcept
    {
        return ! samplerPad && disposition == UiAudioImportDisposition::Completed;
    }
};

struct UiAppImportResult
{
    UiAppImportStatus            status = UiAppImportStatus::Ok;
    persistence::BundleResult    bundleResult;
    engine::OfflineRenderStatus  playbackStatus = engine::OfflineRenderStatus::Ok;
    engine::ProjectMixerProjectionError projectError;
    engine::MixerProjectionError mixerError;

    [[nodiscard]] bool ok() const noexcept { return status == UiAppImportStatus::Ok; }
};

enum class UiAppRecordStatus : std::uint8_t
{
    Ok = 0,
    PreconditionsNotMet,
    SourceWriteFailed,
    AssetImportFailed,
    ProjectWriteFailed,
    PlaybackBuildFailed
};

struct UiRecordedAudioTake
{
    engine::EntityId assetId;
    engine::EntityId clipId;
    engine::EntityId trackId;
    engine::EntityId takeId;
    engine::Tick timelineStart = 0;
    std::uint64_t frames = 0;
    std::uint16_t channels = 0;
};

// E34: one note collected during a REAL capture session, stamped in DEVICE frames (the
// native shell's MIDI-input callback pairs on/off and stamps with the published cursor;
// tests inject directly).
struct UiCapturedMidiEvent
{
    std::int64_t deviceInputFrame = 0;
    std::uint8_t note = 60;
    float normalizedVelocity = 0.75f;
    std::int64_t lengthFrames = 0;
};

// E33: one row of the selected clip's take stack (takes on its track sharing its window).
struct UiClipTakeView
{
    engine::EntityId takeId;
    engine::EntityId clipId;
    std::uint32_t takeOrdinal = 0;
    bool audible = false;
};

struct UiRecordedMidiTake
{
    engine::EntityId midiClipId;
    engine::EntityId trackId;
    engine::Tick timelineStart = 0;
    engine::Tick timelineLength = 0;
    std::size_t noteCount = 0;
};

struct UiAppRecordResult
{
    UiAppRecordStatus status = UiAppRecordStatus::Ok;
    UiAppImportResult importResult;
    UiRecordedAudioTake take;
    UiRecordedMidiTake midiTake;
    UiActionState actionState {};

    [[nodiscard]] bool ok() const noexcept { return status == UiAppRecordStatus::Ok; }
};

struct UiRecordingDeviceSelection
{
    bool selected = false;
    std::uint32_t stableDeviceId = 0;
    std::uint32_t generation = 0;
    engine::SampleRate sampleRate;
    std::uint16_t inputChannels = 0;
    std::uint32_t maxBlockSize = 0;
    bool latencyCalibrated = false;
    std::int64_t inputLatencyFrames = 0;
    std::int64_t outputLatencyFrames = 0;
};

// E28: the REAL desktop device's opened profile — adopted into the recording device selection
// so Record unlocks from actual hardware with honest provenance (never the Test Device stamp).
struct UiRealRecordingDeviceProfile
{
    std::uint32_t stableDeviceId = 0;
    double sampleRateHz = 0.0;
    int inputChannels = 0;
    int maxBlockSize = 0;
    std::int64_t inputLatencyFrames = 0;
    std::int64_t outputLatencyFrames = 0;
};

// ADR-0060: the New Project dialog's choices (remembered per user in new-project.txt).
struct UiNewProjectChoices
{
    double sampleRateHz = 48'000.0;
    double bpm = 120.0;
    std::uint16_t meterNumerator = 4;
    std::uint16_t meterDenominator = 4;
    std::string templateName;   // empty = Default (one audio track)
};

// ADR-0060 cp3: one entry of the templates folder as the New Project dialog lists it.
struct UiTemplateInfo
{
    std::string name;      // the bundle's name without ".yesdaw" (UTF-8)
    std::string refusal;   // empty = usable; else why it cannot be chosen
    double sampleRateHz = 48'000.0;
    double bpm = 120.0;
    std::uint16_t meterNumerator = 4;
    std::uint16_t meterDenominator = 4;
};

struct UiRecordingTrackInputSelection
{
    bool armed = false;
    engine::EntityId trackId;
    std::size_t trackIndex = 0;
    std::uint16_t inputChannel = 0;
    // E29: record the picked mono channel, or the stereo pair (inputChannel, inputChannel+1).
    bool stereoPair = false;
};

struct UiRecordingCompSelection
{
    bool selected = false;
    std::size_t segmentCount = 0;
    engine::EntityId firstTakeId;
    engine::EntityId secondTakeId;
    engine::Tick firstTimelineStart = 0;
    engine::Tick firstTimelineLength = 0;
    engine::Tick gapStart = 0;
    engine::Tick gapLength = 0;
    engine::Tick secondTimelineStart = 0;
    engine::Tick secondTimelineLength = 0;
};

// SS-6: what a confirmed autosave held, so a drive can compare the project a recovery brings back.
struct UiProjectCounts
{
    std::size_t tracks = 0;
    std::size_t clips = 0;
    std::size_t midiClips = 0;
    std::size_t assets = 0;
};

struct UiAutosaveRecoveryPrompt
{
    bool pending = false;
    std::filesystem::path bundlePath;
    std::size_t trackCount = 0;
    std::size_t assetCount = 0;
    std::size_t clipCount = 0;
    std::size_t recordingTakeCount = 0;
    std::size_t midiClipCount = 0;
    std::size_t recordingCompSegmentCount = 0;
    std::int64_t snapshotWriteStamp = 0;   // ADR-0068 §7: the asking snapshot's write stamp (0 when nothing asks)
};

// ADR-0068 §6: the recovery question names what each side holds - the autosave's counts beside the open (saved)
// project's. The §6 sentence and rows, each count's noun singular for exactly one ("1 track").
[[nodiscard]] inline std::string autosaveRecoveryPromptText (const UiAutosaveRecoveryPrompt& autosaved,
                                                             const engine::Project& saved)
{
    const auto counted = [] (std::size_t n, const char* one, const char* many) {
        return std::to_string (n) + " " + (n == 1u ? one : many);
    };
    const auto holds = [&counted] (std::size_t tracks, std::size_t clips, std::size_t midiClips, std::size_t takes) {
        return counted (tracks, "track", "tracks") + ", " + counted (clips, "audio clip", "audio clips") + ", "
             + counted (midiClips, "MIDI clip", "MIDI clips") + ", " + counted (takes, "take", "takes") + ".";
    };
    return "A snapshot of this project was autosaved after your last Save. Restore it, or discard it and keep the saved "
           "version?\nAutosaved: "
         + holds (autosaved.trackCount, autosaved.clipCount, autosaved.midiClipCount, autosaved.recordingTakeCount)
         + "\nSaved: "
         + holds (saved.tracks.size(), saved.clips.size(), saved.midiClips.size(), saved.recordingTakes.size());
}

class UiAppModel
{
public:
    static constexpr engine::Tick kFirstTrackAutomationBreakpointAddTick = 1'920;
    static constexpr double kFirstTrackAutomationBreakpointAddValue = 0.50;
    static constexpr double kFirstTrackSendLevelEditValue = 0.80;
    // M11: how many Tracks may be armed at once. Each armed Track owns a fixed capture slot
    // (its own SPSC FIFO + picked channel window), so the ceiling is real storage, not a policy
    // number — the audio thread never allocates to add a track mid-session.
    static constexpr std::size_t kMaxArmedRecordingTracks = 8;

    [[nodiscard]] const UiActionRegistry& registry() const noexcept { return registry_; }
    [[nodiscard]] const UiActionContext& context() const noexcept { return context_; }
    [[nodiscard]] UiActionContext contextSnapshot() const noexcept
    {
        UiActionContext snapshot = context_;
        if (playback_ != nullptr)
        {
            snapshot.isPlaying = playback_->isPlaying();
            snapshot.loopEnabled = playback_->loopEnabled();
            snapshot.playheadFrame = playback_->playheadFrame();
            snapshot.shuttlePlaybackRate = playback_->playbackRate();
        }
        return snapshot;
    }
    void refreshTransportSnapshot()
    {
        syncContextFromPlayback();
        const auto status = playback_ != nullptr ? playback_->metronomeLookupStatus() : engine::TimeLookupStatus::Ok;
        if (status != engine::TimeLookupStatus::Ok && status != observedMetronomeFailure_)
            reportStatus ("Metronome unavailable: musical timing lookup failed", true);
        observedMetronomeFailure_ = status;
    }

    // ADR-0053: the live loudness readout. The UI tick drains the engines' tap into the streaming meter here, on
    // the message thread. A fresh measurement starts when the transport starts playing or the playhead is located
    // while playing (restartLiveLoudness, run before that command is posted) and when the engine's rate or master
    // width changes; a loop wrap is one continuous listen; stopped, nothing is written and the values hold.
    void serviceLiveLoudness()
    {
        bool fed = false;
        loudnessTap_.drain (loudnessScratch_, [this, &fed] (const float* samples, std::size_t frames,
                                                            std::size_t channels, double rate) {
            const auto width = static_cast<std::uint32_t> (channels);
            const auto hz = static_cast<std::uint32_t> (std::lround (rate));
            if (! liveLoudness_.ready() || liveLoudness_.channels() != width || liveLoudness_.sampleRate() != hz)
            {
                if (liveLoudness_.reset (width, hz) != analysis::LoudnessStatus::Ok)
                    return;
                liveLoudnessOverflowMark_ = loudnessTap_.overflowCount();
            }
            fed = liveLoudness_.add (std::span<const float> (samples, frames * channels)) == analysis::LoudnessStatus::Ok
                  || fed;
        });
        if (fed)
            liveLoudnessReadout_ = readLiveLoudness();
    }

    [[nodiscard]] const UiMixerLoudnessReadout& liveLoudnessReadout() const noexcept { return liveLoudnessReadout_; }
    [[nodiscard]] std::uint64_t liveLoudnessOverflowCount() const noexcept { return loudnessTap_.overflowCount(); }
    [[nodiscard]] std::uint64_t liveLoudnessFrames() const noexcept { return liveLoudness_.frames(); }   // since the reset

    // CONTROL THREAD: observe Audio's one-shot completion, even if a later loop/seek has
    // already moved the published playhead below the accepted boundary. The capture FIFO is
    // already punch-gated there; the deterministic test-device path commits its Take here.
    void serviceRecordingCountIn()
    {
        if (! context_.recordCountInActive)
            return;

        syncContextFromPlayback();
        if (recordCountIn_ == nullptr || ! recordCountIn_->completed())
            return;

        context_.recordCountInActive = false;
        if (deterministicRecordCountInPending_)
        {
            deterministicRecordCountInPending_ = false;
            applyMetronomeToPlayback();
            (void) recordDeterministicTestAudioTake (
                static_cast<engine::Tick> (recordCountInEndFrame_), true);
            return;
        }

        context_.isRecording = captureActive_.load (std::memory_order_acquire);
        applyMetronomeToPlayback();
    }
    [[nodiscard]] const engine::Project& project() const noexcept { return project_; }
    [[nodiscard]] engine::EntityId selectedTimelineClipId() const noexcept { return selectedTimelineClipId_; }
    [[nodiscard]] std::size_t selectedTimelineClipCount() const noexcept { return selectedTimelineClipIds_.size(); }
    [[nodiscard]] bool isTimelineClipSelected (engine::EntityId clipId) const noexcept
    {
        return std::find (selectedTimelineClipIds_.begin(), selectedTimelineClipIds_.end(), clipId)
            != selectedTimelineClipIds_.end();
    }
    [[nodiscard]] engine::EntityId selectedMidiClipId() const noexcept { return selectedMidiClipId_; }
    [[nodiscard]] engine::EntityId selectedMidiNoteId() const noexcept { return selectedMidiNoteId_; }
    [[nodiscard]] const std::filesystem::path& bundlePath() const noexcept { return bundlePath_; }
    [[nodiscard]] bool playbackReady() const noexcept { return playback_ != nullptr; }
    // R12: how many times the PlaybackEngine has been REPLACED (a rebuild), and how many live
    // scalar commands the running engine's audio thread has applied. Together they are the
    // mechanical no-rebuild proof: a live scalar edit advances the second and never the first.
    [[nodiscard]] std::uint64_t playbackReplaceCount() const noexcept { return playbackReplaceCount_; }
    // G4.6 / ADR-0052: the A toggle's state is the selected track's (the shell keeps which tracks show lanes).
    void setTimelineAutomationTrackLaneVisible (bool visible) noexcept
    {
        context_.timelineAutomationTrackLaneVisible = visible;
        context_.timelineAutomationTrackIndex = visible ? 0 : -1;
    }
    // G0.5: how many edits took the live placement lane, and how many schedules the audio thread
    // has installed on the running engine (B4's mechanical proof).
    [[nodiscard]] std::uint64_t livePlacementEdits() const noexcept { return livePlacementEdits_; }
    [[nodiscard]] std::uint64_t playbackLiveSchedulesApplied() const noexcept
    {
        return playback_ != nullptr ? playback_->liveSchedulesApplied() : 0;
    }
    [[nodiscard]] std::uint64_t playbackLiveMidiSchedulesApplied() const noexcept
    {
        return playback_ != nullptr ? playback_->liveMidiSchedulesApplied() : 0;
    }
    // Owner tick only: a rejected audio-side install must converge, not leave a saved edit silent.
    void serviceLiveMidiEdits()
    {
        if (playback_ == nullptr)
            return;
        const auto rejected = playback_->liveMidiSchedulesRejected();
        if (rejected == observedMidiScheduleRejects_)
            return;
        observedMidiScheduleRejects_ = rejected;
        if (! rebuildPlaybackForCurrentProject())
            reportStatus ("Playback error: the saved MIDI edit could not be applied", true);
    }
    [[nodiscard]] std::uint64_t playbackLiveScalarsApplied() const noexcept
    {
        return playback_ != nullptr ? playback_->liveScalarsApplied() : 0;
    }
    // G0.3 (ADR-0046 §6): the audio callback is never removed by a UI action. An engine or
    // monitor-chain swap publishes the NEW object to the device thread atomically and RETIRES the
    // old one instead of destroying it under a callback that may still be inside it. Retired
    // objects are freed once the device thread has started two blocks past the retirement (the
    // block after the swap already loaded the new pointer, and the block before it — the last
    // that could have loaded the old one — has finished on that single sequential thread), or at
    // once while no device callback is live (headless harness, no device, callback suspended).
    void setDeviceCallbackLive (bool live) noexcept { deviceCallbackLive_ = live; }
    [[nodiscard]] bool deviceCallbackLive() const noexcept { return deviceCallbackLive_; }

    void reclaimRetiredAudioObjects()
    {
        // G0.5: the engine's janitor frees retired ClipSchedules (and graphs) the audio thread is
        // provably past — the same processedGen fence-post ADR-0006 uses for graph swaps.
        if (playback_ != nullptr)
            (void) playback_->reclaim();

        const std::uint64_t started = deviceBlocksStarted_.load (std::memory_order_acquire);
        const bool live = deviceCallbackLive_;
        const auto reclaimable = [live, started] (std::uint64_t retiredAtBlock) noexcept {
            return ! live || started >= retiredAtBlock + 2u;
        };
        std::erase_if (retiredPlayback_,
                       [&] (const RetiredPlayback& r) { return reclaimable (r.retiredAtBlock); });
        std::erase_if (retiredCountIns_,
                       [&] (const RetiredCountIn& r) { return reclaimable (r.retiredAtBlock); });
        std::erase_if (retiredMonitorChains_,
                       [&] (const RetiredMonitorChain& r) { return reclaimable (r.retiredAtBlock); });
        std::erase_if (retiredAuditions_,
                       [&] (const RetiredAudition& r) { return reclaimable (r.retiredAtBlock); });
    }

    [[nodiscard]] std::size_t retiredAudioObjectCount() const noexcept
    {
        return retiredPlayback_.size() + retiredCountIns_.size() + retiredMonitorChains_.size() + retiredAuditions_.size();
    }

    // ---- ADR-0056 cp2: the audition voice — a file heard on the monitor path, never in the mix ----

    // Start hearing `decoded` (from `source`) from its frame 0, at the project rate (ADR-0055's live view when its
    // rate differs). Refused, with its reason on the status line and nothing published, when no audio device is
    // open or the audio is not usable. A running audition is stopped first.
    [[nodiscard]] bool startAudition (const UiDecodedAsset& decoded, const std::filesystem::path& source)
    {
        const std::string name = yesdaw::io::utf8Text (source.filename());
        if (! deviceCallbackLive_)
        {
            reportStatus ("Audition refused: " + name + ": no audio device", true);
            return false;
        }
        if (! decodedAudioIsValid (decoded) || (decoded.channels != 1u && decoded.channels != 2u))
        {
            reportStatus ("Audition refused: " + name + ": not usable audio", true);
            return false;
        }
        auto voice = std::make_unique<engine::AuditionVoice>();
        voice->channels = decoded.channels;
        const double projectRateHz = project_.sampleRate.isValid() ? project_.sampleRate.hz : decoded.sampleRate.hz;
        if (decoded.sampleRate.hz != projectRateHz)
        {
            const std::shared_ptr<const engine::AssetSamples> view = engine::buildRateMatchedSamples (
                decoded.interleaved(), decoded.channels, decoded.sampleRate.hz, projectRateHz,
                engine::ResampleQuality::LivePlayback);
            if (view == nullptr || view->frames == 0u)
            {
                reportStatus ("Audition refused: " + name + ": not usable audio", true);
                return false;
            }
            voice->interleaved = view->interleaved;
            voice->frames = view->frames;
        }
        else
        {
            voice->interleaved.assign (decoded.interleaved().begin(), decoded.interleaved().end());
            voice->frames = decoded.frames;
        }
        stopAudition();
        auditionVoice_ = std::move (voice);
        auditionSource_ = source;
        audioAudition_.store (auditionVoice_.get(), std::memory_order_release);
        return true;
    }

    // Stop the audition (a second press, Play, Record, the browser closing): the device thread stops reading it at
    // its next block; the voice is freed under the device-block watermark (ADR-0046 §6).
    void stopAudition()
    {
        if (auditionVoice_ == nullptr)
            return;
        audioAudition_.store (nullptr, std::memory_order_release);
        retiredAuditions_.push_back ({ std::move (auditionVoice_), deviceBlocksStarted_.load (std::memory_order_acquire) });
        auditionSource_.clear();
    }

    // The UI tick: a voice that played to its end is retired like any other.
    void serviceAudition()
    {
        if (auditionVoice_ != nullptr && auditionVoice_->finished.load (std::memory_order_acquire))
            stopAudition();
    }

    [[nodiscard]] bool auditioning() const noexcept
    {
        return auditionVoice_ != nullptr && ! auditionVoice_->finished.load (std::memory_order_acquire);
    }
    [[nodiscard]] const std::filesystem::path& auditionSource() const noexcept { return auditionSource_; }

    [[nodiscard]] std::uint64_t deviceBlocksStarted() const noexcept
    {
        return deviceBlocksStarted_.load (std::memory_order_acquire);
    }
    void setPlaybackMaxBlockSize (int maxBlockSize) noexcept
    {
        if (maxBlockSize > 0)
            playbackMaxBlockSize_ = maxBlockSize;
    }
    [[nodiscard]] bool locatePlaybackFrame (std::int64_t timelineFrame) noexcept
    {
        if (playback_ == nullptr || ! postLocateStartingListen (timelineFrame))
            return false;

        drainTransport (*playback_);
        syncContextFromPlayback();
        context_.lastLocateFrame = context_.playheadFrame;
        ++pianoLocateGeneration_;
        ++context_.commandDispatchCount;
        return true;
    }

    // ADR-0053: the monitor's gain — Mute 0 (whatever Dim is), else Dim's -20 dB, else unity.
    [[nodiscard]] static float monitorTargetGainFor (bool dimmed, bool muted) noexcept
    {
        if (muted)
            return 0.0f;
        return dimmed ? static_cast<float> (std::pow (10.0, UiThemeLayout::monitorDimDb / 20.0)) : 1.0f;
    }

    void publishMonitorTarget() noexcept
    {
        monitorTargetGain_.store (monitorTargetGainFor (context_.monitorDimmed, context_.monitorMuted),
                                  std::memory_order_relaxed);
    }

    // DEVICE thread (ADR-0053): the monitor's LAST stage — after the engine, the click, input monitoring and the
    // header's peak scan (the shell calls it after accountDeviceBlockPeaks), one gain on every output channel. Each
    // new target starts a linear 5 ms ramp from wherever the gain is, timed at the device's rate (the engine's when
    // the caller has none — a harness block); unity with no ramp running leaves the block untouched, bit for bit.
    // Plain arithmetic on preowned state — no allocation, lock, log or I/O.
    void applyMonitorStage (float* const* outputChannels, int numOutputChannels, int numFrames,
                            double deviceRateHz = 0.0) noexcept YESDAW_RT_HOT
    {
        const float target = monitorTargetGain_.load (std::memory_order_relaxed);
        if (target != monitorRampTarget_)
        {
            double rateHz = deviceRateHz;
            if (! (rateHz > 0.0))
            {
                const engine::PlaybackEngine* const playback = audioPlayback_.load (std::memory_order_acquire);
                rateHz = playback != nullptr && playback->sampleRate().hz > 0.0 ? playback->sampleRate().hz : 48'000.0;
            }
            const int rampFrames = std::max (1, static_cast<int> (std::lround (UiThemeLayout::monitorRampSeconds * rateHz)));
            monitorRampTarget_ = target;
            monitorRampStep_ = (target - monitorGain_) / static_cast<float> (rampFrames);
            monitorRampFramesLeft_ = rampFrames;
        }
        if (monitorRampFramesLeft_ == 0 && monitorGain_ == 1.0f)
            return;

        for (int frame = 0; frame < numFrames; ++frame)
        {
            if (monitorRampFramesLeft_ > 0)
                monitorGain_ = --monitorRampFramesLeft_ == 0 ? monitorRampTarget_ : monitorGain_ + monitorRampStep_;
            if (outputChannels == nullptr)
                continue;
            for (int channel = 0; channel < numOutputChannels; ++channel)
                if (float* const samples = outputChannels[channel]; samples != nullptr)
                    samples[frame] *= monitorGain_;
        }
    }

    [[nodiscard]] float monitorGainForTest() const noexcept { return monitorGain_; }   // harness: the device thread's gain
    // ADR-0059's gate: the distinct sample buffers (by address) held by the decode list, the rate-matched views and the
    // owners handed to the engine — one per decoded Asset plus its cross-rate views when nothing is copied.
    [[nodiscard]] std::vector<const void*> distinctDecodedBuffersForTest() const
    {
        std::vector<const void*> out;
        const auto add = [&out] (const void* buffer) {
            if (buffer != nullptr && std::find (out.begin(), out.end(), buffer) == out.end())
                out.push_back (buffer);
        };
        for (const UiDecodedAsset& decoded : decodedAssets_)
            add (decoded.samples.get());
        const std::lock_guard<std::mutex> lock (rateMatchedViewsMutex_);   // read only: it never builds a view
        for (const OwnedRateMatchedView& cached : rateMatchedViews_)
            add (cached.view.get());
        return out;
    }
    // ADR-0059's gates: Assets the live engine's build had to copy (0 when it got every buffer), and peak requests
    // still holding buffers.
    [[nodiscard]] std::size_t engineCopiedAssetsForTest() const noexcept
    {
        return playback_ != nullptr ? playback_->copiedAssetCount() : 0u;
    }
    [[nodiscard]] std::uint64_t waveformRequestsPendingForTest() const noexcept { return waveformService_.pendingCount(); }
    [[nodiscard]] engine::EntityId allocateSessionEntityIdForTest (std::uint8_t seed) const   // harness: the id law
    {
        return allocateSessionEntityId (seed);
    }

    [[nodiscard]] bool processDeviceAudioBlock (float* const* outputChannels,
                                                int numOutputChannels,
                                                int numFrames) noexcept YESDAW_RT_HOT
    {
        return processDeviceAudioBlock (nullptr, 0, outputChannels, numOutputChannels, numFrames);
    }

    // Input-aware device block (usable-DAW P0-1): while a capture session is live, the callback's
    // input channels run through the proven H5 capture pipeline (bounded FIFO, latency-compensated
    // placement) BEFORE playback renders — same RT contract as the hardware recording checker.
    [[nodiscard]] bool processDeviceAudioBlock (const float* const* inputChannels,
                                                int numInputChannels,
                                                float* const* outputChannels,
                                                int numOutputChannels,
                                                int numFrames) noexcept YESDAW_RT_HOT
    {
        // G0.3: the block counter the retire law reads — bumped BEFORE the engine pointer is
        // loaded, so "started >= retiredAtBlock + 2" proves the old object is no longer in use.
        deviceBlocksStarted_.fetch_add (1u, std::memory_order_acq_rel);
        engine::PlaybackEngine* const playback = audioPlayback_.load (std::memory_order_acquire);
        if (playback == nullptr || numFrames < 0 || numFrames > playback->maxBlockSize())
        {
            zeroAudioOutputs (outputChannels, numOutputChannels, numFrames);
            return false;
        }

        // E30: live input metering while ARMED — the picked channel window's block peak is
        // published for the UI meters, capture running or not. Atomics only; no locks.
        // M11: one peak per ARMED Track, so every armed strip meters its OWN input.
        const std::size_t armedPickCount = std::min (armedPickCount_.load (std::memory_order_acquire),
                                                     kMaxArmedRecordingTracks);
        if (armedPickCount > 0 && inputChannels != nullptr && numInputChannels > 0)
        {
            for (std::size_t pick = 0; pick < armedPickCount; ++pick)
            {
                const std::uint32_t armedPick = armedPicksPacked_[pick].load (std::memory_order_acquire);
                if (armedPick == 0u)
                    continue;

                const int meterBase = static_cast<int> (armedPick & 0xFFFFu) - 1;
                const int meterWidth = (armedPick & 0x10000u) != 0u ? 2 : 1;
                float peak = 0.0f;
                if (meterBase >= 0 && meterBase + meterWidth <= numInputChannels)
                {
                    for (int channel = 0; channel < meterWidth; ++channel)
                    {
                        const float* samples = inputChannels[meterBase + channel];
                        if (samples == nullptr)
                            continue;
                        for (int frame = 0; frame < numFrames; ++frame)
                            peak = std::max (peak, std::abs (samples[frame]));
                    }
                }
                // ADR-0067 §5: every processed block's peak reaches the UI, not just the last.
                armedInputPeaks_[pick].publishBlock (peak);
            }
        }

        if (captureActive_.load (std::memory_order_acquire)
            && inputChannels != nullptr
            && numInputChannels > 0)
        {
            // E29: the capture reads the PICKED channel window (mono channel N or the stereo
            // pair N,N+1), published with the config before the active flag. Stack view only —
            // no allocation on the audio thread.
            // M11: one slot per armed Track, each reading its own picked window out of the SAME
            // device block into its own FIFO.
            const std::size_t slotCount = std::min (captureSlotCount_.load (std::memory_order_acquire),
                                                    kMaxArmedRecordingTracks);
            for (std::size_t index = 0; index < slotCount; ++index)
            {
                CaptureSlot& slot = captureSlots_[index];
                const int base = slot.baseChannel;
                const int width = slot.config.channels;
                if (base < 0 || width <= 0 || width > engine::kMaxRecordingChannels
                    || base + width > numInputChannels)
                    continue;

                const float* picked[engine::kMaxRecordingChannels] = {};
                for (int channel = 0; channel < width; ++channel)
                    picked[channel] = inputChannels[base + channel];
                // E32: the mapping needs a MONOTONIC device frame — the transport playhead
                // wraps while looping, which would pin every cycle to take ordinal 0. The
                // cursor seeds from the playhead on the first captured block and then advances
                // by block size (audio-thread-only while the session is active).
                if (slot.deviceFrameCursor < 0)
                    slot.deviceFrameCursor = playback->playheadFrame();
                (void) engine::captureRecordingInputBlock (
                    slot.fifo, slot.config, slot.deviceFrameCursor, picked, width, numFrames);
                slot.deviceFrameCursor += numFrames;
                // E34: publish the cursor so the shell's MIDI-input callback can stamp notes.
                // Every slot advances identically, so the primary slot's cursor IS the session's.
                if (index == 0)
                    captureDeviceFramePublished_.store (slot.deviceFrameCursor,
                                                        std::memory_order_release);
            }
        }

        playback->processBlock (outputChannels, numOutputChannels, numFrames);

        // E31: DirectInput monitoring — the armed pick SUMS into the live outputs (mono pick
        // to every output, stereo pair channel-to-channel). Plain loops, no allocation or
        // locks; Off/Unselected/LatencyCompensated sum nothing.
        // M11: every armed Track's pick monitors, so a whole armed kit is audible.
        if (monitorDirectInput_.load (std::memory_order_acquire)
            && armedPickCount > 0 && inputChannels != nullptr && numInputChannels > 0)
        {
            for (std::size_t pick = 0; pick < armedPickCount; ++pick)
            {
                const std::uint32_t armedPick = armedPicksPacked_[pick].load (std::memory_order_acquire);
                if (armedPick == 0u)
                    continue;

                const int monitorBase = static_cast<int> (armedPick & 0xFFFFu) - 1;
                const int monitorWidth = (armedPick & 0x10000u) != 0u ? 2 : 1;
                if (monitorBase < 0 || monitorBase + monitorWidth > numInputChannels)
                    continue;

                for (int out = 0; out < numOutputChannels; ++out)
                {
                    float* dest = outputChannels[out];
                    const float* source = inputChannels[monitorBase
                                                        + (monitorWidth == 2 ? std::min (out, 1) : 0)];
                    if (dest == nullptr || source == nullptr)
                        continue;
                    for (int frame = 0; frame < numFrames; ++frame)
                        dest[frame] += source[frame];
                }
            }
        }

        // M13: LatencyCompensated monitoring — the armed pick runs through the ARMED TRACK'S OWN
        // STRIP DSP (pan/FX/fader, in the strip's order), so the performer hears the mix path and
        // the monitored signal carries exactly the strip's own latency — the same delay the
        // recorded take will have when it plays back through that strip. The chain is built and
        // prepared on the control thread and published as a pointer; the audio thread only copies,
        // calls the same Node::process the graph calls, and sums. No allocation, no locks.
        MonitorChain* const monitorChain = audioMonitorChain_.load (std::memory_order_acquire);
        if (monitorChain != nullptr
            && inputChannels != nullptr
            && numInputChannels > 0
            && numFrames <= monitorChain->maxBlockSize
            && monitorChain->baseChannel >= 0
            && monitorChain->baseChannel + monitorChain->pickWidth <= numInputChannels)
        {
            float* const* const chainChannels = monitorChain->channelPointers.data();
            for (int channel = 0; channel < kMonitorChainChannels; ++channel)
            {
                float* const dest = chainChannels[channel];
                const float* const source = channel < monitorChain->pickWidth
                    ? inputChannels[monitorChain->baseChannel + channel]
                    : nullptr;
                if (source != nullptr)
                {
                    for (int frame = 0; frame < numFrames; ++frame)
                        dest[frame] = source[frame];
                }
                else
                {
                    for (int frame = 0; frame < numFrames; ++frame)
                        dest[frame] = 0.0f;
                }
            }

            engine::EventStream monitorEvents;
            engine::Transport monitorTransport;
            monitorTransport.projectSampleRate = engine::SampleRate { monitorChain->sampleRateHz };
            monitorTransport.timelineFrame = playback->playheadFrame();
            monitorTransport.hasTimelineFrame = true;
            monitorTransport.isPlaying = playback->isPlaying();
            const engine::ProcessArgs monitorArgs {
                engine::AudioBlock { chainChannels, kMonitorChainChannels },
                monitorEvents,
                monitorTransport,
                numFrames
            };
            for (const std::unique_ptr<engine::Node>& node : monitorChain->nodes)
                node->process (monitorArgs);

            for (int out = 0; out < numOutputChannels; ++out)
            {
                float* const dest = outputChannels[out];
                const float* const source = chainChannels[std::min (out, kMonitorChainChannels - 1)];
                if (dest == nullptr || source == nullptr)
                    continue;
                for (int frame = 0; frame < numFrames; ++frame)
                    dest[frame] += source[frame];
            }
        }

        // ADR-0056 cp2: the audition voice sums in last — after the engine (so never in its loudness tap, an export,
        // a bounce or a recording) and after input monitoring, before the shell's peak scan and the monitor stage.
        if (engine::AuditionVoice* const voice = audioAudition_.load (std::memory_order_acquire); voice != nullptr)
            engine::sumAuditionVoice (*voice, outputChannels, numOutputChannels, numFrames);
        return true;
    }

    // E28 (control thread): a real device opened — adopt its ACTUAL profile (input count,
    // stable id, driver latencies). Inputless devices adopt honestly: Record stays locked by
    // inputChannels == 0. The Test Device stamp remains only for the harness path.
    [[nodiscard]] bool adoptRealRecordingDevice (const UiRealRecordingDeviceProfile& profile)
    {
        if (profile.stableDeviceId == 0u || profile.sampleRateHz <= 0.0
            || profile.inputChannels < 0 || profile.maxBlockSize <= 0
            || profile.inputLatencyFrames < 0 || profile.outputLatencyFrames < 0)
            return false;

        recordingDevice_.selected = true;
        recordingDevice_.stableDeviceId = profile.stableDeviceId;
        // G0.4 (a G0.3 consequence): the generation is monotonic across project resets so every
        // adoption — including the re-adoption after attachProjectBundle — is a NEW generation
        // the shell's choosers re-read; and the real profile is remembered so a project change
        // never forgets the hardware (the old per-action callback re-registration used to
        // re-adopt it by accident).
        recordingDevice_.generation = ++recordingDeviceGenerationCounter_;
        adoptedRealDevice_ = profile;
        recordingDevice_.sampleRate = engine::SampleRate { profile.sampleRateHz };
        recordingDevice_.inputChannels = static_cast<std::uint16_t> (
            std::min (profile.inputChannels,
                      static_cast<int> (std::numeric_limits<std::uint16_t>::max())));
        recordingDevice_.maxBlockSize = static_cast<std::uint32_t> (profile.maxBlockSize);
        recordingDevice_.latencyCalibrated = false;   // driver-reported, never claimed calibrated
        recordingDevice_.inputLatencyFrames = profile.inputLatencyFrames;
        recordingDevice_.outputLatencyFrames = profile.outputLatencyFrames;
        syncRecordingContext();
        // R7: the engine pulls frames 1:1, so a device at another rate plays every project at
        // the wrong speed — a fact the user must see, not a silent detune.
        if (context_.projectLoaded && profile.sampleRateHz != project_.sampleRate.hz)
            reportStatus ("Audio device runs at "
                              + std::to_string (static_cast<long long> (profile.sampleRateHz))
                              + " Hz but this project is "
                              + std::to_string (static_cast<long long> (project_.sampleRate.hz))
                              + " Hz - playback speed will be wrong",
                          true);
        return true;
    }

    // E29 (control thread): pick the recorded input — mono channel N, or the stereo pair
    // (N, N+1). Guarded against the ADOPTED device's real input count; the pick survives
    // arm toggles and re-adoption narrows it back in range on the next arm.
    [[nodiscard]] bool setRecordingInputChannel (std::uint16_t baseChannel, bool stereoPair)
    {
        if (captureActive_.load (std::memory_order_acquire))
            return false;
        const std::uint16_t width = stereoPair ? 2u : 1u;
        if (! recordingDevice_.selected
            || static_cast<std::uint32_t> (baseChannel) + width > recordingDevice_.inputChannels)
            return false;

        pickedInputChannel_ = baseChannel;
        pickedInputStereoPair_ = stereoPair;
        // M11: the global pick retargets the PRIMARY armed Track only — the other armed Tracks
        // keep their own picks (setRecordingInputChannelForTrack is the per-Track verb).
        if (! armedTrackInputs_.empty())
        {
            armedTrackInputs_.front().inputChannel = baseChannel;
            armedTrackInputs_.front().stereoPair = stereoPair;
        }
        ++context_.commandDispatchCount;
        syncRecordingContext();
        return true;
    }

    // CONTROL THREAD: arm-and-roll a real capture session. The config is published before the active
    // flag so the audio thread never reads a torn config.
    [[nodiscard]] bool startRealRecordingCapture (int deviceInputChannels,
                                                  double deviceSampleRateHz,
                                                  std::int64_t inputLatencyFrames,
                                                  std::int64_t outputLatencyFrames)
    {
        if (! context_.projectLoaded || playback_ == nullptr
            || captureActive_.load (std::memory_order_acquire)
            || deviceInputChannels <= 0 || deviceSampleRateHz <= 0.0
            || inputLatencyFrames < 0 || outputLatencyFrames < 0)
            return false;

        // E28: capture NEVER rolls unarmed — a real take's target track and provenance come
        // from the armed selection, not a silent fallback to the first track.
        if (armedTrackInputs_.empty() || ! recordingDevice_.selected
            || recordingDevice_.inputChannels == 0u
            || armedTrackInputs_.size() > kMaxArmedRecordingTracks)
            return false;

        // E29: the capture width and base come from the armed selection's channel pick — mono
        // channel N or the stereo pair — never "whatever the device gives".
        // M11: EVERY armed Track's pick is validated before a single slot is published, so a
        // half-armed session can never roll.
        for (const UiRecordingTrackInputSelection& armed : armedTrackInputs_)
        {
            const int pickWidth = armed.stereoPair ? 2 : 1;
            const int pickBase = armed.inputChannel;
            if (! armed.armed
                || pickBase + pickWidth > deviceInputChannels
                || pickBase + pickWidth > static_cast<int> (recordingDevice_.inputChannels)
                || pickWidth > engine::kMaxRecordingChannels)
                return false;
        }

        // The recording WINDOW is shared by every armed Track: one count-in, one loop region,
        // one latency model, so every take of the session lands on the same compensated frame.
        engine::RecordingConfig sharedConfig;
        sharedConfig.sampleRateHz = deviceSampleRateHz;
        sharedConfig.channels = 1;
        sharedConfig.latency.inputLatencyFrames = inputLatencyFrames;
        sharedConfig.latency.outputLatencyFrames = outputLatencyFrames;
        std::shared_ptr<engine::CapturedCountIn> preparedCountIn;
        if (context_.recordCountInEnabled)
        {
            preparedCountIn = prepareRecordingCountIn();
            if (preparedCountIn == nullptr) return false;
            sharedConfig.window.punchStartFrame = preparedCountIn->openingFrame();
        }
        // One Control producer owns this queue. Audio only frees slots, so after this
        // preflight the final Play push cannot fail: no transport push intervenes.
        if (! playback_->canQueuePlay()) return false;
        // N8: a persisted punch region additionally bounds the capture window. Punch-in never
        // lets recording start before count-in finishes (the LATER of the two wins); punch-out
        // closes the window exactly like a punch-out button would. Disabled leaves
        // punchEndFrame at RecordingWindow's own default (effectively unbounded), reproducing
        // today's count-in-only behaviour bit-identically.
        if (project_.punchRegion.enabled)
        {
            sharedConfig.window.punchStartFrame = std::max (sharedConfig.window.punchStartFrame,
                                                             project_.punchRegion.startFrame);
            sharedConfig.window.punchEndFrame = project_.punchRegion.endFrame;
        }
        // E32: with the transport loop ON, the capture window loops too — each cycle becomes
        // its own take (H5 primitive), capped so a forgotten session can't grow unbounded.
        if (context_.loopEnabled && playback_ != nullptr)
        {
            const std::int64_t loopStart = playbackLoopStartFrame();
            const std::int64_t loopEnd = playbackLoopEndFrame();
            if (loopStart >= 0 && loopEnd > loopStart)
            {
                sharedConfig.window.loopEnabled = true;
                sharedConfig.window.loopStartFrame = loopStart;
                sharedConfig.window.loopEndFrame = loopEnd;
                sharedConfig.window.maxLoopTakes = static_cast<std::uint32_t> (kMaxLoopRecordingTakes);
            }
        }

        for (std::size_t index = 0; index < armedTrackInputs_.size(); ++index)
        {
            const UiRecordingTrackInputSelection& armed = armedTrackInputs_[index];
            CaptureSlot& slot = captureSlots_[index];
            slot.config = sharedConfig;
            slot.config.channels = armed.stereoPair ? 2 : 1;
            if (! slot.config.isValid())
                return false;

            slot.baseChannel = armed.inputChannel;
            slot.trackId = armed.trackId;
            slot.inputChannel = armed.inputChannel;
            slot.channels = static_cast<std::uint16_t> (slot.config.channels);
            slot.deviceFrameCursor = -1;
            slot.timelineStartFrame = -1;
            slot.interleaved.clear();
            slot.loopTakes.clear();
            // A previous session may have left chunks the shell never drained; the FIFO is the
            // audio thread's writer, so it is emptied HERE, before the slot goes live.
            engine::RecordingChunk stale;
            while (slot.fifo.pop (stale))
            {
            }
        }

        capturedMidi_.clear();
        if (preparedCountIn != nullptr)
        {
            if (! beginRecordingCountIn (std::move (preparedCountIn), false, armedTrackInputs_.size()))
            {
                captureActive_.store (false, std::memory_order_release);
                return false;
            }
        }
        else
        {
            captureSlotCount_.store (armedTrackInputs_.size(), std::memory_order_release);
            captureActive_.store (true, std::memory_order_release);
            if (! postPlayStartingListen())
            {
                captureActive_.store (false, std::memory_order_release);
                return false;
            }
            context_.isRecording = true;
            context_.isPlaying = true;
        }
        ++context_.recordingCommandCount;
        ++context_.commandDispatchCount;
        return true;
    }

    // E34: the session's device-frame cursor as last published by the audio thread — the
    // shell's MIDI callback stamps incoming notes with this.
    [[nodiscard]] std::int64_t captureDeviceFrameApprox() const noexcept
    {
        return captureDeviceFramePublished_.load (std::memory_order_acquire);
    }

    // E34 (control thread): collect a note played during the LIVE capture session. Rejected
    // outside a session; the stop-commit maps device frames through the same recording window
    // as audio (latency-compensated, punch- and loop-aware) so pre-roll notes never land.
    [[nodiscard]] bool captureMidiEventDuringRecording (const UiCapturedMidiEvent& event)
    {
        if (! captureActive_.load (std::memory_order_acquire)
            || event.lengthFrames <= 0
            || event.deviceInputFrame < 0
            || event.normalizedVelocity <= 0.0f || event.normalizedVelocity > 1.0f)
            return false;

        capturedMidi_.push_back (event);
        return true;
    }

    // CONTROL THREAD (shell timer): drain captured chunks out of the RT FIFO into the session
    // buffers. E32: loop cycles arrive with their H5 take ordinal — cycle 0 fills the primary
    // buffer, later cycles fill their own per-cycle buffer for per-cycle take commits.
    void drainRealRecordingCapture()
    {
        // M11: every armed Track's slot drains into its own session buffers.
        const std::size_t slotCount = std::min (captureSlotCount_.load (std::memory_order_acquire),
                                                kMaxArmedRecordingTracks);
        for (std::size_t index = 0; index < slotCount; ++index)
        {
            CaptureSlot& slot = captureSlots_[index];
            engine::RecordingChunk chunk;
            while (slot.fifo.pop (chunk))
            {
                if (chunk.frameCount == 0 || chunk.channels == 0)
                    continue;

                const std::size_t samples = static_cast<std::size_t> (chunk.frameCount)
                                          * static_cast<std::size_t> (chunk.channels);
                if (chunk.takeOrdinal == 0u)
                {
                    if (slot.timelineStartFrame < 0)
                        slot.timelineStartFrame = chunk.timelineStartFrame;
                    slot.interleaved.insert (slot.interleaved.end(),
                                             chunk.samples.begin(),
                                             chunk.samples.begin() + static_cast<std::ptrdiff_t> (samples));
                    continue;
                }

                const std::size_t cycle = static_cast<std::size_t> (chunk.takeOrdinal) - 1u;
                if (cycle >= kMaxLoopRecordingTakes)
                    continue;
                if (slot.loopTakes.size() <= cycle)
                    slot.loopTakes.resize (cycle + 1u);
                CaptureLoopTake& take = slot.loopTakes[cycle];
                if (take.startFrame < 0)
                    take.startFrame = chunk.timelineStartFrame;
                take.samples.insert (take.samples.end(),
                                     chunk.samples.begin(),
                                     chunk.samples.begin() + static_cast<std::ptrdiff_t> (samples));
            }
        }
    }

    [[nodiscard]] bool realRecordingCaptureActive() const noexcept
    {
        return captureActive_.load (std::memory_order_acquire);
    }

    // CONTROL THREAD: end the capture session and commit the recorded audio as a real Asset + Take +
    // Clip at the latency-compensated Project frame, through the same shared commit service as the
    // packaged hardware checker. Honest failure when nothing was captured — silent/unrouted input is
    // never masked with a synthetic take.
    [[nodiscard]] UiAppRecordResult stopRealRecordingCaptureAndCommit()
    {
        UiAppRecordResult result;
        result.actionState = registry_.stateFor (UiActionId::TransportRecord, context_);

        if (! captureActive_.load (std::memory_order_acquire))
        {
            result.status = UiAppRecordStatus::PreconditionsNotMet;
            return result;
        }

        captureActive_.store (false, std::memory_order_release);
        detachRecordingCountIn();
        if (playback_ != nullptr)
        {
            (void) playback_->stop();
            drainTransport (*playback_);
        }
        drainRealRecordingCapture();
        context_.recordCountInActive = false;
        deterministicRecordCountInPending_ = false;
        context_.isRecording = false;
        context_.isPlaying = false;
        applyMetronomeToPlayback();
        ++context_.recordingCommandCount;
        ++context_.commandDispatchCount;

        // E32: the session may hold several takes — the primary buffer (cycle 0) plus one per
        // completed loop cycle, each committed as its OWN take, placed identically.
        // M11: and one such stack PER ARMED TRACK, each committed to its own Track with its own
        // per-Track take ordinals and its own picked channel's samples.
        struct PendingCaptureTake
        {
            std::int64_t startFrame = -1;
            const std::vector<float>* samples = nullptr;
            // M12: the H5 take ordinal this buffer came from — 0 for the first cycle, N for
            // loop cycle N. Captured MIDI is placed against the SAME ordinal.
            std::uint32_t captureOrdinal = 0;
        };
        struct PendingSlotTakes
        {
            std::size_t slotIndex = 0;
            std::vector<PendingCaptureTake> takes;
        };
        const std::size_t slotCount = std::min (captureSlotCount_.load (std::memory_order_acquire),
                                                kMaxArmedRecordingTracks);
        std::vector<PendingSlotTakes> pendingSlots;
        for (std::size_t index = 0; index < slotCount; ++index)
        {
            const CaptureSlot& slot = captureSlots_[index];
            const std::uint16_t slotChannels = slot.channels > 0 ? slot.channels : 1;
            PendingSlotTakes pending;
            pending.slotIndex = index;
            if (slot.interleaved.size() / slotChannels > 0 && slot.timelineStartFrame >= 0)
                pending.takes.push_back ({ slot.timelineStartFrame, &slot.interleaved, 0u });
            for (std::size_t cycle = 0; cycle < slot.loopTakes.size(); ++cycle)
            {
                const CaptureLoopTake& loopTake = slot.loopTakes[cycle];
                if (loopTake.startFrame >= 0 && loopTake.samples.size() / slotChannels > 0)
                    pending.takes.push_back ({ loopTake.startFrame,
                                              &loopTake.samples,
                                              static_cast<std::uint32_t> (cycle + 1u) });
            }
            if (! pending.takes.empty())
                pendingSlots.push_back (std::move (pending));
        }
        if (pendingSlots.empty())
        {
            result.status = UiAppRecordStatus::PreconditionsNotMet;
            return result;
        }

        engine::Project working = project_;
        std::vector<UiDecodedAsset> nextDecoded = decodedAssets_;
        std::vector<engine::EntityId> committedClipIds;
        std::vector<UiRecordedAudioTake> committedTakes;
        UiRecordedAudioTake primaryTake;
        engine::EntityId primaryClipId;
        for (const PendingSlotTakes& pendingSlot : pendingSlots)
        {
            const CaptureSlot& slot = captureSlots_[pendingSlot.slotIndex];
            const std::uint16_t channels = slot.channels > 0 ? slot.channels : 1;
            // Per-TRACK ordinals: each armed Track continues its own take numbering.
            const std::uint32_t baseOrdinal = nextRecordingTakeOrdinal (slot.trackId);
            app::RecordedTakeCommitResult commit;
            bool anyCommitted = false;   // ADR-0059: a slot whose takes were all refused records nothing
            for (std::size_t pending = 0; pending < pendingSlot.takes.size(); ++pending)
            {
                const std::uint64_t takeFrames = pendingSlot.takes[pending].samples->size() / channels;
                if (! UiDecodedAsset::allFinite (std::span<const float> (*pendingSlot.takes[pending].samples)))
                {
                    reportStatus ("Recording: a take with non-finite samples was not kept", true);   // ADR-0059
                    continue;
                }
                app::RecordedAudioTakeRequest request;
                request.sampleRate = engine::SampleRate { slot.config.sampleRateHz };
                request.frames = takeFrames;
                request.channels = channels;
                request.interleavedSamples = std::span<const float> (
                    pendingSlot.takes[pending].samples->data(),
                    static_cast<std::size_t> (takeFrames) * channels);
                request.targetTrackId = slot.trackId;
                request.timelineStart = static_cast<engine::Tick> (pendingSlot.takes[pending].startFrame);
                request.deviceStableId = recordingDevice_.stableDeviceId;
                request.inputChannel = slot.inputChannel;
                request.takeOrdinal = baseOrdinal + static_cast<std::uint32_t> (pending);
                request.monitoringPolicy =
                    engineMonitoringPolicyForUi (context_.selectedRecordingMonitoringPolicy);

                // E34: the take's commit also places the MIDI captured during the session
                // (mapped through the same recording window as the audio). M11: MIDI rides the
                // PRIMARY armed Track — the one the MIDI input is stamped against. M12: EVERY
                // cycle's take places its own cycle's notes, so a loop capture keeps the MIDI
                // it played after the first pass.
                const std::uint32_t cycleOrdinal = pendingSlot.takes[pending].captureOrdinal;
                const bool placesCapturedMidi = pendingSlot.slotIndex == 0
                                             && ! capturedMidi_.empty();
                UiRecordedMidiTake placedMidiTake;
                if (placesCapturedMidi)
                    commit = app::commitRecordedAudioTake (
                        bundleDb_,
                        working,
                        request,
                        [this] (std::uint8_t seedByte, const engine::Project& project)
                        { return allocateSessionEntityId (seedByte, project); },
                        [this] (engine::Project& project) -> engine::Track&
                        { return ensureDefaultAudioTrack (project); },
                        [this, &placedMidiTake, cycleOrdinal] (engine::Project& nextProject)
                        { placedMidiTake = appendCapturedMidiTake (nextProject, cycleOrdinal); });
                else
                    commit = app::commitRecordedAudioTake (
                        bundleDb_,
                        working,
                        request,
                        [this] (std::uint8_t seedByte, const engine::Project& project)
                        { return allocateSessionEntityId (seedByte, project); },
                        [this] (engine::Project& project) -> engine::Track&
                        { return ensureDefaultAudioTrack (project); });
                if (placedMidiTake.midiClipId.isValid())
                    lastRecordedMidiTake_ = placedMidiTake;

                result.importResult.bundleResult = commit.bundleResult;
                if (! commit.ok())
                {
                    result.status = UiAppRecordStatus::AssetImportFailed;
                    return result;
                }

                working = std::move (commit.project);
                // ADR-0059: the capture slot keeps its own storage, so the take's samples are copied once — that copy is
                // the take's one buffer, never copied again.
                std::vector<float> takeSamples (pendingSlot.takes[pending].samples->begin(), pendingSlot.takes[pending].samples->end());
                takeSamples.resize (static_cast<std::size_t> (commit.importedAsset.frames) * commit.importedAsset.channels);
                upsertDecodedAsset (nextDecoded, UiDecodedAsset::fromInterleaved (commit.importedAsset.id, commit.importedAsset.sampleRate,
                                                                                  commit.importedAsset.channels, std::move (takeSamples)));
                anyCommitted = true;
            }
            if (! anyCommitted)
                continue;

            const UiRecordedAudioTake slotTake {
                commit.importedAsset.id,
                commit.clipId,
                commit.trackId,
                commit.takeId,
                commit.timelineStart,
                commit.importedAsset.frames,
                commit.importedAsset.channels
            };
            committedTakes.push_back (slotTake);
            committedClipIds.push_back (commit.clipId);
            if (pendingSlot.slotIndex == 0 || ! primaryClipId.isValid())
            {
                primaryTake = slotTake;
                primaryClipId = commit.clipId;
            }
        }

        std::vector<engine::DecodedAssetAudio> decodedViews = makeDecodedViews (nextDecoded);
        std::optional<engine::Project> engineStorage;   // ADR-0055: cross-rate windows in view frames
        engine::PlaybackEngine::Result built = engine::PlaybackEngine::create (
            engineProjectFor (working, engineStorage),
            std::span<const engine::DecodedAssetAudio> (decodedViews.data(), decodedViews.size()),
            playbackBuildOptions());

        if (! built.ok())
        {
            result.status = UiAppRecordStatus::PlaybackBuildFailed;
            return result;
        }

        (void) built.engine->stop();
        drainTransport (*built.engine);

        project_ = std::move (working);
        decodedAssets_ = std::move (nextDecoded);
        decodedAssetViews_ = makeDecodedViews (decodedAssets_);
        replacePlayback (std::move (built.engine));
        ++editSerial_;   // a committed recording is an edit since the last explicit Save (B37)
        // M11: the session's newest Clip on EVERY armed Track is selected (with one armed Track
        // that is exactly the single clip the single-arm path always selected).
        selectedTimelineClipIds_ = committedClipIds;
        selectedTimelineClipId_ = primaryClipId;
        context_.timelineClipSelected = true;
        // R8: a committed recording clears the undo history FOR REAL (the old flag-only
        // lines were dead — recomputed from the stack) so a later undo can never silently
        // revert a pre-record edit; it refuses honestly instead.
        undo_ = engine::ProjectUndoStack {};
        syncProjectEditContext();
        resetContextForFreshPlayback();

        lastRecordedAudioTake_ = primaryTake;
        lastRecordedAudioTakes_ = std::move (committedTakes);
        result.take = lastRecordedAudioTake_;
        enqueueWaveformBuildsForDecodedAssets();
        result.status = UiAppRecordStatus::Ok;
        return result;
    }
    // M13: the compensation the LatencyCompensated monitor path currently carries, in samples —
    // the armed Track strip's own reported latency. 0 when no compensated path is live.
    [[nodiscard]] std::int64_t monitorCompensatedLatencySamples() const noexcept
    {
        const MonitorChain* const chain = audioMonitorChain_.load (std::memory_order_acquire);
        return chain != nullptr ? chain->latencySamples : 0;
    }

    // E30: the armed input's latest UI meter reading (0 when unarmed) — UI meter fuel.
    // ADR-0067 §5: the one reader is readArmedInputPeaks(), run once per UI tick; this returns the
    // cached value so the sources are never read in two places.
    [[nodiscard]] float inputMeterPeak() const noexcept
    {
        return cachedArmedInputPeaks_[0];
    }
    [[nodiscard]] const UiRecordingDeviceSelection& recordingDeviceSelection() const noexcept { return recordingDevice_; }
    // The PRIMARY armed input (the first armed Track). With one armed Track this is the whole
    // arm set, so every single-arm caller keeps its exact meaning.
    [[nodiscard]] const UiRecordingTrackInputSelection& recordingTrackInputSelection() const noexcept
    {
        return primaryArmedInput();
    }

    // M11: the whole arm SET, in arm order.
    [[nodiscard]] const std::vector<UiRecordingTrackInputSelection>& armedRecordingTrackInputs() const noexcept
    {
        return armedTrackInputs_;
    }

    [[nodiscard]] bool isRecordingTrackIndexArmed (std::size_t trackIndex) const noexcept
    {
        for (const UiRecordingTrackInputSelection& armed : armedTrackInputs_)
            if (armed.armed && armed.trackIndex == trackIndex)
                return true;

        return false;
    }

    // M11 (control thread): pick the input for ONE armed Track. Same guards as the primary
    // pick — refused while a capture session is live, refused off the armed set, refused past
    // the adopted device's real input count.
    [[nodiscard]] bool setRecordingInputChannelForTrack (std::size_t trackIndex,
                                                        std::uint16_t baseChannel,
                                                        bool stereoPair)
    {
        if (captureActive_.load (std::memory_order_acquire))
            return false;

        const std::uint16_t width = stereoPair ? 2u : 1u;
        if (! recordingDevice_.selected
            || static_cast<std::uint32_t> (baseChannel) + width > recordingDevice_.inputChannels)
            return false;

        UiRecordingTrackInputSelection* target = nullptr;
        for (UiRecordingTrackInputSelection& armed : armedTrackInputs_)
            if (armed.armed && armed.trackIndex == trackIndex)
                target = &armed;
        if (target == nullptr)
            return false;

        target->inputChannel = baseChannel;
        target->stereoPair = stereoPair;
        if (target == &armedTrackInputs_.front())
        {
            pickedInputChannel_ = baseChannel;
            pickedInputStereoPair_ = stereoPair;
        }
        ++context_.commandDispatchCount;
        syncRecordingContext();
        return true;
    }

    // M11: the live input meter reading for ONE armed Track (0 when that Track is not armed).
    // ADR-0067 §5: hands out the cached reading the UI tick's meter step wrote.
    [[nodiscard]] float inputMeterPeakForTrackIndex (std::size_t trackIndex) const noexcept
    {
        for (std::size_t i = 0; i < armedTrackInputs_.size() && i < kMaxArmedRecordingTracks; ++i)
            if (armedTrackInputs_[i].armed && armedTrackInputs_[i].trackIndex == trackIndex)
                return cachedArmedInputPeaks_[i];

        return 0.0f;
    }

    // ADR-0067 §5: the UI tick's meter step — reads every armed input's PeakSinceRead source
    // ONCE per tick and caches the readings for the control-thread accessors above. EVERY slot
    // is drained each tick (not just armed ones) so a slot that was armed, published blocks and
    // then un-armed does not carry its last running max forward into its NEXT arm. Unarmed slots
    // then report 0 to the control-thread accessors regardless of what their source last held.
    void readArmedInputPeaks() noexcept
    {
        const std::size_t armedCount = std::min (armedPickCount_.load (std::memory_order_acquire),
                                                 kMaxArmedRecordingTracks);
        for (std::size_t i = 0; i < kMaxArmedRecordingTracks; ++i)
        {
            const float peak = armedInputPeaks_[i].read().peak;   // drains every slot
            cachedArmedInputPeaks_[i] = i < armedCount ? peak : 0.0f;
        }
    }

    // M11: the last committed take for EACH armed Track of the finished session, in arm order.
    [[nodiscard]] const std::vector<UiRecordedAudioTake>& lastRecordedAudioTakes() const noexcept
    {
        return lastRecordedAudioTakes_;
    }

    // E33: the SELECTED clip's take stack — takes on its track sharing its timeline start.
    // "Audible" is honest data, not a flag: that take's clip currently has gain > 0.
    [[nodiscard]] std::vector<UiClipTakeView> takesForSelectedClipWindow() const
    {
        std::vector<UiClipTakeView> views;
        if (! context_.timelineClipSelected)
            return views;

        const engine::Clip* selected = nullptr;
        for (const engine::Clip& clip : project_.clips)
            if (clip.id == selectedTimelineClipId_)
                selected = &clip;
        if (selected == nullptr)
            return views;

        for (const engine::RecordingTake& take : project_.recordingTakes)
        {
            if (take.trackId != selected->trackId || take.timelineStart != selected->timelineStart)
                continue;

            const engine::Clip* takeClip = nullptr;
            for (const engine::Clip& clip : project_.clips)
                if (clip.id == take.clipId)
                    takeClip = &clip;
            views.push_back ({ take.id, take.clipId, take.takeOrdinal,
                               takeClip != nullptr && takeClip->gain > 0.0f });
        }
        return views;
    }

    // E33: switch the audible take — ONE undo group setting the chosen take's clip gain to
    // 1.0 and every other same-window take's clip to 0.0 (takes are hard-linked to their
    // clips, so audibility is a gain law, never clip removal).
    [[nodiscard]] bool switchAudibleTakeForSelectedClip (engine::EntityId takeId)
    {
        const std::vector<UiClipTakeView> takes = takesForSelectedClipWindow();
        bool found = false;
        for (const UiClipTakeView& view : takes)
            found = found || view.takeId == takeId;
        if (! found)
            return false;

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return false;
        for (const UiClipTakeView& view : takes)
        {
            const float gain = view.takeId == takeId ? 1.0f : 0.0f;
            if (! nextUndo.apply (nextProject,
                                  engine::ProjectEditCommand::setClipGain (view.clipId, gain)).applied())
                return false;
        }
        if (! nextUndo.endTransactionGroup())
            return false;

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return false;

        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return true;
    }

    // E33: delete a take — the RemoveRecordingTake verb scrubs the take, its clip, and its
    // comp segments in one undoable step.
    [[nodiscard]] bool deleteRecordingTake (engine::EntityId takeId)
    {
        const engine::RecordingTake* target = nullptr;
        for (const engine::RecordingTake& take : project_.recordingTakes)
            if (take.id == takeId)
                target = &take;
        if (target == nullptr)
            return false;

        const engine::EntityId removedClipId = target->clipId;
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::removeRecordingTake (takeId)).applied())
            return false;

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return false;

        if (selectedTimelineClipId_ == removedClipId)
            clearTimelineClipSelection();
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return true;
    }
    [[nodiscard]] const UiRecordedAudioTake& lastRecordedAudioTake() const noexcept { return lastRecordedAudioTake_; }
    [[nodiscard]] const UiRecordedMidiTake& lastRecordedMidiTake() const noexcept { return lastRecordedMidiTake_; }
    [[nodiscard]] const UiRecordingCompSelection& recordingCompSelection() const noexcept { return recordingCompSelection_; }
    [[nodiscard]] const UiAutosaveRecoveryPrompt& autosaveRecoveryPrompt() const noexcept { return autosaveRecovery_; }
    [[nodiscard]] const WaveformPeakService& waveformService() const noexcept { return waveformService_; }
    [[nodiscard]] const engine::AutomationLaneData* firstTrackFaderAutomationLane() const noexcept
    {
        return firstTrackFaderAutomationLane (project_);
    }

    [[nodiscard]] const engine::AutomationLaneData* firstTrackFirstSendAutomationLane() const noexcept
    {
        return firstTrackFirstSendAutomationLane (project_);
    }

    [[nodiscard]] static engine::Project makeDefaultSessionProject()
    {
        engine::Project project;
        project.id = allocateDefaultProjectId();
        project.sampleRate = engine::SampleRate { 48000.0 };
        project.tempoMap.push_back ({ 0, 120.0, engine::TempoCurve::Jump });
        project.meterMap.push_back ({ 0, 4, 4 });
        project.tracks.push_back (makeDefaultAudioTrack());
        return project;
    }

    [[nodiscard]] persistence::BundleResult createProjectBundle (const std::filesystem::path& bundlePath)
    {
        return createProjectBundle (bundlePath, makeDefaultSessionProject());
    }

    // Whether attaching a bundle names it the last project (and the top of Open Recent). Keep: the untitled session a
    // failed launch open falls back to (ADR-0062) leaves the record naming the project that failed, so the next launch
    // tries that project again rather than an empty session; a Save, New or Open names a project as usual.
    enum class LastProjectRecord { Write, Keep };

    [[nodiscard]] persistence::BundleResult createProjectBundle (
        const std::filesystem::path& bundlePath,
        engine::Project project,
        const std::function<void (const char*)>& recordStartupStage = {},
        LastProjectRecord lastProjectRecord = LastProjectRecord::Write)
    {
        persistence::ProjectBundleDb opened;
        persistence::BundleResult result = persistence::ProjectBundleDb::openOrCreateBundle (bundlePath, opened);
        if (recordStartupStage)
            recordStartupStage ("create-project-database");
        if (! result.ok())
            return result;

        result = opened.writeProjectSnapshot (project);
        if (recordStartupStage)
            recordStartupStage ("write-initial-snapshot");
        if (! result.ok())
            return result;

        attachProjectBundle (std::move (opened), bundlePath, std::move (project), lastProjectRecord);
        if (recordStartupStage)
            recordStartupStage ("attach-initial-project");
        ++context_.commandDispatchCount;
        return result;
    }

    [[nodiscard]] persistence::BundleResult openProjectBundle (const std::filesystem::path& bundlePath)
    {
        UiPreparedProjectBundle prepared;
        const auto result = UiPreparedProjectBundle::open (bundlePath, prepared);
        if (! result.ok())
            return result.bundleResult;
        return openPreparedProjectBundle (std::move (prepared));
    }

    [[nodiscard]] persistence::BundleResult openPreparedProjectBundle (UiPreparedProjectBundle prepared)
    {
        if (! prepared.db_.isOpen())
            return { persistence::BundleStatus::FilesystemError, SQLITE_OK, 0, "no validated project bundle" };
        const auto bundlePath = prepared.db_.bundlePath();
        attachProjectBundle (std::move (prepared.db_), bundlePath, std::move (prepared.project_));
        ++context_.commandDispatchCount;
        detectAutosaveRecoveryPrompt();
        return persistence::detail::ok();
    }

    // Last-project record (usable-DAW P1): a one-line UTF-8 file in the shell-supplied session-state
    // directory remembering the most recently opened/created bundle. The native shell reopens it at
    // launch so a crash-then-relaunch reaches the autosave recovery prompt without manual navigation.
    // The injected-choices harness never sets a directory, so tests stay deterministic by default.
    // G2.1 cp2: an editor that takes focus also takes the Editor dock (ADR-0046: one tabbed
    // editor at a time, never a modal view) — every model path that used to switch the panel
    // goes through these two, so a focused editor is always a shown editor.
    void showPianoRollTab()
    {
        context_.activePanel = UiPanel::PianoRoll;
        context_.mixerDockVisible = true;
        context_.editorDockTab = UiEditorDockTab::PianoRoll;
    }

    void showMixerTab()
    {
        context_.activePanel = UiPanel::Mixer;
        context_.mixerDockVisible = true;
        context_.editorDockTab = UiEditorDockTab::Mixer;
    }

    // G2.1: the Arrange window's splitter sizes persist PER PROJECT as a sidecar record beside
    // the bundle (the plan said "schema bump"; goldens are a loop hard-stop — STATUS D48). One
    // `key<TAB>value` per line; the shell owns the keys and the clamps.
    [[nodiscard]] std::string readViewStateRecord() const
    {
        if (bundlePath_.empty())
            return {};
        std::ifstream in (bundlePath_ / kViewStateRecordFileName);
        if (! in)
            return {};
        std::string text ((std::istreambuf_iterator<char> (in)), std::istreambuf_iterator<char>());
        return text;
    }

    void writeViewStateRecord (const std::string& text) const
    {
        if (bundlePath_.empty())
            return;
        (void) writeFileAtomically (bundlePath_ / kViewStateRecordFileName, text);   // ADR-0061: never torn
    }

    // Written whole to a temporary sibling, then renamed into place: a crash never leaves half a file (ADR-0061).
    static bool writeFileAtomically (const std::filesystem::path& target, const std::string& text)
    {
        std::filesystem::path temporary = target;
        temporary += ".tmp";
        bool written = false;
        {
            std::ofstream output (temporary, std::ios::binary | std::ios::trunc);
            if (output.good())
            {
                output.write (text.data(), static_cast<std::streamsize> (text.size()));
                written = output.good();
            }
        }
        std::error_code renamed;
        if (written)
            std::filesystem::rename (temporary, target, renamed);
        if (! written || renamed)
        {
            std::error_code removed;
            std::filesystem::remove (temporary, removed);   // never leave the temporary behind
            return false;
        }
        return true;
    }

    // ADR-0061: setting a new folder reads its preferences (once: the native shell can set the same folder twice at
    // launch). No folder = preferences in memory only, the defaults.
    void setSessionStateDirectory (const std::filesystem::path& directory)
    {
        if (directory == sessionStateDirectory_ && preferencesState_ != UiPreferencesState::NotRead)
            return;
        sessionStateDirectory_ = directory;
        loadPreferences();
    }

    // ---- ADR-0061: the user's preferences (prefs.json in the session-state folder) ----
    [[nodiscard]] UiPreferencesState preferencesState() const noexcept { return preferencesState_; }
    [[nodiscard]] const UiViewPreferences& viewPreferences() const noexcept { return preferences_.view; }
    [[nodiscard]] const UiAudioPreferences& audioPreferences() const noexcept { return preferences_.audio; }

    // cp3: the device the user chose (the shell's one write site: a successful choice in the chooser path, never the
    // launch restore or a fallback).
    void rememberAudioDevice (bool output, const std::string& name)
    {
        if (sessionStateDirectory_.empty())
            return;
        std::string& remembered = output ? preferences_.audio.outputDevice : preferences_.audio.inputDevice;
        if (remembered == name)
            return;
        remembered = name;
        savePreferences();
    }

    // cp2: the settings that follow the user, applied when preferences are read and on every attach (which resets
    // the context). No folder: factory values, as before.
    void applyContextPreferences()
    {
        context_.anyTipDismissed = ! preferences_.tips.dismissed.empty();   // ADR-0073 §4 (with or without a folder)
        if (sessionStateDirectory_.empty())
            return;
        const UiViewPreferences& view = preferences_.view;
        context_.inspectorVisible = view.inspectorVisible;
        context_.inspectorTrackTabActive = view.inspectorTrackTab;
        context_.mixerDockVisible = view.dockVisible;
        context_.editorDockTab = view.dockTab;
        const UiEditingPreferences& editing = preferences_.editing;
        snapUnit_ = ! editing.snapEnabled          ? UiSnapUnit::Off
                  : editing.snapGridTicks == 2048 ? UiSnapUnit::Bar
                  : editing.snapGridTicks == 128  ? UiSnapUnit::Sixteenth
                                                  : UiSnapUnit::Beat;
        refreshSnapGrid();
        context_.snapMode = editing.snapMode;
        context_.metronomeEnabled = editing.metronome;
        applyMetronomeToPlayback();
        const UiExportPreferences& exportChoices = preferences_.exportChoices;
        exportBitDepth_ = exportChoices.bitDepth == "int24" ? UiExportBitDepth::Int24
                        : exportChoices.bitDepth == "int16" ? UiExportBitDepth::Int16
                                                            : UiExportBitDepth::Float32;
        exportDither_ = exportChoices.dither;
        exportNormalize_ = exportChoices.normalize;
    }

    // cp2: after any change (the shell calls this from its refresh), what the user now has is written when it differs
    // from what the file holds. The sizes come through setViewSizePreferences (a splitter released).
    void notePreferenceChanges()
    {
        if (sessionStateDirectory_.empty())
            return;
        UiViewPreferences view = preferences_.view;
        view.inspectorVisible = context_.inspectorVisible;
        view.inspectorTrackTab = context_.inspectorTrackTabActive;
        view.dockVisible = context_.mixWindowShown ? context_.mixWindowPriorDockVisible : context_.mixerDockVisible;
        view.dockTab = context_.mixWindowShown ? context_.mixWindowPriorDockTab : context_.editorDockTab;   // step 10
        UiEditingPreferences editing = preferences_.editing;
        editing.snapEnabled = snapUnit_ != UiSnapUnit::Off;
        if (snapUnit_ != UiSnapUnit::Off)   // an Off snap keeps the grid it returns to
            editing.snapGridTicks = snapUnit_ == UiSnapUnit::Bar ? 2048 : snapUnit_ == UiSnapUnit::Sixteenth ? 128 : 512;
        editing.snapMode = context_.snapMode;
        editing.metronome = context_.metronomeEnabled;
        UiExportPreferences exportChoices;
        exportChoices.bitDepth = exportBitDepth_ == UiExportBitDepth::Int24 ? "int24"
                               : exportBitDepth_ == UiExportBitDepth::Int16 ? "int16"
                                                                            : "float32";
        exportChoices.dither = exportDither_;
        exportChoices.normalize = exportNormalize_;
        if (view == preferences_.view && editing == preferences_.editing && exportChoices == preferences_.exportChoices)
            return;
        preferences_.view = view;
        preferences_.editing = editing;
        preferences_.exportChoices = exportChoices;
        savePreferences();
    }

    // cp2: the last arrangement (the shell calls this where it writes the project's view-state record).
    void setViewSizePreferences (int railWidth, int inspectorWidth, int dockHeight, bool narrowStrips)
    {
        if (sessionStateDirectory_.empty())
            return;
        UiViewPreferences view = preferences_.view;
        view.railWidth = railWidth;
        view.inspectorWidth = inspectorWidth;
        view.dockHeight = dockHeight;
        view.narrowStrips = narrowStrips;
        if (view == preferences_.view)
            return;
        preferences_.view = view;
        savePreferences();
    }
    // The layout pass, step 9: the main window's place and size (prefs.json's view.windowState), written at once.
    [[nodiscard]] const std::string& windowStatePreference() const noexcept { return preferences_.view.windowState; }
    void setWindowStatePreference (std::string state)
    {
        if (sessionStateDirectory_.empty() || state == preferences_.view.windowState)
            return;
        preferences_.view.windowState = std::move (state);
        savePreferences();
    }
    [[nodiscard]] int rejectedPreferenceKeys() const noexcept { return preferences_.rejectedKeys(); }
    [[nodiscard]] bool migratedKeymapPreferences() const noexcept { return migratedKeymap_; }

    // ---- ADR-0073 §4: the first-run tips the user has dismissed (prefs.json's tips.dismissed) ----
    static constexpr const char* kWelcomeTip = "welcome";
    [[nodiscard]] const std::vector<std::string>& dismissedTips() const noexcept { return preferences_.tips.dismissed; }
    [[nodiscard]] bool tipDismissed (std::string_view tip) const
    {
        const std::vector<std::string>& dismissed = preferences_.tips.dismissed;
        return std::find (dismissed.begin(), dismissed.end(), tip) != dismissed.end();
    }
    // Dismissed for good: written at once.
    void dismissTip (std::string_view tip)
    {
        if (tipDismissed (tip))
            return;
        preferences_.tips.dismissed.emplace_back (tip);
        context_.anyTipDismissed = true;
        savePreferences();
    }
    // Help > Show Tips Again: every dismissed tip comes back (ids this version does not know too).
    void showTipsAgain()
    {
        preferences_.tips.dismissed.clear();
        context_.anyTipDismissed = false;
        savePreferences();
    }
    // The headless harness - and so every gate written before the tip - starts with the welcome tip dismissed, in
    // memory and again after any read of prefs.json, unless a step brings it back.
    void startWithTipsDismissed()
    {
        tipsStartDismissed_ = true;
        applyTipsStartDismissed();
    }

    void loadPreferences()
    {
        preferences_ = UiPreferences {};
        preferencesState_ = UiPreferencesState::NotRead;
        foreignKeymapEntries_.clear();
        migratedKeymap_ = false;
        registry_.keymap() = Keymap {};
        if (sessionStateDirectory_.empty())
        {
            applyTipsStartDismissed();
            return;
        }

        const std::filesystem::path file = sessionStateDirectory_ / UiPreferences::kFileName;
        std::error_code error;
        if (! std::filesystem::exists (file, error))
        {
            preferencesState_ = UiPreferencesState::Missing;
        }
        else
        {
            std::string text;
            {
                std::ifstream input (file, std::ios::binary);
                text.assign ((std::istreambuf_iterator<char> (input)), std::istreambuf_iterator<char>());
            }
            if (preferences_.parse (text))
            {
                preferencesState_ = UiPreferencesState::Loaded;
            }
            else
            {
                preferences_ = UiPreferences {};
                preferencesState_ = UiPreferencesState::Unreadable;
                const std::filesystem::path aside = sessionStateDirectory_ / UiPreferences::kUnreadableFileName;
                std::filesystem::remove (aside, error);
                std::filesystem::rename (file, aside, error);
                reportStatus ("Preferences could not be read - defaults are in use (the old file is kept as prefs.json.unreadable)", true);
            }
        }

        if (preferences_.keymap.has_value())
        {
            applyKeymapBindings (*preferences_.keymap);
        }
        else if (preferencesState_ != UiPreferencesState::Unreadable   // "defaults are in use" stays true
                 && std::filesystem::exists (sessionStateDirectory_ / kKeymapOverridesRecordFileName, error))
        {
            // G1.5's record, imported once and retired (silently; the probe reports it).
            loadKeymapOverrides();
            savePreferences();
            std::filesystem::path migrated = sessionStateDirectory_ / kKeymapOverridesRecordFileName;
            migrated += ".migrated";
            std::filesystem::remove (migrated, error);
            std::filesystem::rename (sessionStateDirectory_ / kKeymapOverridesRecordFileName, migrated, error);
            migratedKeymap_ = true;
        }
        applyTipsStartDismissed();
        applyContextPreferences();
    }

    void applyTipsStartDismissed()
    {
        if (tipsStartDismissed_ && ! tipDismissed (kWelcomeTip))
            preferences_.tips.dismissed.emplace_back (kWelcomeTip);
        context_.anyTipDismissed = ! preferences_.tips.dismissed.empty();
    }

    // The whole file, after every change (a rebind, a restore; later: the view, editing, export and devices).
    void savePreferences()
    {
        if (sessionStateDirectory_.empty())
            return;
        std::vector<std::pair<std::string, std::string>> bindings = foreignKeymapEntries_;
        for (const UiActionDescriptor& descriptor : registry_.actions())
            if (! registry_.keymap().isDefault (descriptor.id))
                bindings.emplace_back (descriptor.stableId, registry_.keymap().chordFor (descriptor.id));
        preferences_.keymap = std::move (bindings);
        std::error_code error;
        std::filesystem::create_directories (sessionStateDirectory_, error);
        const std::filesystem::path file = sessionStateDirectory_ / UiPreferences::kFileName;
        if (! writeFileAtomically (file, preferences_.serialise()))
            reportStatus ("Preferences could not be saved to " + io::utf8Text (file), true);
    }

    // ADR-0061: bindings applied as one set. Every listed action is cleared first, so two actions that swapped chords
    // both bind whatever order they are listed in; a binding that still conflicts goes back to its default (when that
    // is free) and counts as rejected. Bindings of actions this version lacks are kept for the next write.
    void applyKeymapBindings (const std::vector<std::pair<std::string, std::string>>& bindings)
    {
        std::vector<std::pair<const UiActionDescriptor*, std::string>> known;
        for (const auto& [stableId, chord] : bindings)
        {
            if (const UiActionDescriptor* descriptor = descriptorForStableId (stableId))
            {
                registry_.keymap().unbind (descriptor->id);
                known.emplace_back (descriptor, chord);
            }
            else
            {
                foreignKeymapEntries_.emplace_back (stableId, chord);
            }
        }
        for (const auto& [descriptor, chord] : known)
        {
            if (chord.empty() || registry_.keymap().rebind (descriptor->id, chord) == KeymapRebindStatus::Ok)
                continue;
            preferences_.rejectKey();
            if (descriptor->defaultKey != nullptr && *descriptor->defaultKey != '\0')
                (void) registry_.keymap().rebind (descriptor->id, descriptor->defaultKey);
        }
    }

    // ADR-0050: FX presets live under this per-user directory (empty when the session keeps no state).
    [[nodiscard]] const std::filesystem::path& sessionStateDirectory() const noexcept { return sessionStateDirectory_; }

    [[nodiscard]] std::filesystem::path readLastProjectRecord() const
    {
        if (sessionStateDirectory_.empty())
            return {};

        std::ifstream input (sessionStateDirectory_ / kLastProjectRecordFileName);
        if (! input.good())
            return {};

        std::string line;
        std::getline (input, line);
        if (line.empty())
            return {};

        const auto* bytes = reinterpret_cast<const char8_t*> (line.data());
        std::filesystem::path recorded { std::u8string (bytes, bytes + line.size()) };
        std::error_code existsError;
        return std::filesystem::exists (recorded, existsError) ? recorded : std::filesystem::path {};
    }

    static constexpr std::size_t kRecentProjectsLimit = 5;

    // Open Recent MRU (B39): up to five bundle paths, most recent first, one UTF-8 line each in
    // recent-projects.txt beside the last-project record (whose format stays untouched).
    [[nodiscard]] std::vector<std::filesystem::path> recentProjectBundles() const
    {
        std::vector<std::filesystem::path> recents;
        if (sessionStateDirectory_.empty())
            return recents;

        std::ifstream input (sessionStateDirectory_ / kRecentProjectsRecordFileName);
        std::string line;
        while (recents.size() < kRecentProjectsLimit && std::getline (input, line))
        {
            if (line.empty())
                continue;

            const auto* bytes = reinterpret_cast<const char8_t*> (line.data());
            recents.emplace_back (std::u8string (bytes, bytes + line.size()));
        }

        return recents;
    }

    // G1.5: keymap overrides were a line record beside the last-project record, one line per action whose chord
    // differed from its default: `stableId<TAB>chord` (`-` = unbound). ADR-0061 retired it: prefs.json's `keymap`
    // holds them, and an old record is imported once.
    static constexpr const char* kKeymapOverridesRecordFileName = "keymap-overrides.txt";
    static constexpr const char* kViewStateRecordFileName = "view-state.txt";   // G2.1: beside the bundle

    // The retired record's lines (`-` = unbound), applied as one set like prefs.json's (ADR-0061's import).
    void loadKeymapOverrides()
    {
        if (sessionStateDirectory_.empty())
            return;
        std::vector<std::pair<std::string, std::string>> bindings;
        for (const std::string& line : readSessionRecordLines (kKeymapOverridesRecordFileName))
        {
            const std::size_t tab = line.find ('\t');
            if (tab == std::string::npos)
                continue;
            const std::string chord = line.substr (tab + 1);
            bindings.emplace_back (line.substr (0, tab), chord == "-" ? std::string {} : chord);
        }
        applyKeymapBindings (bindings);
    }

    [[nodiscard]] KeymapRebindStatus rebindChord (UiActionId id, std::string_view chord)
    {
        const KeymapRebindStatus status = registry_.keymap().rebind (id, chord);
        if (status == KeymapRebindStatus::DuplicateChord)
        {
            const UiActionId owner = registry_.keymap().conflictingAction (id, chord);
            const UiActionDescriptor* ownerDescriptor = owner != UiActionId::Count ? registry_.descriptor (owner) : nullptr;
            reportStatus (std::string (chord) + " is already " + (ownerDescriptor != nullptr ? ownerDescriptor->label : "bound")
                          + " (" + (ownerDescriptor != nullptr ? focusContextName (defaultFocusContext (owner)) : "") + ")", true);
        }
        else if (status == KeymapRebindStatus::Ok)
        {
            savePreferences();
            ++context_.commandDispatchCount;
        }
        return status;
    }

    void unbindChord (UiActionId id)
    {
        registry_.keymap().unbind (id);
        savePreferences();
        ++context_.commandDispatchCount;
    }

    void restoreDefaultKeymap()
    {
        registry_.keymap() = Keymap {};
        savePreferences();
        ++context_.commandDispatchCount;
    }

    // R4: one shared status line — failure results stop being silently discarded. Failures
    // report here (success stays quiet); the shell paints it and its UI timer decays it.
    static constexpr int kStatusLineDecayTicks = 150;   // ~5 s at the shell's 33 ms tick
    void reportStatus (std::string message, bool isError)
    {
        statusLineParts_ = { message };
        statusLineText_ = std::move (message);
        statusLineIsError_ = isError;
        statusLineTicksRemaining_ = kStatusLineDecayTicks;
    }
    // ADR-0076: a message joined from separate facts ("; " between them) keeps its parts, so the status line can shorten
    // it without mixing one fact's words with another's. A single message's own "; " is never a join.
    void reportStatusParts (std::vector<std::string> parts, bool isError)
    {
        std::string joined;
        for (std::size_t i = 0; i < parts.size(); ++i)
            joined += (i == 0 ? std::string() : std::string ("; ")) + parts[i];
        reportStatus (std::move (joined), isError);
        statusLineParts_ = std::move (parts);
    }
    [[nodiscard]] const std::vector<std::string>& statusLineParts() const noexcept { return statusLineParts_; }
    void serviceStatusLineDecay() noexcept
    {
        if ((pendingStretch_ && statusLineText_.starts_with ("Preparing stretch"))
            || (pendingAudioImport_ && statusLineText_.starts_with ("Preparing audio")))
            return;
        if (statusLineTicksRemaining_ > 0 && --statusLineTicksRemaining_ == 0)
        {
            statusLineText_.clear();
            statusLineParts_.clear();
            statusLineIsError_ = false;
        }
    }
    [[nodiscard]] const std::string& statusLineText() const noexcept { return statusLineText_; }
    [[nodiscard]] bool statusLineIsError() const noexcept { return statusLineIsError_; }
    // UI pass unit 26: an undo or redo takes down a success message - it told of an edit the step may have reversed
    // ("Routed to new Bus 2" after Bus 2's undo). The step itself stays quiet, as success does; an error stays up to decay.
    void retireSuccessStatus() noexcept
    {
        if (statusLineIsError_)
            return;
        statusLineText_.clear();
        statusLineParts_.clear();
        statusLineTicksRemaining_ = 0;
    }

    [[nodiscard]] persistence::BundleResult saveProjectBundle()
    {
        if (! bundleDb_.isOpen())
            return persistence::BundleResult {
                persistence::BundleStatus::SqliteError,
                SQLITE_MISUSE,
                0,
                "no Project bundle is open"
            };

        persistence::BundleResult result = bundleDb_.writeProjectSnapshot (project_);
        if (result.ok())
        {
            lastSavedEditSerial_ = editSerial_;   // an explicit Save marks the session clean (B37)
            lastAutosavedEditSerial_ = editSerial_;
            retireAutosaveOf (bundlePath_);       // ADR-0068 §3: the bundle now holds all the autosave did
            ++context_.saveCount;
            ++context_.commandDispatchCount;
        }

        return result;
    }

    // ADR-0068 §4: "Don't Save" names this state abandoned - its autosave goes (the bundle keeps every edit, ADR-0060).
    // A crash or a kill never comes here: their autosave stays for the next open.
    void retireAutosaveOnDontSave()
    {
        if (! retireAutosaveOf (bundlePath_))
            return;   // nothing retired (a question is up, or it failed): the edits stay due
        lastAutosavedEditSerial_ = editSerial_;
        dontSaveAttach_ = attachGeneration_;
    }
    // ADR-0068 §4: the shell's New / Open / Open Recent attempt is over. If it retired the autosave on Don't Save but no
    // other project was attached (cancelled, refused), this project stays open with its unsaved tail: due again.
    void endReplaceAttempt() noexcept
    {
        if (dontSaveAttach_ && *dontSaveAttach_ == attachGeneration_)
            lastAutosavedEditSerial_ = lastSavedEditSerial_;
        dontSaveAttach_.reset();
    }

    // ADR-0077 rule 4: which attach the open project is - a question's answer acts only on the project it was asked
    // under (Save As keeps the attach; New, Open and a relaunch make a new one).
    [[nodiscard]] std::uint64_t attachGeneration() const noexcept { return attachGeneration_; }

    // Edits since the last explicit Save (B37/B38). The bundle on disk is always current — every
    // edit persists synchronously — so this tracks the user's saved-state intent, never data risk.
    [[nodiscard]] bool hasUnsavedChanges() const noexcept
    {
        return context_.projectLoaded && editSerial_ != lastSavedEditSerial_;
    }

    // ADR-0060: where a copy of the open bundle may go. nullptr when `newBundlePath` names a fresh place (resolved into
    // `target`), else why not. The chooser may append an extension after its native overwrite check, so an existing
    // target is refused here; so are path aliases and containment either way, before anything is written.
    [[nodiscard]] const char* bundleCopyTargetRefusal (const std::filesystem::path& newBundlePath,
                                                       std::filesystem::path& target) const
    {
        std::error_code pathError;
        const auto targetStatus = std::filesystem::symlink_status (newBundlePath, pathError);
        if (pathError && pathError != std::errc::no_such_file_or_directory)
            return "the target could not be inspected";
        if (targetStatus.type() != std::filesystem::file_type::not_found)
            return "the target already exists";

        pathError.clear();
        const auto source = std::filesystem::canonical (bundlePath_, pathError);
        if (pathError)
            return "the current bundle could not be resolved";
        const auto absoluteTarget = std::filesystem::absolute (newBundlePath, pathError);
        if (pathError)
            return "the target could not be resolved";
        target = std::filesystem::weakly_canonical (absoluteTarget, pathError);
        if (pathError)
            return "the target could not be resolved";
        bool comparisonFailed = false;
        const auto liesWithin = [&] (std::filesystem::path candidate,
                                    const std::filesystem::path& ancestor) {
            std::error_code inspectError;
            const bool ancestorExists = std::filesystem::exists (ancestor, inspectError);
            if (inspectError)
            {
                comparisonFailed = true;
                return false;
            }
            for (;;)
            {
                if (candidate == ancestor)
                    return true;
                // equivalent requires two existing paths: libc++ reports not_supported for
                // a missing path, including every valid new Save As destination. Keep lexical
                // containment checks, and use identity only for existing paths/case aliases.
                if (ancestorExists)
                {
                    const bool candidateExists = std::filesystem::exists (candidate, inspectError);
                    if (inspectError)
                    {
                        comparisonFailed = true;
                        return false;
                    }
                    if (candidateExists)
                    {
                        std::error_code compareError;
                        const bool same = std::filesystem::equivalent (candidate, ancestor, compareError);
                        if (compareError)
                        {
                            comparisonFailed = true;
                            return false;
                        }
                        if (same)
                            return true;
                    }
                }
                const auto parent = candidate.parent_path();
                if (parent.empty() || parent == candidate)
                    return false;
                candidate = parent;
            }
        };
        if (liesWithin (target, source) || liesWithin (source, target))
            return "the target overlaps the current bundle";
        if (comparisonFailed)
            return "the paths could not be compared";
        return nullptr;
    }

    // ADR-0060: the one copy routine behind Save As and Save a Copy. It writes a complete bundle into a temporary
    // sibling `<target>.<n>.partial` — the database copied consistently from the open source (VACUUM INTO; the source
    // is never written), every other entry but the autosave folder and the trash (listed out, never copied then
    // deleted), then the current in-memory project written into the copy — validates it (opening it checks every
    // stored rule and every Asset file against its content hash), closes it and renames it into place. Any failure
    // removes the temporary folder; the source and the current project are untouched either way. nullptr = done.
    // `beforeValidate` is the gates' fault seam (it sees the temporary folder before the copy is validated).
    [[nodiscard]] const char* writeBundleCopy (const std::filesystem::path& target,
                                               const std::function<void (const std::filesystem::path&)>& beforeValidate)
    {
        namespace fs = std::filesystem;
        std::error_code error;
        fs::path partial;
        for (int n = 1; n < 1'000 && partial.empty(); ++n)
        {
            fs::path candidate = target;
            candidate += "." + std::to_string (n) + ".partial";
            if (fs::create_directory (candidate, error))
                partial = candidate;
            else if (error)   // the parent is missing or is not a folder: another name will not help
                return "the target could not be created";
        }
        if (partial.empty())
            return "the target could not be created";
        const auto abandon = [&partial] (const char* reason) {
            std::error_code removed;
            fs::remove_all (partial, removed);
            return reason;
        };

        if (! bundleDb_.copyDatabaseInto (partial / "project.db").ok())
            return abandon ("the project database could not be copied");
        // Everything else, file by file. The peak builder keeps running against the source: a cache it renames or
        // removes under the walk is skipped (caches rebuild), a temporary file is never copied, a link never followed.
        const fs::path source = bundleDb_.bundlePath();
        for (fs::recursive_directory_iterator entry (source, error), end; ! error && entry != end; entry.increment (error))
        {
            const fs::path relative = entry->path().lexically_relative (source);
            const fs::path name = entry->path().filename();
            std::error_code status;
            const std::string filename = io::utf8Text (name);
            // Private import snapshots and their identity-bound lease belong only to the source
            // bundle. Skip the exact reserved directory, without touching its contents there.
            const bool privateImport = relative.parent_path() == "audio" && filename.starts_with (".import-")
                && persistence::prepared_asset_detail::lowerHexId (std::string_view (filename).substr (8))
                && entry->is_directory (status);
            const bool excluded = privateImport || (entry.depth() == 0
                               && (name == "project.db" || name == "project.db-wal" || name == "project.db-shm"
                                   || name == "project.db-journal" || name == "autosave" || name == ".trash"));
            if (excluded || entry->is_symlink (status))
            {
                entry.disable_recursion_pending();
                continue;
            }
            if (entry->is_directory (status))
            {
                fs::create_directories (partial / relative, error);
                continue;
            }
            if (entry->path().extension() == ".tmp")
                continue;
            fs::copy_file (entry->path(), partial / relative, error);
            if (error == std::errc::no_such_file_or_directory)
                error.clear();   // gone under the walk: a cache the builder replaced
        }
        if (error)
            return abandon ("the bundle's files could not be copied");
        for (const char* folder : { "audio", "peaks", "plugins", "autosave", ".trash" })   // the bundle's usual shape
        {
            fs::create_directories (partial / folder, error);
            if (error)
                return abandon ("the bundle's folders could not be created");
        }

        if (beforeValidate)
            beforeValidate (partial);
        {
            persistence::ProjectBundleDb copy;
            if (! persistence::ProjectBundleDb::openExistingBundle (partial, copy).ok())
                return abandon ("the copy did not validate");
            // ADR-0068 §5: the copy carries no autosave (ADR-0060), so no unanswered question either.
            if (! copy.writeProjectSnapshot (project_, std::nullopt, persistence::UnresolvedSnapshotStamp::Clear).ok())
                return abandon ("the project could not be written into the copy");
            if (! copy.validateStoredProjectSemantics().ok())
                return abandon ("the copy did not validate");
        }   // closed before the rename: Windows renames no folder holding an open file

        const bool occupied = fs::exists (target, error);
        if (error)
            return abandon ("the target could not be inspected");
        if (occupied)
            return abandon ("the target already exists");
        fs::rename (partial, target, error);
        if (error)
            return abandon ("the copy could not be moved into place");
        return nullptr;
    }

    // Save As (ADR-0060): the copy routine, then the copy is the current project — undo history continues, the copy
    // is clean. Any failure leaves the source current, its handle open and its edits intact.
    [[nodiscard]] UiActionDispatchResult saveProjectBundleAs (
        const std::filesystem::path& newBundlePath,
        const std::function<void (const std::filesystem::path&)>& beforeValidate = {})
    {
        const UiActionId id = UiActionId::ProjectSaveAs;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        if (newBundlePath.empty())
            return { id, { false, "save-as path required" }, false };

        std::filesystem::path target;
        if (const char* refused = bundleCopyTargetRefusal (newBundlePath, target))
            return { id, { false, refused }, false };
        if (const char* failed = writeBundleCopy (target, beforeValidate))
            return { id, { false, failed }, false };

        persistence::ProjectBundleDb reopened;
        if (! persistence::ProjectBundleDb::openExistingBundle (target, reopened).ok())
        {
            std::error_code removed;
            std::filesystem::remove_all (target, removed);   // the copy this call made; the source stays current
            return { id, { false, "the copy could not be opened" }, false };
        }

        const std::filesystem::path previousBundlePath = bundlePath_;
        // Save As preserves this Project's attachment/undo identity, but an import's private
        // staging still belongs to the old bundle. A failed copy above leaves that request eligible.
        retireAudioImport (UiAudioImportDisposition::Stale, "Audio import refused: Save As changed its destination bundle");
        bundleDb_ = std::move (reopened);
        bundlePath_ = newBundlePath;
        retireAutosaveOf (previousBundlePath);   // ADR-0068 §3: the copy holds all it did (never while a question is up)
        lastAutosavedEditSerial_ = editSerial_;
        autosaveHeldUnreadable_ = false;   // a held, unreadable autosave stays with the bundle left (the copy has none)
        // ADR-0068 §5: an unanswered recovery question belongs to the bundle left behind - its marker and autosave ask
        // again at its next open; the copy (no autosave, no marker) asks nothing.
        clearAutosaveRecoveryPrompt();
        lastSavedEditSerial_ = editSerial_;
        writeLastProjectRecord();
        waveformService_.start (bundlePath_);
        enqueueWaveformBuildsForDecodedAssets();
        ++context_.saveCount;
        ++context_.commandDispatchCount;
        return { id, state, true };
    }

    // Save a Copy (ADR-0060): the copy routine only. The copy is written and closed; the source stays current — its
    // database, its unsaved state, its undo history and any running export carry on.
    [[nodiscard]] UiActionDispatchResult saveProjectBundleCopy (
        const std::filesystem::path& newBundlePath,
        const std::function<void (const std::filesystem::path&)>& beforeValidate = {})
    {
        const UiActionId id = UiActionId::ProjectSaveACopy;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        if (newBundlePath.empty())
            return { id, { false, "save-a-copy path required" }, false };

        std::filesystem::path target;
        if (const char* refused = bundleCopyTargetRefusal (newBundlePath, target))
            return { id, { false, refused }, false };
        if (const char* failed = writeBundleCopy (target, beforeValidate))
            return { id, { false, failed }, false };
        ++context_.commandDispatchCount;
        return { id, state, true };
    }

    // H17 CP4: the shipped shell's autosave-scheduling policy (ON by default). The GUI shell drives a
    // juce::Timer off this; keeping it here means the shell never reaches into the engine/bundle itself.
    [[nodiscard]] const AutosaveSchedulePolicy& autosaveSchedule() const noexcept { return autosaveSchedule_; }

    // One scheduled autosave attempt, called from the shell's control-tick Timer. CONTROL-THREAD ONLY (heavy SQLite and
    // asset I/O) - never the audio callback. ADR-0068 §2: it writes only when there is un-autosaved, unsaved work and no
    // recovery question is pending, in this order - no bundle or engine (nothing); the question is up (a skip: the
    // asking snapshot IS the user's lost work); nothing since the last Save; this edit already autosaved.
    [[nodiscard]] persistence::AutosaveResult writeAutosaveTick()
    {
        if (playback_ == nullptr || ! bundleDb_.isOpen())
            return persistence::autosave_detail::ok();
        if (context_.autosaveRecoveryPending || autosaveHeldUnreadable_)
        {
            ++autosaveSkips_;   // the asking snapshot (readable or not) IS the user's lost work: never written over
            if (autosaveHeldUnreadable_ && editSerial_ != lastSavedEditSerial_ && editSerial_ != lastAutosavedEditSerial_)
            {
                // Unsaved work no autosave can hold while the unreadable one is kept: a persistent gap, visible as one
                // (§2's sticky flag, and the status line on every due tick) until a real write succeeds.
                autosaveNotDurable_ = true;
                reportStatus ("Autosave paused: an earlier autosave could not be read and is kept", true);
            }
            return persistence::autosave_detail::ok();
        }
        if (editSerial_ == lastSavedEditSerial_ || editSerial_ == lastAutosavedEditSerial_)
            return persistence::autosave_detail::ok();

        const std::uint64_t snapshotSerial = editSerial_;
        persistence::AutosaveResult result;
        if (autosaveWriteOverride_)
            result = autosaveWriteOverride_();   // a canned result: the last real cost and carries stay as they were
        else
        {
            const auto started = std::chrono::steady_clock::now();
            result = persistence::writeAutosaveSnapshot (bundleDb_, project_);
            // ADR-0069 §4: the attempt's own wall time and carries, as one sample (a failed attempt carried nothing it
            // kept); the session's peak.
            autosaveWriteMs_ = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - started).count();
            autosaveWriteMsPeak_ = std::max (autosaveWriteMsPeak_, autosaveWriteMs_);
            autosaveLinked_ = result.linked;
            autosaveCopied_ = result.copied;
        }
        if (result.ok())
        {
            lastAutosavedEditSerial_ = snapshotSerial;
            if (! autosaveWriteOverride_)
                autosaveNotDurable_ = false;   // a real write succeeded: the tail is durable again (a canned one is not)
            ++autosaveWrites_;
            lastAutosaved_ = { project_.tracks.size(), project_.clips.size(), project_.midiClips.size(), project_.assets.size() };
        }
        else
        {
            // The serial stays due: the next tick retries the same tail. The flag stays up until a write succeeds.
            ++autosaveFailures_;
            autosaveNotDurable_ = true;
            reportStatus ("Autosave failed", true);
        }
        return result;
    }
    // ADR-0068 §1 / §7: the edit serials and the writer's gate and sticky state.
    [[nodiscard]] std::uint64_t editSerial() const noexcept { return editSerial_; }
    [[nodiscard]] std::uint64_t lastSavedEditSerial() const noexcept { return lastSavedEditSerial_; }
    [[nodiscard]] std::uint64_t lastAutosavedEditSerial() const noexcept { return lastAutosavedEditSerial_; }
    [[nodiscard]] int autosaveSkips() const noexcept { return autosaveSkips_; }
    [[nodiscard]] bool autosaveNotDurable() const noexcept { return autosaveNotDurable_; }
    // ADR-0068 §2's named failure-injection seam (control thread only): while set, a due tick takes this canned result
    // instead of writing. An empty function restores the real writer.
    void autosaveWriteOverrideForTest (std::function<persistence::AutosaveResult()> canned)
    {
        autosaveWriteOverride_ = std::move (canned);
    }
    [[nodiscard]] int autosaveWrites() const noexcept { return autosaveWrites_; }
    // ADR-0068 §7: the open bundle's write stamp (0 when none is open).
    [[nodiscard]] std::int64_t bundleWriteStamp() const
    {
        std::int64_t stamp = 0;
        if (bundleDb_.isOpen())
            (void) bundleDb_.projectWriteStamp (stamp);
        return stamp;
    }
    [[nodiscard]] int autosaveFailures() const noexcept { return autosaveFailures_; }
    // ADR-0069 §4: the last write attempt's wall time (ms), the session's highest, and the last attempt's carries.
    [[nodiscard]] double autosaveWriteMs() const noexcept { return autosaveWriteMs_; }
    [[nodiscard]] double autosaveWriteMsPeak() const noexcept { return autosaveWriteMsPeak_; }
    [[nodiscard]] std::size_t autosaveLinked() const noexcept { return autosaveLinked_; }
    [[nodiscard]] std::size_t autosaveCopied() const noexcept { return autosaveCopied_; }

    [[nodiscard]] const UiProjectCounts& lastAutosaved() const noexcept { return lastAutosaved_; }
    // The Session drive's seam (YESDAW_AUTOSAVE_INTERVAL_MS): a shorter cadence, so a drive waits seconds, not 30 s.
    void setAutosaveIntervalMs (int intervalMs) noexcept { autosaveSchedule_.intervalMs = std::max (250, intervalMs); }

    // Export options (usable-DAW P1): bit depth and range are user-chosen; the sample rate stays the
    // project rate (honest scope — a real sample-rate converter is its own slice, not a resample hack).
    enum class UiExportBitDepth : std::uint8_t { Float32, Int24, Int16 };

    void setExportBitDepth (UiExportBitDepth depth) noexcept { exportBitDepth_ = depth; }
    [[nodiscard]] UiExportBitDepth exportBitDepth() const noexcept { return exportBitDepth_; }
    void setExportLoopRangeOnly (bool loopOnly) noexcept { exportLoopRangeOnly_ = loopOnly; }
    // ADR-0058 cp3: TPDF dither for 16 / 24-bit export (on by default; float output is never dithered).
    void setExportDither (bool dither) noexcept { exportDither_ = dither; }
    [[nodiscard]] bool exportDither() const noexcept { return exportDither_; }
    // ADR-0058 cp3: normalize the export's peak to -1 dBFS (off by default).
    void setExportNormalize (bool normalize) noexcept { exportNormalize_ = normalize; }
    [[nodiscard]] bool exportNormalize() const noexcept { return exportNormalize_; }
    static constexpr double kExportNormalizeTargetDbfs = -1.0;
    // ADR-0058 cp3: export stems — one file per top-level strip beside the mix (or instead of it).
    enum class UiExportStems : std::uint8_t { MixOnly, MixAndStems, StemsOnly };
    void setExportStems (UiExportStems stems) noexcept { exportStems_ = stems; }
    [[nodiscard]] UiExportStems exportStems() const noexcept { return exportStems_; }
    [[nodiscard]] bool exportLoopRangeOnly() const noexcept { return exportLoopRangeOnly_; }

    // ADR-0058: start an export job — the render and the write run on a worker over a snapshot the job owns; the UI
    // tick's serviceExport() reports progress and the outcome. One job at a time.
    [[nodiscard]] UiActionDispatchResult startAudioExport (const std::filesystem::path& destinationPath)
    {
        const UiActionId id = UiActionId::ProjectExportAudio;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (destinationPath.empty())
            return { id, { false, "audio export path required" }, false };

        if (activeExport_ != nullptr)
        {
            reportStatus ("Export refused: an export is already running", true);
            return { id, { false, "an export is already running" }, false };
        }

        app::ExportSnapshot snapshot;
        snapshot.destination = destinationPath;
        snapshot.paceMilliseconds = exportPaceMilliseconds_;   // the Session drive's seam; 0 in a normal run
        snapshot.dither = exportDither_;
        if (exportNormalize_)
            snapshot.normalizePeakDbfs = kExportNormalizeTargetDbfs;
        if (exportStems_ != UiExportStems::MixOnly)   // the top-level strips: those whose output is the master
        {
            for (const engine::Track& track : project_.tracks)
                if (! track.outputBusId.isValid())
                    snapshot.stems.push_back ({ false, track.id, track.strip.name });
            for (const engine::Bus& bus : project_.buses)
                if (! bus.outputBusId.isValid())
                    snapshot.stems.push_back ({ true, bus.id, bus.strip.name });
            snapshot.includeMix = exportStems_ == UiExportStems::MixAndStems;
        }
        snapshot.format = exportBitDepth_ == UiExportBitDepth::Float32 ? app::ExportFormat::Float32
                        : exportBitDepth_ == UiExportBitDepth::Int24   ? app::ExportFormat::Int24
                                                                         : app::ExportFormat::Int16;
        // Range selection: loop-only slices the rendered frames to the transport loop region; the ruler range
        // selection doubles as the source and wins when set (parity item 25).
        if (exportLoopRangeOnly_)
        {
            const bool rangeSet = timelineRangeStartFrame_ >= 0 && timelineRangeEndFrame_ > timelineRangeStartFrame_;
            const std::int64_t loopStart = rangeSet ? timelineRangeStartFrame_ : playbackLoopStartFrame();
            const std::int64_t loopEnd = rangeSet ? timelineRangeEndFrame_ : playbackLoopEndFrame();
            if (loopStart < 0 || loopEnd <= loopStart)
            {
                reportStatus ("Export failed: loop range export needs a loop region or ruler range", true);
                return { id, { false, "loop range export requires a loop region or ruler range selection" }, false };
            }
            snapshot.range = std::pair<std::uint64_t, std::uint64_t> { static_cast<std::uint64_t> (loopStart),
                                                                       static_cast<std::uint64_t> (loopEnd) };
        }

        // The snapshot: a copy of the project (in view frames when it has cross-rate Assets) and a reference to every
        // decoded Asset's one buffer (ADR-0059) — read as it is at the same rate, or as the source of the offline-tier
        // view the worker builds for a cross-rate Asset.
        snapshot.project = engine::projectHasCrossRateAssets (project_) ? engine::projectInViewFrames (project_) : project_;
        for (const UiDecodedAsset& decoded : decodedAssets_)
        {
            if (project_.findAsset (decoded.assetId) == nullptr || decoded.channels == 0u)
                continue;
            app::ExportAssetAudio audio;   // ADR-0059: the Asset's own buffer, by reference
            audio.assetId = decoded.assetId;
            audio.channels = decoded.channels;
            audio.buffer = decoded.samples;
            audio.sourceRateHz = decoded.sampleRate.hz;   // the buffer's own rate (cross-rate when it differs)
            snapshot.assets.push_back (std::move (audio));
        }

        for (const std::unique_ptr<app::ExportJob>& retiring : retiringExports_)   // still winding down: keep their files
            snapshot.liveJobIds.push_back (retiring->id());
        context_.audioExportCancelRequested = false;
        context_.audioExportInProgress = true;
        context_.audioExportProgressPercent = 0;
        lastExportDestination_ = destinationPath;   // SS-6: the job that starts here
        activeExport_ = std::make_unique<app::ExportJob> (nextExportJobId_++, std::move (snapshot), exportLatchForTest_,
                                                          exportWriteLatchForTest_);
        activeExport_->start();
        ++context_.commandDispatchCount;
        return { id, state, true };
    }

    // The UI tick (and the synchronous export): the active job's progress, and its outcome once terminal — a failure or
    // a cancel on the status line (success stays quiet), the export count on success only; retiring jobs (from a
    // replaced project) are joined and report nothing.
    void serviceExport()
    {
        std::erase_if (retiringExports_, [] (std::unique_ptr<app::ExportJob>& job) {
            if (! job->terminal())
                return false;
            job->join();
            return true;
        });
        if (activeExport_ == nullptr)
            return;
        if (! activeExport_->terminal())
        {
            context_.audioExportProgressPercent = activeExport_->percent();
            return;
        }
        activeExport_->join();
        lastExportFailure_ = activeExport_->failure();
        lastExportState_ = activeExport_->state();
        ++exportOutcomes_;
        context_.audioExportInProgress = false;
        switch (lastExportState_)
        {
            case app::ExportJobState::Succeeded:   // success stays quiet (the status line's law); the readout says 100 %
                ++context_.audioExportCount;
                context_.audioExportProgressPercent = 100;
                break;
            case app::ExportJobState::Cancelled:
                context_.audioExportProgressPercent = -1;
                reportStatus (activeExport_->message(), false);
                break;
            default:
                context_.audioExportProgressPercent = -1;
                reportStatus (activeExport_->message(), true);
                break;
        }
        activeExport_.reset();   // a job's end is not a command: the dispatch count stays the Export's one
    }

    [[nodiscard]] bool exportRunning() const noexcept { return activeExport_ != nullptr; }
    // SS-6: the last finished job's outcome ("none" before one finishes) and how many have finished; the destination of
    // the job last started.
    [[nodiscard]] std::string lastExportResult() const
    {
        if (exportOutcomes_ == 0)
            return "none";
        switch (lastExportState_)
        {
            case app::ExportJobState::Succeeded: return "succeeded";
            case app::ExportJobState::Cancelled: return "cancelled";
            default: break;
        }
        return lastExportFailure_ == app::ExportFailure::Render  ? "failed:render"
             : lastExportFailure_ == app::ExportFailure::Range   ? "failed:range"
             : lastExportFailure_ == app::ExportFailure::Write   ? "failed:write"
                                                                 : "failed";
    }
    [[nodiscard]] int exportOutcomes() const noexcept { return exportOutcomes_; }
    // The Session drive's seam (YESDAW_EXPORT_PACE_MS): every export pauses this long after its first chunk.
    void setExportPaceMilliseconds (std::uint32_t milliseconds) noexcept { exportPaceMilliseconds_ = milliseconds; }
    [[nodiscard]] std::uint32_t exportPaceMilliseconds() const noexcept { return exportPaceMilliseconds_; }
    [[nodiscard]] const std::filesystem::path& lastExportDestination() const noexcept { return lastExportDestination_; }
    // Wait for the running job (if any) and report it as the UI tick would — the harness's and scripts' join.
    void waitForExport()
    {
        if (activeExport_ != nullptr)
            activeExport_->join();
        serviceExport();
    }
    [[nodiscard]] std::size_t retiringExportCount() const noexcept { return retiringExports_.size(); }
    // The gates' hook (ADR-0058): jobs started from now on hold their render at the latch until it is released.
    void setExportLatchForTest (engine::OfflineRenderLatch* latch) noexcept { exportLatchForTest_ = latch; }
    void setExportWriteLatchForTest (engine::OfflineRenderLatch* latch) noexcept { exportWriteLatchForTest_ = latch; }

    // The synchronous export (tests, the self-check, scripted callers): starts the job, waits for it, and reports it
    // exactly as the UI tick would.
    [[nodiscard]] UiActionDispatchResult exportAudioFile (const std::filesystem::path& destinationPath)
    {
        const UiActionDispatchResult started = startAudioExport (destinationPath);
        if (! started.dispatched)
            return started;
        activeExport_->join();
        serviceExport();
        if (lastExportState_ == app::ExportJobState::Succeeded)
            return started;
        const char* reason = lastExportFailure_ == app::ExportFailure::Render ? "audio export render failed"
                           : lastExportFailure_ == app::ExportFailure::Range  ? "loop range is outside the rendered project"
                           : lastExportFailure_ == app::ExportFailure::Write  ? "audio export write failed"
                                                                               : "audio export cancelled";
        return { started.action, { false, reason }, false };
    }

    [[nodiscard]] UiAppImportResult importAudioFile (const std::filesystem::path& sourcePath,
                                                     UiDecodedAsset decoded)
    {
        UiAppImportResult result = addAudioAssetClipFromSource (
            sourcePath,
            std::move (decoded),
            std::nullopt,
            0xA1u,
            0xC1u);

        if (result.ok())
        {
            ++context_.importCount;
            ++context_.commandDispatchCount;
        }

        return result;
    }

    // Multi-track import (usable-DAW P0): place the imported Clip on a chosen Track instead of the
    // default. An invalid/unknown target falls back to the default-track path inside the shared verb.
    [[nodiscard]] UiAppImportResult importAudioFileToTrack (const std::filesystem::path& sourcePath,
                                                            UiDecodedAsset decoded,
                                                            engine::EntityId targetTrackId)
    {
        UiAppImportResult result = addAudioAssetClipFromSource (
            sourcePath,
            std::move (decoded),
            targetTrackId,
            0xA1u,
            0xC1u);

        if (result.ok())
        {
            ++context_.importCount;
            ++context_.commandDispatchCount;
        }

        return result;
    }

    // M10: drop-targeted import — the file lands on the TRACK under the pointer at the tick under
    // the pointer, instead of on the selected track at the playhead.
    [[nodiscard]] UiAppImportResult importAudioFileAt (const std::filesystem::path& sourcePath,
                                                       UiDecodedAsset decoded,
                                                       engine::EntityId targetTrackId,
                                                       engine::Tick timelineStart)
    {
        UiAppImportResult result = addAudioAssetClipFromSource (
            sourcePath,
            std::move (decoded),
            targetTrackId,
            0xA1u,
            0xC1u,
            timelineStart);

        if (result.ok())
        {
            ++context_.importCount;
            ++context_.commandDispatchCount;
        }

        return result;
    }

    // ADR-0054: a drop of audio files lands them on consecutive tracks from `firstLane` at `timelineStart`,
    // creating the tracks past the last one, as ONE undo step (the tracks and the clips; the asset rows and
    // bundle bytes stay outside it, as every import's do). A file the model refuses (another rate, a failed copy)
    // is named in the result and the rest still land; when nothing lands nothing changes.
    // Capture all initially available consecutive Track IDs, including slots needed by a mixed drop's MIDI tail.
    // Empty targets with appendTracks starts beyond the captured tail; later unrelated Tracks are never reused.
    [[nodiscard]] UiAudioImportStart startAudioImport (std::vector<std::filesystem::path> paths,
                                                       std::vector<engine::EntityId> targetTrackIds,
                                                       engine::Tick timelineStart, bool appendTracks,
                                                       app::AudioImportDecoder decoder)
    {
        return startOwnedAudioImport (std::move (paths), std::move (targetTrackIds), timelineStart,
                                     appendTracks, decoder, std::nullopt);
    }

    // The caller supplies the chooser/drop's Track and pad; a later selection cannot redirect the sample.
    [[nodiscard]] UiAudioImportStart startSamplerPadImport (const std::filesystem::path& path,
                                                            engine::EntityId trackId, std::int16_t padKey,
                                                            app::AudioImportDecoder decoder)
    {
        if (padKey < 0 || padKey > 127)
            return { false, 0, "Sampler pad key must be between 0 and 127" };
        return startOwnedAudioImport ({ path }, { trackId }, 0, false, decoder, padKey);
    }

    [[nodiscard]] bool audioImportBusy() const noexcept { return audioImportJob_ != nullptr; }
    [[nodiscard]] bool audioImportPending() const noexcept { return pendingAudioImport_.has_value(); }
    [[nodiscard]] bool audioImportRetiring() const noexcept { return audioImportBusy() && ! audioImportPending(); }
    [[nodiscard]] app::AudioImportPhase audioImportPhase() const noexcept
    {
        return audioImportJob_ ? audioImportJob_->phase() : app::AudioImportPhase::Finished;
    }
    [[nodiscard]] std::size_t audioImportCompletedFiles() const noexcept
    {
        return audioImportJob_ ? audioImportJob_->completedFiles() : 0;
    }
    [[nodiscard]] std::size_t audioImportTotalFiles() const noexcept
    {
        return audioImportJob_ ? audioImportJob_->totalFiles() : 0;
    }
    [[nodiscard]] std::optional<UiAudioImportCompletion> takeAudioImportCompletion()
    {
        auto completion = std::exchange (audioImportCompletion_, std::nullopt);
        if (completion && (completion->key.attachGeneration != attachGeneration_ || completion->key.projectId != project_.id))
            completion->disposition = UiAudioImportDisposition::Stale;
        return completion;
    }

    [[nodiscard]] bool cancelAudioImport()
    {
        if (! pendingAudioImport_)
            return false;
        retireAudioImport (UiAudioImportDisposition::Cancelled, "Audio import cancelled");
        return true;
    }

    // Control-thread tick. Only durable visible adoption returns true; retirement never joins running work.
    bool serviceAudioImport (bool allowSelectionChange = true, bool allowAdoption = true)
    {
        if (pendingAudioImport_ && ! audioImportDependenciesMatch (*pendingAudioImport_))
            retireAudioImport (UiAudioImportDisposition::Stale, audioImportDependencyRefusal (*pendingAudioImport_));
        if (pendingAudioImport_ && audioImportJob_ && ! audioImportJob_->terminal())
        {
            const auto phase = audioImportJob_->phase();
            const char* stage = phase == app::AudioImportPhase::Staging ? "staging"
                : phase == app::AudioImportPhase::Decoding ? "decoding"
                : phase == app::AudioImportPhase::Resampling ? "resampling"
                : phase == app::AudioImportPhase::Completing ? "finishing" : "waiting";
            reportAudioImportProgress (stage);
        }
        if (! audioImportJob_ || ! audioImportJob_->terminal())
            return false;
        if (pendingAudioImport_ && ! allowAdoption && audioImportJob_->eligibleForAdoption())
        {
            reportAudioImportProgress ("ready to place");
            return false; // successful results, including zero landed files, can authorize a deferred MIDI edit
        }
        const auto began = std::chrono::steady_clock::now();
        const bool current = pendingAudioImport_ && audioImportJob_->key() == pendingAudioImport_->key;
        const bool eligible = current && audioImportJob_->eligibleForAdoption();
        const auto reason = current ? audioImportJob_->failureReason() : std::string {};
        auto prepared = eligible ? audioImportJob_->takeResult() : nullptr;
        audioImportJob_.reset(); // terminal acquire precedes the destructor's join
        if (! current)
            return false; // retired work cannot alter status, selection or a completion receipt
        PendingAudioImport pending = std::move (*pendingAudioImport_);
        pendingAudioImport_.reset();
        context_.audioImportPending = false;
        UiAudioImportCompletion completion;
        completion.key = pending.key;
        completion.samplerPad = pending.padKey.has_value();
        completion.selectionMayChange = ! completion.samplerPad && allowSelectionChange
            && pending.selection == audioImportEditSelection();
        const bool adopted = prepared && adoptPreparedAudioImport (*prepared, pending, completion);
        if (! prepared)
            completion.placement.refusals.push_back (reason.empty() ? "audio preparation failed" : reason);
        prepared.reset(); // include discarded duplicate buffers and refused private-staging cleanup in the measurement
        completion.ownerBatchMilliseconds = std::chrono::duration<double, std::milli> (
            std::chrono::steady_clock::now() - began).count();
        if (completion.disposition != UiAudioImportDisposition::Completed)
            reportStatus ("Audio import refused: " + (completion.placement.refusals.empty()
                ? std::string { "the project could not be saved or rebuilt" } : completion.placement.refusals.back()), true);
        else if (completion.placement.refusals.empty())
        {
            if (pending.padKey)
            {
                if (audioImportCanUseStatus (true))
                {
                    const auto* pad = project_.findTrack (pending.key.targetTrackIds.front())->findSamplerPad (*pending.padKey);
                    reportStatus ("Pad " + std::string (pianoRollKeyName (*pending.padKey))
                        + (pad ? ": " + std::string (pad->nameView()) : ": ready"), false);
                }
            }
            else if (audioImportCanUseStatus (false))
                retireSuccessStatus();
        }
        else
        {
            auto parts = completion.placement.refusals;
            parts.front() = "Audio import: " + parts.front();
            reportStatusParts (std::move (parts), true);
        }
        audioImportCompletion_ = std::move (completion);
        return adopted;
    }

    [[nodiscard]] UiAudioDropResult importAudioFilesAt (std::vector<UiAudioImportItem> items,
                                                        std::size_t firstLane,
                                                        engine::Tick timelineStart)
    {
        UiAudioDropResult result;
        result.nextLane = firstLane;
        if (! bundleDb_.isOpen())
        {
            for (const UiAudioImportItem& item : items)
                result.refusals.push_back (yesdaw::io::utf8Text (item.sourcePath.filename()) + ": no project is open");
            return result;
        }

        struct Accepted
        {
            engine::Asset asset;
            UiDecodedAsset decoded;
            std::filesystem::path sourcePath;
        };
        std::vector<Accepted> accepted;
        for (UiAudioImportItem& item : items)
        {
            const std::string name = yesdaw::io::utf8Text (item.sourcePath.filename());
            if (! decodedAudioIsValid (item.decoded))
            {
                result.refusals.push_back (name + ": not usable audio");
                continue;
            }
            if (! io::importSampleRateSupported (item.decoded.sampleRate.hz))   // ADR-0055
            {
                result.refusals.push_back (name + ": unsupported sample rate ("
                                           + std::to_string (static_cast<long long> (item.decoded.sampleRate.hz)) + " Hz)");
                continue;
            }
            engine::Asset imported;
            const persistence::AssetImportRequest request {
                item.sourcePath,
                allocateSessionEntityId (0xA1u),
                item.decoded.frames,
                item.decoded.sampleRate,
                item.decoded.channels
            };
            if (! bundleDb_.importAssetBytes (request, imported).ok())
            {
                result.refusals.push_back (name + ": could not be copied into the project bundle");
                continue;
            }
            accepted.push_back ({ imported, std::move (item.decoded), item.sourcePath });
        }
        if (accepted.empty())
            return result;

        std::vector<ClipLanding> landings;
        for (Accepted& item : accepted)
            landings.push_back ({ item.asset, std::move (item.decoded), item.sourcePath });
        landClipsOnConsecutiveTracks (std::move (landings), firstLane, timelineStart, result);
        return result;
    }

    // ADR-0056: place existing project Assets as new clips — the drop law (consecutive tracks from `firstLane` at
    // `timelineStart`, the tracks it needs created, ONE undo step) with no copy and no decode.
    [[nodiscard]] UiAudioDropResult placeAssetsAt (std::span<const engine::EntityId> assetIds,
                                                   std::size_t firstLane,
                                                   engine::Tick timelineStart)
    {
        UiAudioDropResult result;
        result.nextLane = firstLane;
        std::vector<ClipLanding> landings;
        for (const engine::EntityId assetId : assetIds)
        {
            const engine::Asset* const asset = project_.findAsset (assetId);
            if (asset == nullptr || findDecodedAsset (assetId) == nullptr)
            {
                result.refusals.push_back ("that Asset is not in the project");
                continue;
            }
            landings.push_back ({ *asset, std::nullopt, {} });
        }
        if (! landings.empty())
            landClipsOnConsecutiveTracks (std::move (landings), firstLane, timelineStart, result);
        return result;
    }

    // ---- ADR-0060: a new project from the dialog's choices, and the choices remembered per user ----
    static constexpr const char* kNewProjectRecordFileName = "new-project.txt";

    [[nodiscard]] static bool newProjectChoicesValid (const UiNewProjectChoices& choices) noexcept
    {
        const bool rateOk = choices.sampleRateHz == 44'100.0 || choices.sampleRateHz == 48'000.0
                         || choices.sampleRateHz == 88'200.0 || choices.sampleRateHz == 96'000.0;
        const bool denominatorOk = choices.meterDenominator == 2u || choices.meterDenominator == 4u
                                || choices.meterDenominator == 8u || choices.meterDenominator == 16u;
        return rateOk && denominatorOk && choices.bpm >= 20.0 && choices.bpm <= 300.0
            && choices.meterNumerator >= 1u && choices.meterNumerator <= 32u;
    }

    // The dialog's rate, tempo and meter on a project (the Default template's, a user template's, or one a test
    // injects): the rate, and the tempo and meter at the start — a template's later changes stay.
    static void applyNewProjectChoices (engine::Project& project, const UiNewProjectChoices& choices)
    {
        project.sampleRate = engine::SampleRate { choices.sampleRateHz };
        if (project.tempoMap.empty() || project.tempoMap.front().tick != 0)
            project.tempoMap.insert (project.tempoMap.begin(), engine::TempoChange { 0, choices.bpm, engine::TempoCurve::Jump });
        else
            project.tempoMap.front().bpm = choices.bpm;
        if (project.meterMap.empty() || project.meterMap.front().tick != 0)
            project.meterMap.insert (project.meterMap.begin(), engine::MeterChange { 0, choices.meterNumerator, choices.meterDenominator });
        else
        {
            project.meterMap.front().numerator = choices.meterNumerator;
            project.meterMap.front().denominator = choices.meterDenominator;
        }
    }

    // The Default template (one audio track) at the chosen rate, tempo and meter.
    [[nodiscard]] static engine::Project makeNewSessionProject (const UiNewProjectChoices& choices)
    {
        engine::Project project = makeDefaultSessionProject();
        applyNewProjectChoices (project, choices);
        return project;
    }

    // The record's numbers are radix '.' both ways (the classic locale, as DAWproject's are): a comma-decimal
    // locale can neither write "96,5" nor misread "96.5". A known key with a bad value, or a set of values out of
    // range, falls back to the defaults whole; an unknown key is skipped (a later version's).
    [[nodiscard]] UiNewProjectChoices newProjectChoices() const
    {
        const auto number = [] (const std::string& text, double& out) {
            std::istringstream in (text);
            in.imbue (std::locale::classic());
            double value = 0.0;
            if (! (in >> value) || in.get() != std::char_traits<char>::eof() || ! std::isfinite (value))
                return false;
            out = value;
            return true;
        };
        const auto meterPart = [&number] (const std::string& text, std::uint16_t& out) {
            double value = 0.0;
            if (! number (text, value) || value != std::floor (value) || value < 1.0 || value > 32.0)
                return false;
            out = static_cast<std::uint16_t> (value);
            return true;
        };
        UiNewProjectChoices choices;
        for (const std::string& line : readSessionRecordLines (kNewProjectRecordFileName))
        {
            const std::size_t equals = line.find ('=');
            if (equals == std::string::npos)
                continue;
            const std::string key = line.substr (0, equals);
            const std::string text = line.substr (equals + 1u);
            const std::size_t slash = text.find ('/');
            bool ok = true;
            if (key == "rate")
                ok = number (text, choices.sampleRateHz);
            else if (key == "bpm")
                ok = number (text, choices.bpm);
            else if (key == "meter")
                ok = slash != std::string::npos && meterPart (text.substr (0, slash), choices.meterNumerator)
                  && meterPart (text.substr (slash + 1u), choices.meterDenominator);
            else if (key == "template")
                choices.templateName = text;
            if (! ok)
                return UiNewProjectChoices {};
        }
        return newProjectChoicesValid (choices) ? choices : UiNewProjectChoices {};
    }

    void setNewProjectChoices (const UiNewProjectChoices& choices)
    {
        if (! newProjectChoicesValid (choices))
            return;
        const auto text = [] (double value) {
            std::ostringstream out;
            out.imbue (std::locale::classic());
            out << std::setprecision (17) << value;
            return out.str();
        };
        writeSessionRecordLines (kNewProjectRecordFileName,
                                 { "rate=" + text (choices.sampleRateHz),
                                   "bpm=" + text (choices.bpm),
                                   "meter=" + std::to_string (choices.meterNumerator) + "/" + std::to_string (choices.meterDenominator),
                                   "template=" + choices.templateName });
    }

    // ---- ADR-0060 cp3: templates — a project's layout without content, per user in <session state>/templates/ ----
    static constexpr const char* kTemplatesFolderName = "templates";

    // The layout a template holds. Kept: the tracks (name, colour, height, instrument kind and parameters, strip —
    // gain, pan, mute, solo-safe and inserts — sends, output; a Sampler keeps its kind with no pads), the buses (the
    // same), the master strip and gain, the rate, the tempo map, the meter and the markers. Everything else is the
    // empty project's: no clips, MIDI clips, takes, comp segments, Assets, pads or automation lanes (the automation
    // mode its default), no locate points, loop or punch region or scale, nothing soloed.
    [[nodiscard]] static engine::Project makeTemplateLayout (const engine::Project& project)
    {
        engine::Project layout;
        layout.id = project.id;
        layout.sampleRate = project.sampleRate;
        layout.tracks = project.tracks;
        layout.buses = project.buses;
        layout.tempoMap = project.tempoMap;
        layout.meterMap = project.meterMap;
        layout.markers = project.markers;
        layout.masterLinearGain = project.masterLinearGain;
        layout.masterStrip = project.masterStrip;
        layout.masterStrip.soloed = false;
        for (engine::Track& track : layout.tracks)
        {
            track.samplerPads.clear();
            track.strip.soloed = false;
        }
        for (engine::Bus& bus : layout.buses)
            bus.strip.soloed = false;
        return layout;
    }

    // Whether `project` holds a layout only (what the dialog lists as usable).
    [[nodiscard]] static bool isTemplateLayout (const engine::Project& project) noexcept
    {
        bool padless = true;
        for (const engine::Track& track : project.tracks)
            padless = padless && track.samplerPads.empty();
        return padless && project.assets.empty() && project.clips.empty() && project.midiClips.empty()
            && project.recordingTakes.empty() && project.recordingCompSegments.empty() && project.automationLanes.empty();
    }

    // A project from a template with fresh identities (ADR-0011): the template's layout only (a bundle someone put
    // in the folder by hand brings no loop, punch, scale, locate points or automation mode with it), a new project
    // ID and a new ID for every track, bus, FX insert (on tracks, buses and the master), send and marker; every
    // reference between them — an output bus, a send's bus, a Compressor's sidechain source — rewritten through one
    // map. No ID of the template remains.
    [[nodiscard]] static engine::Project instantiateTemplate (const engine::Project& templateProject)
    {
        const engine::Project layout = makeTemplateLayout (templateProject);
        engine::UlidEntropy entropy {};
        std::random_device device;
        for (std::uint8_t& byte : entropy)
            byte = static_cast<std::uint8_t> (device() & 0xffu);
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds> (now).count();
        const std::uint64_t timestamp = millis > 0 ? static_cast<std::uint64_t> (millis) : std::uint64_t { 0 };
        engine::EntityIdAllocator allocator (entropy);
        std::vector<std::pair<engine::EntityId, engine::EntityId>> remap;
        const auto fresh = [&] (engine::EntityId old) {
            for (std::uint64_t attempt = 0; attempt < 1'024; ++attempt)
            {
                const engine::EntityId id = allocator.allocate (timestamp + attempt / 16u);
                if (id.isValid() && ! engine::detail::projectContainsEntityId (templateProject, id))
                {
                    remap.emplace_back (old, id);
                    return id;
                }
            }
            return engine::EntityId {};   // never in practice; an invalid id fails the project's validation loudly
        };
        const auto lookup = [&remap] (engine::EntityId old) {
            if (! old.isValid())
                return old;
            for (const auto& [from, to] : remap)
                if (from == old)
                    return to;
            return engine::EntityId {};
        };
        const auto freshInserts = [&fresh] (engine::MixerStripState& strip) {
            for (engine::FxInsert& insert : strip.fxChain)
                insert.id = fresh (insert.id);
        };
        const auto rewireInserts = [&lookup] (engine::MixerStripState& strip) {
            for (engine::FxInsert& insert : strip.fxChain)
                insert.sidechainSourceId = lookup (insert.sidechainSourceId);
        };

        engine::Project project = layout;
        project.id = fresh (layout.id);
        for (engine::Track& track : project.tracks)
        {
            track.id = fresh (track.id);
            freshInserts (track.strip);
            for (engine::SendRow& send : track.sends)
                send.id = fresh (send.id);
        }
        for (engine::Bus& bus : project.buses)
        {
            bus.id = fresh (bus.id);
            freshInserts (bus.strip);
            for (engine::SendRow& send : bus.sends)
                send.id = fresh (send.id);
        }
        freshInserts (project.masterStrip);
        for (engine::Marker& marker : project.markers)
            marker.id = fresh (marker.id);

        for (engine::Track& track : project.tracks)
        {
            track.outputBusId = lookup (track.outputBusId);
            for (engine::SendRow& send : track.sends)
                send.busId = lookup (send.busId);
            rewireInserts (track.strip);
        }
        for (engine::Bus& bus : project.buses)
        {
            bus.outputBusId = lookup (bus.outputBusId);
            for (engine::SendRow& send : bus.sends)
                send.busId = lookup (send.busId);
            rewireInserts (bus.strip);
        }
        rewireInserts (project.masterStrip);
        return project;
    }

    [[nodiscard]] std::filesystem::path templatesDirectory() const
    {
        return sessionStateDirectory_.empty() ? std::filesystem::path {} : sessionStateDirectory_ / kTemplatesFolderName;
    }

    // A template's bundle: its name made file-safe by ADR-0058's rule. Empty when there is no name or no folder.
    [[nodiscard]] std::filesystem::path templateBundlePath (const std::string& name) const
    {
        if (name.find_first_not_of (" \t") == std::string::npos || templatesDirectory().empty())
            return {};
        return templatesDirectory() / io::pathFromUtf8 (app::exportSafeName (name) + ".yesdaw");
    }

    // The name a template is listed under (its file's): two typed names can share one, so the replace question
    // names the template it would replace.
    [[nodiscard]] std::string templateListedName (const std::string& name) const
    {
        return io::utf8Text (templateBundlePath (name).stem());
    }

    [[nodiscard]] bool templateExists (const std::string& name) const
    {
        std::error_code error;
        const std::filesystem::path path = templateBundlePath (name);
        return ! path.empty() && std::filesystem::exists (path, error);
    }

    // A template bundle's layout, or why it cannot be used (it does not open, or it holds content).
    [[nodiscard]] static std::optional<engine::Project> readTemplateLayout (const std::filesystem::path& bundle,
                                                                          std::string& reason)
    {
        persistence::ProjectBundleDb db;
        if (const persistence::BundleResult opened = persistence::ProjectBundleDb::openExistingBundle (bundle, db); ! opened.ok())
        {
            reason = opened.message.empty() ? std::string ("it does not open") : opened.message;
            return std::nullopt;
        }
        engine::Project project;
        if (const persistence::BundleResult read = db.readProjectSnapshot (project); ! read.ok())
        {
            reason = read.message.empty() ? std::string ("it cannot be read") : read.message;
            return std::nullopt;
        }
        if (! isTemplateLayout (project))
        {
            reason = "it holds content (clips, audio or automation)";
            return std::nullopt;
        }
        return project;
    }

    [[nodiscard]] std::optional<engine::Project> loadTemplateLayout (const std::string& name, std::string& reason) const
    {
        const std::filesystem::path path = templateBundlePath (name);
        if (path.empty())
        {
            reason = "there is no templates folder";
            return std::nullopt;
        }
        return readTemplateLayout (path, reason);
    }

    // The templates folder as the dialog lists it, by name; a template that cannot be used carries its reason.
    [[nodiscard]] std::vector<UiTemplateInfo> listTemplates() const
    {
        namespace fs = std::filesystem;
        std::vector<UiTemplateInfo> out;
        const fs::path folder = templatesDirectory();
        std::error_code error;
        if (folder.empty() || ! fs::is_directory (folder, error))
            return out;
        for (fs::directory_iterator entry (folder, error), end; ! error && entry != end; entry.increment (error))
        {
            std::error_code status;
            if (entry->path().extension() != ".yesdaw" || ! entry->is_directory (status))
                continue;
            UiTemplateInfo info;
            info.name = io::utf8Text (entry->path().stem());
            std::string reason;
            if (const std::optional<engine::Project> layout = readTemplateLayout (entry->path(), reason))
            {
                info.sampleRateHz = layout->sampleRate.hz;
                if (! layout->tempoMap.empty())
                    info.bpm = layout->tempoMap.front().bpm;
                if (! layout->meterMap.empty())
                {
                    info.meterNumerator = layout->meterMap.front().numerator;
                    info.meterDenominator = layout->meterMap.front().denominator;
                }
            }
            else
            {
                info.refusal = reason;
            }
            out.push_back (std::move (info));
        }
        std::sort (out.begin(), out.end(), [] (const UiTemplateInfo& a, const UiTemplateInfo& b) { return a.name < b.name; });
        return out;
    }

    // `File > Save as Template...` (ADR-0060): the current project's layout as `<templates>/<safe name>.yesdaw`,
    // written whole into a `.partial` sibling and renamed into place. A template of that name is replaced only when
    // `replace` (the shell asks first); the old one is set aside until the new one is in place.
    [[nodiscard]] UiActionDispatchResult saveProjectAsTemplate (const std::string& name, bool replace)
    {
        namespace fs = std::filesystem;
        const UiActionId id = UiActionId::ProjectSaveAsTemplate;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        const fs::path target = templateBundlePath (name);
        if (target.empty())
            return { id, { false, "template name required" }, false };
        std::error_code error;
        fs::create_directories (target.parent_path(), error);
        if (error)
            return { id, { false, "the templates folder could not be created" }, false };
        const bool taken = fs::exists (target, error);
        if (error)
            return { id, { false, "the template could not be inspected" }, false };
        if (taken && ! replace)
            return { id, { false, "a template of that name exists" }, false };

        fs::path partial;
        for (int n = 1; n < 1'000 && partial.empty(); ++n)
        {
            fs::path candidate = target;
            candidate += "." + std::to_string (n) + ".partial";
            if (! fs::exists (candidate, error) && ! error)
                partial = candidate;
        }
        if (partial.empty())
            return { id, { false, "the template could not be written" }, false };
        const auto abandon = [&partial] (const char* reason) {
            std::error_code removed;
            fs::remove_all (partial, removed);
            return reason;
        };
        {
            persistence::ProjectBundleDb db;
            if (! persistence::ProjectBundleDb::openOrCreateBundle (partial, db).ok()
                || ! db.writeProjectSnapshot (makeTemplateLayout (project_)).ok())
                return { id, { false, abandon ("the template could not be written") }, false };
        }   // closed before the rename
        fs::path aside;
        if (taken)
        {
            aside = target;
            aside += ".replaced";
            fs::remove_all (aside, error);
            error.clear();
            fs::rename (target, aside, error);
            if (error)
                return { id, { false, abandon ("the old template could not be replaced") }, false };
        }
        fs::rename (partial, target, error);
        if (error)
        {
            std::error_code restored;
            if (! aside.empty())
                fs::rename (aside, target, restored);
            return { id, { false, abandon (aside.empty() || ! restored ? "the template could not be moved into place"
                                                                       : "the template could not be moved into place; "
                                                                         "the old one is kept beside it as .replaced") }, false };
        }
        if (! aside.empty())
            fs::remove_all (aside, error);
        ++context_.commandDispatchCount;
        return { id, state, true };
    }

    // The adopted device's rate (0 when none), and a rate the shell had the device switch to (ADR-0060).
    [[nodiscard]] double adoptedDeviceSampleRateHz() const noexcept
    {
        return recordingDevice_.selected && recordingDevice_.sampleRate.isValid() ? recordingDevice_.sampleRate.hz : 0.0;
    }
    void noteDeviceSampleRate (double hz)
    {
        if (hz > 0.0)
        {
            recordingDevice_.sampleRate = engine::SampleRate { hz };
            syncRecordingContext();
        }
    }

    // ---- ADR-0056: the browser's per-user records, beside the recent-projects record ----
    static constexpr const char* kRecentAudioRecordFileName = "recent-audio.txt";
    static constexpr const char* kBrowserStateRecordFileName = "browser-state.txt";
    static constexpr std::size_t kRecentAudioLimit = 20;
    static constexpr std::size_t kSessionRecordLineLimit = 4'096;

    // The last audio files imported (any surface, any project), newest first.
    [[nodiscard]] std::vector<std::filesystem::path> recentAudioFiles() const
    {
        std::vector<std::filesystem::path> recents;
        for (const std::string& line : readSessionRecordLines (kRecentAudioRecordFileName))
            if (recents.size() < kRecentAudioLimit)
                recents.push_back (pathFromUtf8Line (line));
        return recents;
    }

    void rememberRecentAudioFile (const std::filesystem::path& path)
    {
        if (sessionStateDirectory_.empty() || path.empty())
            return;
        std::vector<std::filesystem::path> recents = recentAudioFiles();
        std::erase (recents, path);
        recents.insert (recents.begin(), path);
        if (recents.size() > kRecentAudioLimit)
            recents.resize (kRecentAudioLimit);
        std::vector<std::string> lines;
        for (const std::filesystem::path& recent : recents)
        {
            const std::u8string utf8 = recent.u8string();
            lines.emplace_back (reinterpret_cast<const char*> (utf8.data()), utf8.size());
        }
        writeSessionRecordLines (kRecentAudioRecordFileName, lines);
        ++recentAudioRevision_;
    }

    // Moves each time a file is remembered (the browser rebuilds its Recent rows only then).
    [[nodiscard]] std::uint64_t recentAudioRevision() const noexcept { return recentAudioRevision_; }

    // The browser's source ("files", "project" or "recent") and the folder Files shows.
    struct UiBrowserState
    {
        std::string source = "files";
        std::filesystem::path folder;
    };

    [[nodiscard]] UiBrowserState browserState() const
    {
        UiBrowserState state;
        for (const std::string& line : readSessionRecordLines (kBrowserStateRecordFileName))
        {
            if (line.rfind ("source=", 0) == 0)
            {
                const std::string source = line.substr (7);
                if (source == "files" || source == "project" || source == "recent")
                    state.source = source;
            }
            else if (line.rfind ("folder=", 0) == 0)
                state.folder = pathFromUtf8Line (line.substr (7));
        }
        return state;
    }

    void setBrowserState (const UiBrowserState& state)
    {
        const std::u8string folder = state.folder.u8string();
        writeSessionRecordLines (kBrowserStateRecordFileName,
                                 { "source=" + state.source,
                                   "folder=" + std::string (reinterpret_cast<const char*> (folder.data()), folder.size()) });
    }

    [[nodiscard]] static const char* midiCreationReason (MidiCreationStatus status) noexcept
    {
        switch (status)
        {
            case MidiCreationStatus::Ok: return "";
            case MidiCreationStatus::Unsupported: return "unsupported MIDI time base";
            case MidiCreationStatus::InvalidInput: return "invalid MIDI placement";
            case MidiCreationStatus::InvalidClock: return "invalid MIDI timing map";
            case MidiCreationStatus::Overflow: return "MIDI placement exceeds the timeline";
            case MidiCreationStatus::Precision: return "MIDI timing precision unavailable";
            case MidiCreationStatus::CollapsedClipWindow: return "MIDI clip window is empty";
        }
        return "MIDI timing precision unavailable";
    }

    // Physical insertion is resolved against the current Project map when placement is eligible.
    [[nodiscard]] UiActionDispatchResult importMidiFileAt (const std::filesystem::path& sourcePath,
                                                           engine::EntityId targetTrackId,
                                                           std::int64_t insertionFrame, bool allowSelectionChange = true,
                                                           bool reportSuccess = true,
                                                           engine::TimeBase timeBase = engine::TimeBase::TempoLocked)
    {
        const UiActionId id = timeBase == engine::TimeBase::SampleLocked
            ? UiActionId::ProjectImportMidiFixed : UiActionId::ProjectImportMidi;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        if (findTrack (targetTrackId) == nullptr)
            return { id, { false, "no track for the MIDI file" }, false };
        const auto refuseGeometry = [&] (MidiCreationStatus status) {
            const char* reason = midiCreationReason (status);
            reportStatus (std::string ("MIDI import refused (") + reason + "): " + io::utf8Text (sourcePath.filename()), true);
            return UiActionDispatchResult { id, { false, reason }, false };
        };
        std::vector<std::uint8_t> bytes;
        {
            std::ifstream in (sourcePath, std::ios::binary);
            if (! in)
            {
                reportStatus ("MIDI import refused (cannot read): " + io::utf8Text (sourcePath.filename()), true);
                return { id, { false, "MIDI file unreadable" }, false };
            }
            bytes.assign (std::istreambuf_iterator<char> (in), std::istreambuf_iterator<char>());
        }
        interchange::SmfFile file;
        const interchange::SmfStatus parsed = interchange::readSmf (bytes, file);
        if (parsed != interchange::SmfStatus::Ok)
        {
            const char* reason = parsed == interchange::SmfStatus::InvalidHeader ? "not a MIDI file"
                : parsed == interchange::SmfStatus::UnsupportedFormat ? "format 0 / 1 with a PPQ division only"
                : "damaged file";
            reportStatus (std::string ("MIDI import refused (") + reason + "): " + io::utf8Text (sourcePath.filename()), true);
            return { id, { false, "MIDI file refused" }, false };
        }
        const auto musical = interchange::smfSourceTracks (file);
        if (musical.empty())
        {
            reportStatus ("MIDI import refused (no notes): " + io::utf8Text (sourcePath.filename()), true);
            return { id, { false, "MIDI file has no notes" }, false };
        }
        MidiCreationContext geometry;
        auto status = MidiCreationContext::prepare ({ project_.tempoMap.data(), project_.tempoMap.size() },
            { project_.meterMap.data(), project_.meterMap.size() }, project_.sampleRate, insertionFrame, timeBase, geometry);
        if (status != MidiCreationStatus::Ok) return refuseGeometry (status);
        struct TrackGeometry
        {
            MidiCreationSpan clip;
            std::vector<MidiCreationSpan> notes;
            std::vector<engine::Tick> controls;
        };
        std::vector<TrackGeometry> plans;
        plans.reserve (musical.size());
        for (const auto& source : musical)
        {
            TrackGeometry plan;
            engine::Tick contentEnd = 0;
            status = geometry.canonicalSourceEndpoint (source.lastTick, file.ticksPerQuarter, contentEnd);
            if (status == MidiCreationStatus::Ok) status = geometry.importedClip (contentEnd, plan.clip);
            if (status != MidiCreationStatus::Ok) return refuseGeometry (status);
            plan.notes.reserve (source.notes.size());
            for (const auto& note : source.notes)
            {
                MidiCreationSpan span;
                status = geometry.sourceNote (note.start, note.end, file.ticksPerQuarter, span);
                if (status != MidiCreationStatus::Ok) return refuseGeometry (status);
                plan.notes.push_back (span);
            }
            plan.controls.reserve (source.controls.size());
            for (const auto& control : source.controls)
            {
                engine::Tick position = 0;
                status = geometry.sourcePosition (control.tick, file.ticksPerQuarter, position);
                if (status != MidiCreationStatus::Ok) return refuseGeometry (status);
                plan.controls.push_back (position);
            }
            plans.push_back (std::move (plan));
        }
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        std::vector<engine::EntityId> clipIds;
        int tracksAdded = 0;
        for (std::size_t index = 0; index < musical.size(); ++index)
        {
            const auto& source = musical[index];
            const auto& plan = plans[index];
            engine::EntityId trackId = targetTrackId;
            if (index > 0)
            {
                trackId = allocateSessionEntityId (0xB1u, nextProject);
                std::string name = source.name.empty() ? "MIDI " + std::to_string (index + 1) : source.name;
                if (name.size() > engine::ProjectEditCommand::kMaxTrackNameLength)
                    name.resize (engine::ProjectEditCommand::kMaxTrackNameLength);
                if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addTrack (trackId, name)).applied())
                    return { id, { false, "track for the MIDI file refused" }, false };
                if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setTrackInstrument (trackId, engine::TrackInstrumentKind::SimpleSynth)).applied())
                    return { id, { false, "instrument for the MIDI file refused" }, false };
                ++tracksAdded;
            }
            const engine::EntityId midiClipId = allocateSessionEntityId (0xD5u, nextProject);
            if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addMidiClip (
                    midiClipId, trackId, plan.clip.start, plan.clip.length(), timeBase)).applied())
                return { id, { false, "MIDI clip for the file refused" }, false };
            for (std::size_t noteIndex = 0; noteIndex < source.notes.size(); ++noteIndex)
            {
                const auto& note = source.notes[noteIndex];
                const auto& span = plan.notes[noteIndex];
                auto add = engine::ProjectEditCommand::addNote (
                    midiClipId, allocateSessionEntityId (0xB2u, nextProject), span.start, span.length(),
                    note.key, static_cast<double> (note.velocity) / 127.0);
                add.noteChannel = note.channel;
                if (! nextUndo.apply (nextProject, add).applied())
                    return { id, { false, "note from the MIDI file refused" }, false };
            }
            for (std::size_t controlIndex = 0; controlIndex < source.controls.size(); ++controlIndex)
            {
                const auto& control = source.controls[controlIndex];
                engine::MidiControlEvent event;
                event.id = allocateSessionEntityId (0xB3u, nextProject);
                event.tick = plan.controls[controlIndex];
                event.kind = control.kind;
                event.number = control.number;
                event.value = control.value;
                event.channel = control.channel;
                if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addMidiControlEvent (midiClipId, event)).applied())
                    return { id, { false, "control point from the MIDI file refused" }, false };
            }
            clipIds.push_back (midiClipId);
        }
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "MIDI import did not persist" }, false };
        if (allowSelectionChange)
        {
            selectedMidiClipId_ = clipIds.front();
            selectedMidiNoteId_ = {};
            selectedMidiNoteIds_.clear();
            selectedTimelineClipIds_ = clipIds;
            selectedTimelineClipId_ = clipIds.front();
            context_.timelineClipSelected = true;
            context_.midiClipSelected = true;
            context_.midiNoteSelected = false;
        }
        syncProjectEditContext();
        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        ++context_.midiImportCount;
        if (reportSuccess)
        {
            const double fileBpm = [&] {
                for (const auto& track : file.tracks)
                    for (const auto& event : track.events)
                        if (event.kind == interchange::SmfEventKind::Tempo && event.tempoMicrosPerQuarter > 0)
                            return 60000000.0 / static_cast<double> (event.tempoMicrosPerQuarter);
                return 120.0;
            }();
            char tempo[32];
            std::snprintf (tempo, sizeof (tempo), "%.1f", fileBpm);
            reportStatus ("Imported " + std::to_string (clipIds.size()) + (clipIds.size() == 1u ? " MIDI clip" : " MIDI clips")
                              + (tracksAdded > 0 ? " on " + std::to_string (tracksAdded + 1) + " tracks" : "")
                              + " from " + io::utf8Text (sourcePath.filename()) + " (file tempo " + tempo + " BPM, placed at the project tempo)",
                          false);
        }
        return { id, state, true };
    }

    // Export the arrangement's selected MIDI Clips, else all MIDI Clips, at canonical PPQ.
    // The pure writer expands native occurrences and maps, refusing before the file is opened.
    [[nodiscard]] UiActionDispatchResult exportMidiFile (const std::filesystem::path& destinationPath)
    {
        const UiActionId id = UiActionId::ProjectExportMidi;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        std::vector<engine::EntityId> clips;
        for (const engine::EntityId clipId : selectedTimelineClipIds_)
            if (findMidiClip (clipId) != nullptr)
                clips.push_back (clipId);
        const bool wholeProject = clips.empty();
        if (wholeProject)
            for (const engine::MidiClip& clip : project_.midiClips)
                clips.push_back (clip.id);
        if (clips.empty())
        {
            reportStatus ("MIDI export: no MIDI clips to export", true);
            return { id, { false, "no MIDI clips" }, false };
        }

        const auto result = interchange::projectSmfBytes (
            project_, clips, bundlePath_.empty() ? "YES DAW" : yesdaw::io::utf8Text (bundlePath_.stem()));
        if (result.status == interchange::ProjectSmfStatus::NoUnmutedClips)
        {
            reportStatus ("MIDI export: every chosen MIDI clip is muted", true);
            return { id, { false, "only muted MIDI clips" }, false };
        }

        if (result.status != interchange::ProjectSmfStatus::Ok)
        {
            const char* reason = "invalid arrangement";
            switch (result.status)
            {
                case interchange::ProjectSmfStatus::UnsupportedMeter: reason = "unsupported meter"; break;
                case interchange::ProjectSmfStatus::NumericPrecision: reason = "timing precision"; break;
                case interchange::ProjectSmfStatus::ResourceLimit: reason = "resource limit"; break;
                case interchange::ProjectSmfStatus::FileLimit: reason = "file-format limit"; break;
                case interchange::ProjectSmfStatus::InvalidInput:
                case interchange::ProjectSmfStatus::NoUnmutedClips:
                case interchange::ProjectSmfStatus::Ok: break;
            }
            reportStatus ("MIDI export refused (" + std::string (reason) + "): " + yesdaw::io::utf8Text (destinationPath.filename()), true);
            return { id, { false, reason }, false };
        }
        const auto& bytes = result.bytes;
        {
            std::ofstream out (destinationPath, std::ios::binary | std::ios::trunc);
            if (! out || ! out.write (reinterpret_cast<const char*> (bytes.data()), static_cast<std::streamsize> (bytes.size())))
            {
                reportStatus ("MIDI export failed (cannot write): " + yesdaw::io::utf8Text (destinationPath.filename()), true);
                return { id, { false, "MIDI file unwritable" }, false };
            }
        }
        ++context_.commandDispatchCount;
        ++context_.midiExportCount;
        reportStatus ("Exported " + std::to_string (result.exportedClips) + (result.exportedClips == 1u ? " MIDI clip" : " MIDI clips")
                          + (wholeProject ? " (whole project)" : " (selection)") + " to " + yesdaw::io::utf8Text (destinationPath.filename()),
                      false);
        return { id, state, true };
    }

    [[nodiscard]] UiAppRecordResult recordDeterministicTestAudioTake (
        std::optional<engine::Tick> deferredTimelineStart = std::nullopt,
        bool servicingCountIn = false)
    {
        UiAppRecordResult result;
        syncRecordingContext();

        const UiActionId id = UiActionId::TransportRecord;
        result.actionState = registry_.stateFor (id, context_);
        if (! result.actionState.enabled)
        {
            result.status = UiAppRecordStatus::PreconditionsNotMet;
            return result;
        }

        if (! servicingCountIn && context_.recordCountInActive)
        {
            cancelRecordingCountIn();
            ++context_.commandDispatchCount;
            ++context_.recordingCommandCount;
            return result;
        }

        if (! servicingCountIn && context_.isRecording)
        {
            context_.isRecording = false;
            ++context_.commandDispatchCount;
            ++context_.recordingCommandCount;
            return result;
        }

        if (! servicingCountIn && context_.recordCountInEnabled)
        {
            auto prepared = prepareRecordingCountIn();
            if (prepared == nullptr || ! beginRecordingCountIn (std::move (prepared), true))
            {
                result.status = UiAppRecordStatus::PreconditionsNotMet;
                return result;
            }

            ++context_.commandDispatchCount;
            ++context_.recordingCommandCount;
            return result;
        }

        UiDecodedAsset decoded = makeDeterministicRecordedAudio();

        // The canonical Asset/Clip/Take persistence runs through the SHARED control-side service
        // (app::commitRecordedAudioTake) — the same code path the packaged hardware recording
        // checker uses (H17 U4 / KTD7). This model only decorates the commit with its paired
        // synthetic MIDI take and then adopts the committed project into playback + UI state.
        app::RecordedAudioTakeRequest request;
        request.sampleRate = decoded.sampleRate;
        request.frames = decoded.frames;
        request.channels = decoded.channels;
        request.interleavedSamples = decoded.interleaved();
        request.targetTrackId = primaryArmedInput().trackId;
        request.timelineStart = deferredTimelineStart;
        request.deviceStableId = recordingDevice_.stableDeviceId;
        request.inputChannel = primaryArmedInput().inputChannel;
        request.takeOrdinal = nextRecordingTakeOrdinal (primaryArmedInput().trackId);
        request.monitoringPolicy = engineMonitoringPolicyForUi (context_.selectedRecordingMonitoringPolicy);

        UiRecordedMidiTake placedMidiTake;
        app::RecordedTakeCommitResult commit = app::commitRecordedAudioTake (
            bundleDb_,
            project_,
            request,
            [this] (std::uint8_t seedByte, const engine::Project& project)
            { return allocateSessionEntityId (seedByte, project); },
            [this] (engine::Project& project) -> engine::Track&
            { return ensureDefaultAudioTrack (project); },
            [this, &placedMidiTake, &request] (engine::Project& nextProject)
            { placedMidiTake = appendDeterministicMidiTake (nextProject, request.inputChannel); });

        result.importResult.bundleResult = commit.bundleResult;
        switch (commit.status)
        {
            case app::RecordedTakeCommitStatus::Ok:
                break;
            case app::RecordedTakeCommitStatus::SourceWriteFailed:
                result.importResult.status = UiAppImportStatus::InvalidDecodedAudio;
                result.status = UiAppRecordStatus::SourceWriteFailed;
                return result;
            case app::RecordedTakeCommitStatus::AssetImportFailed:
                result.importResult.status = UiAppImportStatus::AssetImportFailed;
                result.status = UiAppRecordStatus::AssetImportFailed;
                return result;
            case app::RecordedTakeCommitStatus::ProjectWriteFailed:
                result.importResult.status = UiAppImportStatus::ProjectWriteFailed;
                result.status = UiAppRecordStatus::ProjectWriteFailed;
                return result;
            case app::RecordedTakeCommitStatus::NoBundleOpen:
                result.importResult.status = UiAppImportStatus::NoBundleOpen;
                result.status = UiAppRecordStatus::PreconditionsNotMet;
                return result;
            case app::RecordedTakeCommitStatus::InvalidDecodedAudio:
            case app::RecordedTakeCommitStatus::InvalidProjectIndirection:
                result.importResult.status = UiAppImportStatus::InvalidDecodedAudio;
                result.status = UiAppRecordStatus::PreconditionsNotMet;
                return result;
        }

        // Adopt the committed project: rebuild playback over the new decoded set, then swap.
        decoded.assetId = commit.importedAsset.id;
        std::vector<UiDecodedAsset> nextDecoded = decodedAssets_;
        upsertDecodedAsset (nextDecoded, std::move (decoded));

        std::vector<engine::DecodedAssetAudio> decodedViews = makeDecodedViews (nextDecoded);
        std::optional<engine::Project> engineStorage;   // ADR-0055: cross-rate windows in view frames
        engine::PlaybackEngine::Result built = engine::PlaybackEngine::create (
            engineProjectFor (commit.project, engineStorage),
            std::span<const engine::DecodedAssetAudio> (decodedViews.data(), decodedViews.size()),
            playbackBuildOptions());

        result.importResult.playbackStatus = built.status;
        result.importResult.projectError = built.projectError;
        result.importResult.mixerError = built.mixerError;
        if (! built.ok())
        {
            result.importResult.status = UiAppImportStatus::PlaybackBuildFailed;
            result.status = UiAppRecordStatus::PlaybackBuildFailed;
            return result;
        }

        (void) built.engine->stop();
        drainTransport (*built.engine);

        project_ = std::move (commit.project);
        decodedAssets_ = std::move (nextDecoded);
        decodedAssetViews_ = makeDecodedViews (decodedAssets_);
        replacePlayback (std::move (built.engine));
        ++editSerial_;   // a committed recording is an edit since the last explicit Save (B37)
        context_.projectLoaded = true;
        selectedTimelineClipIds_.assign (1, commit.clipId);
        selectedTimelineClipId_ = commit.clipId;
        context_.timelineClipSelected = true;
        if (placedMidiTake.midiClipId.isValid())
            selectedMidiClipId_ = placedMidiTake.midiClipId;
        // R8: the deterministic-take twin of the real commit's law — the clear is real.
        undo_ = engine::ProjectUndoStack {};
        syncProjectEditContext();
        resetContextForFreshPlayback();

        pendingAudioPlacement_ = {
            commit.importedAsset.id,
            commit.clipId,
            commit.trackId,
            commit.takeId,
            commit.timelineStart,
            commit.importedAsset.frames,
            commit.importedAsset.channels
        };
        pendingMidiPlacement_ = placedMidiTake;
        enqueueWaveformBuildsForDecodedAssets();
        result.importResult.status = UiAppImportStatus::Ok;

        lastRecordedAudioTake_ = pendingAudioPlacement_;
        lastRecordedMidiTake_ = pendingMidiPlacement_;
        result.take = lastRecordedAudioTake_;
        result.midiTake = lastRecordedMidiTake_;
        context_.isRecording = true;
        if (! servicingCountIn)
        {
            ++context_.commandDispatchCount;
            ++context_.recordingCommandCount;
        }
        syncRecordingContext();
        return result;
    }

private:
    // The paired synthetic MIDI take the H13 recording skeleton places next to a recorded audio
    // take. UI-model-only scaffolding: it rides the shared commit's decoration hook and is never
    // part of the canonical recorded-audio service (the packaged checker must not produce it).
    // E34: place the session's captured MIDI as a real MidiClip on the take's track — device
    // frames map through the SAME recording window as the audio (compensated, punch/loop
    // aware), notes clip-relative.
    // M12: this runs once per CYCLE of a loop capture, beside that cycle's own audio take —
    // only the notes whose mapped H5 take ordinal IS this cycle's land here.
    [[nodiscard]] UiRecordedMidiTake appendCapturedMidiTake (engine::Project& nextProject,
                                                             std::uint32_t cycleOrdinal)
    {
        const engine::Clip& clip = nextProject.clips.back();

        engine::MidiClip midiClip;
        midiClip.id = allocateSessionEntityId (0xE1u, nextProject);
        midiClip.trackId = clip.trackId;
        midiClip.timelineStart = clip.timelineStart;
        midiClip.timelineLength = clip.timelineLength;
        midiClip.timeBase = engine::TimeBase::SampleLocked;

        std::uint8_t noteSeed = 0xE2u;
        for (const UiCapturedMidiEvent& event : capturedMidi_)
        {
            std::int64_t timelineFrame = 0;
            std::uint32_t takeOrdinal = 0;
            if (! engine::mapDeviceInputFrameToRecordingFrame (
                    captureSlots_[0].config, event.deviceInputFrame, timelineFrame, takeOrdinal)
                || takeOrdinal != cycleOrdinal
                || timelineFrame < clip.timelineStart
                || timelineFrame >= clip.timelineStart + clip.timelineLength)
                continue;

            engine::Note note;
            note.id = allocateSessionEntityId (noteSeed++, nextProject);
            note.startTick = timelineFrame - clip.timelineStart;
            note.lengthTicks = std::min<engine::Tick> (
                static_cast<engine::Tick> (event.lengthFrames),
                clip.timelineLength - note.startTick);
            note.key = event.note;
            note.pitchNote = static_cast<double> (event.note);
            note.normalizedVelocity = static_cast<double> (event.normalizedVelocity);
            note.portIndex = 0;
            note.channel = static_cast<std::int16_t> (primaryArmedInput().inputChannel);
            midiClip.notes.push_back (note);
        }

        if (midiClip.notes.empty())
            return {};

        const UiRecordedMidiTake placed {
            midiClip.id,
            clip.trackId,
            midiClip.timelineStart,
            midiClip.timelineLength,
            midiClip.notes.size()
        };
        nextProject.midiClips.push_back (std::move (midiClip));
        return placed;
    }

    [[nodiscard]] UiRecordedMidiTake appendDeterministicMidiTake (engine::Project& nextProject,
                                                                  std::uint16_t inputChannel)
    {
        const engine::Clip& clip = nextProject.clips.back();
        const engine::EntityId placedTrackId = clip.trackId;

        engine::MidiClip midiClip;
        midiClip.id = allocateSessionEntityId (0xD1u, nextProject);
        midiClip.trackId = placedTrackId;
        midiClip.timelineStart = clip.timelineStart;
        midiClip.timelineLength = clip.timelineLength;
        midiClip.timeBase = engine::TimeBase::SampleLocked;

        engine::Note noteA;
        noteA.id = allocateSessionEntityId (0xD2u, nextProject);
        noteA.startTick = 32;
        noteA.lengthTicks = 48;
        noteA.key = 60;
        noteA.pitchNote = 60.0;
        noteA.normalizedVelocity = 0.75;
        noteA.portIndex = 0;
        noteA.channel = static_cast<std::int16_t> (inputChannel);

        engine::Note noteB;
        noteB.id = allocateSessionEntityId (0xD3u, nextProject);
        noteB.startTick = 128;
        noteB.lengthTicks = 64;
        noteB.key = 67;
        noteB.pitchNote = 67.0;
        noteB.normalizedVelocity = 0.5;
        noteB.portIndex = 0;
        noteB.channel = static_cast<std::int16_t> (inputChannel);

        midiClip.notes.push_back (noteA);
        midiClip.notes.push_back (noteB);
        const UiRecordedMidiTake placed {
            midiClip.id,
            placedTrackId,
            midiClip.timelineStart,
            midiClip.timelineLength,
            midiClip.notes.size()
        };
        nextProject.midiClips.push_back (std::move (midiClip));
        return placed;
    }

    [[nodiscard]] UiAppImportResult addAudioAssetClipFromSource (const std::filesystem::path& sourcePath,
                                                                 UiDecodedAsset decoded,
                                                                 std::optional<engine::EntityId> targetTrackId,
                                                                 std::uint8_t assetSeed,
                                                                 std::uint8_t clipSeed,
                                                                 std::optional<engine::Tick> timelineStart = std::nullopt)
    {
        UiAppImportResult result;

        // R7: every import refusal/failure reports its reason here in the model, so the
        // Ctrl+I, drop, and track-targeted paths all paint the same precise fact (the shell
        // reports only decoder refusals the model never sees).
        if (! bundleDb_.isOpen())
        {
            reportStatus ("Import failed: no project is open", true);
            result.status = UiAppImportStatus::NoBundleOpen;
            return result;
        }

        if (! decodedAudioIsValid (decoded))
        {
            reportStatus ("Import refused: " + yesdaw::io::utf8Text (sourcePath.filename())
                              + " is not usable audio",
                          true);
            result.status = UiAppImportStatus::InvalidDecodedAudio;
            return result;
        }

        if (! io::importSampleRateSupported (decoded.sampleRate.hz))   // ADR-0055: any rate 8 kHz..384 kHz
        {
            reportStatus ("Import refused: " + yesdaw::io::utf8Text (sourcePath.filename()) + ": unsupported sample rate ("
                              + std::to_string (static_cast<long long> (decoded.sampleRate.hz)) + " Hz)",
                          true);
            result.status = UiAppImportStatus::SampleRateMismatch;
            return result;
        }

        const engine::EntityId requestedAssetId = allocateSessionEntityId (assetSeed);
        engine::Asset imported;
        const persistence::AssetImportRequest request {
            sourcePath,
            requestedAssetId,
            decoded.frames,
            decoded.sampleRate,
            decoded.channels
        };

        result.bundleResult = bundleDb_.importAssetBytes (request, imported);
        if (! result.bundleResult.ok())
        {
            reportStatus ("Import failed: could not copy " + yesdaw::io::utf8Text (sourcePath.filename())
                              + " into the project bundle",
                          true);
            result.status = UiAppImportStatus::AssetImportFailed;
            return result;
        }

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (nextProject.findAsset (imported.id) == nullptr)
            nextProject.assets.push_back (imported);

        engine::Track* targetTrack = nullptr;
        if (targetTrackId && targetTrackId->isValid())
        {
            for (engine::Track& track : nextProject.tracks)
                if (track.id == *targetTrackId)
                    targetTrack = &track;
        }

        if (targetTrack == nullptr)
            targetTrack = &ensureDefaultAudioTrack (nextProject);

        const engine::EntityId placedTrackId = targetTrack->id;

        engine::Clip clip;
        clip.id = allocateSessionEntityId (clipSeed, nextProject);
        clip.assetId = imported.id;
        clip.trackId = placedTrackId;
        // Import lands at the PLAYHEAD (usable-DAW P1), the Pro Tools insertion-point model; the
        // playhead starts at zero, so a fresh project's first import still begins the timeline.
        // M10: a dropped file starts where it was DROPPED; every other import keeps the historical
        // playhead law.
        clip.timelineStart = timelineStart.has_value()
            ? std::max<engine::Tick> (0, *timelineStart)
            : static_cast<engine::Tick> (std::max<std::int64_t> (0, context_.playheadFrame));
        // ADR-0055: the timeline span is the source at the project rate (the source window stays in Asset frames).
        clip.timelineLength = engine::timelineLengthForSource (
            decoded.frames, engine::rateRatio (decoded.sampleRate.hz, project_.sampleRate.hz));
        clip.srcOffset = 0;
        clip.srcLen = decoded.frames;
        clip.gain = 1.0f;
        clip.fadeIn = 0;
        clip.fadeOut = 0;
        clip.timeBase = engine::TimeBase::SampleLocked;
        clip.name = clipNameForFile (sourcePath);   // the layout pass, step 1

        // R8: the CLIP is the undoable act. The asset row (and any auto-created default
        // track) stays outside the transaction, like the asset file in the bundle — inert
        // without the clip — so undo removes the IMPORT and never an older edit.
        const engine::ProjectEditApplyResult applied =
            nextUndo.apply (nextProject, engine::ProjectEditCommand::addClip (clip));
        if (! applied.applied() || ! nextProject.hasValidAssetClipIndirection())
        {
            reportStatus ("Import failed: " + yesdaw::io::utf8Text (sourcePath.filename())
                              + " produced an invalid project",
                          true);
            result.status = UiAppImportStatus::InvalidDecodedAudio;
            return result;
        }

        decoded.assetId = imported.id;
        std::vector<UiDecodedAsset> previousDecoded = decodedAssets_;
        upsertDecodedAsset (decodedAssets_, std::move (decoded));

        // R8: the swap rides the one shared adoption law — snapshot write, engine rebuild,
        // undo publication, and R2's transport preservation, exactly like every other edit.
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
        {
            decodedAssets_ = std::move (previousDecoded);
            reportStatus ("Import failed: the project could not be saved or rebuilt", true);
            result.status = UiAppImportStatus::ProjectWriteFailed;
            return result;
        }

        context_.projectLoaded = true;
        selectedTimelineClipIds_.assign (1, clip.id);
        selectedTimelineClipId_ = clip.id;
        context_.timelineClipSelected = true;
        rememberRecentAudioFile (sourcePath);   // ADR-0056: the browser's Recent

        pendingAudioPlacement_ = {
            imported.id,
            clip.id,
            placedTrackId,
            engine::EntityId {},
            clip.timelineStart,
            imported.frames,
            imported.channels
        };
        pendingMidiPlacement_ = {};
        enqueueWaveformBuildsForDecodedAssets();

        result.status = UiAppImportStatus::Ok;
        return result;
    }

public:
    [[nodiscard]] std::vector<float> renderPlaybackFrames (std::uint64_t frames, int blockSize)
    {
        if (playback_ == nullptr || frames == 0 || blockSize <= 0)
            return {};

        // The engine's processBlock contract caps numFrames at its build-time maxBlockSize;
        // render in engine-sized chunks when the caller asks for more.
        blockSize = std::min (blockSize, playback_->maxBlockSize());
        if (blockSize <= 0)
            return {};

        const int channels = static_cast<int> (playback_->channels());
        if (channels <= 0)
            return {};

        std::vector<float> interleaved (
            static_cast<std::size_t> (frames) * static_cast<std::size_t> (channels),
            0.0f);
        std::vector<float> channelStorage (
            static_cast<std::size_t> (channels) * static_cast<std::size_t> (blockSize),
            0.0f);
        std::vector<float*> channelPtrs (static_cast<std::size_t> (channels), nullptr);

        std::uint64_t offset = 0;
        while (offset < frames)
        {
            const int n = static_cast<int> (std::min<std::uint64_t> (
                frames - offset,
                static_cast<std::uint64_t> (blockSize)));

            for (int channel = 0; channel < channels; ++channel)
                channelPtrs[static_cast<std::size_t> (channel)] =
                    channelStorage.data() + static_cast<std::size_t> (channel) * static_cast<std::size_t> (blockSize);

            playback_->processBlock (channelPtrs.data(), channels, n);
            // G0.5: this synchronous drain IS the control thread, so run the janitor per block as
            // the UI tick does — the runtime's retirement queue (64 slots) would otherwise fill
            // after 64 live schedule swaps and defer every later command to a reclaim that never
            // comes inside one render.
            (void) playback_->reclaim();

            for (int frame = 0; frame < n; ++frame)
            {
                const std::size_t outFrame = static_cast<std::size_t> (offset) + static_cast<std::size_t> (frame);
                for (int channel = 0; channel < channels; ++channel)
                    interleaved[outFrame * static_cast<std::size_t> (channels) + static_cast<std::size_t> (channel)] =
                        channelPtrs[static_cast<std::size_t> (channel)][frame];
            }

            offset += static_cast<std::uint64_t> (n);
            serviceRecordingCountIn();
        }

        (void) playback_->reclaim();
        syncContextFromPlayback();
        return interleaved;
    }

    [[nodiscard]] bool selectTimelineClip (engine::EntityId clipId) noexcept
    {
        if (! timelineEntityExists (clipId))
        {
            clearTimelineClipSelection();
            return false;
        }

        selectedTimelineClipIds_.assign (1, clipId);
        selectedTimelineClipId_ = clipId;
        context_.timelineClipSelected = true;
        context_.activePanel = UiPanel::Timeline;
        followMidiClipSelection (clipId);
        return true;
    }

    // G3.5: a MIDI clip picked in the arrangement is also THE MIDI clip — the CLIP tab's rows and
    // the roll follow it (the note selection belongs to the previous clip and clears).
    void followMidiClipSelection (engine::EntityId clipId) noexcept
    {
        if (findMidiClip (clipId) == nullptr || clipId == selectedMidiClipId_)
            return;
        selectedMidiClipId_ = clipId;
        selectedMidiNoteId_ = {};
        selectedMidiNoteIds_.clear();
        context_.midiClipSelected = true;
        context_.midiNoteSelected = false;
    }

    [[nodiscard]] bool selectTimelineClipForGesture (engine::EntityId clipId, bool toggle) noexcept
    {
        if (! timelineEntityExists (clipId))
            return false;
        followMidiClipSelection (clipId);

        const auto selected = std::find (selectedTimelineClipIds_.begin(), selectedTimelineClipIds_.end(), clipId);
        if (toggle)
        {
            if (selected == selectedTimelineClipIds_.end())
            {
                selectedTimelineClipIds_.push_back (clipId);
                selectedTimelineClipId_ = clipId;
            }
            else
            {
                selectedTimelineClipIds_.erase (selected);
                selectedTimelineClipId_ = selectedTimelineClipIds_.empty()
                    ? engine::EntityId {}
                    : selectedTimelineClipIds_.back();
            }
        }
        else if (selected == selectedTimelineClipIds_.end())
        {
            selectedTimelineClipIds_.assign (1, clipId);
            selectedTimelineClipId_ = clipId;
        }
        else
        {
            selectedTimelineClipId_ = clipId;
        }

        context_.timelineClipSelected = ! selectedTimelineClipIds_.empty();
        context_.activePanel = UiPanel::Timeline;
        return true;
    }

    [[nodiscard]] bool selectTimelineClips (std::span<const engine::EntityId> clipIds) noexcept
    {
        std::vector<engine::EntityId> nextSelection;
        nextSelection.reserve (clipIds.size());
        for (engine::EntityId clipId : clipIds)
        {
            if (! timelineEntityExists (clipId))
                return false;
            if (std::find (nextSelection.begin(), nextSelection.end(), clipId) == nextSelection.end())
                nextSelection.push_back (clipId);
        }

        selectedTimelineClipIds_ = std::move (nextSelection);
        selectedTimelineClipId_ = selectedTimelineClipIds_.empty()
            ? engine::EntityId {}
            : selectedTimelineClipIds_.back();
        context_.timelineClipSelected = ! selectedTimelineClipIds_.empty();
        context_.activePanel = UiPanel::Timeline;
        return true;
    }

    void clearTimelineClipSelection() noexcept
    {
        selectedTimelineClipIds_.clear();
        selectedTimelineClipId_ = {};
        context_.timelineClipSelected = false;
        if (context_.activePanel != UiPanel::PianoRoll)
            context_.activePanel = UiPanel::Timeline;
    }

    [[nodiscard]] UiActionDispatchResult selectAllTimelineClipsOnSelectedTrack()
    {
        const UiActionId id = UiActionId::TimelineClipSelectAllTrack;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const int trackIndex = selectedMixerTrackStripIndex();
        if (trackIndex < 0 || trackIndex >= static_cast<int> (project_.tracks.size()))
            return { id, { false, "no selected track" }, false };

        const engine::EntityId trackId = project_.tracks[static_cast<std::size_t> (trackIndex)].id;
        selectedTimelineClipIds_.clear();
        for (const engine::Clip& clip : project_.clips)
            if (clip.trackId == trackId)
                selectedTimelineClipIds_.push_back (clip.id);
        for (const engine::MidiClip& midiClip : project_.midiClips)
            if (midiClip.trackId == trackId)
                selectedTimelineClipIds_.push_back (midiClip.id);

        selectedTimelineClipId_ = selectedTimelineClipIds_.empty()
            ? engine::EntityId {}
            : selectedTimelineClipIds_.back();
        context_.timelineClipSelected = ! selectedTimelineClipIds_.empty();
        context_.activePanel = UiPanel::Timeline;
        ++context_.commandDispatchCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult selectAllTimelineClipsInProject()
    {
        const UiActionId id = UiActionId::TimelineClipSelectAllProject;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        selectedTimelineClipIds_.clear();
        selectedTimelineClipIds_.reserve (project_.clips.size() + project_.midiClips.size());
        for (const engine::Clip& clip : project_.clips)
            selectedTimelineClipIds_.push_back (clip.id);
        for (const engine::MidiClip& midiClip : project_.midiClips)
            selectedTimelineClipIds_.push_back (midiClip.id);

        selectedTimelineClipId_ = selectedTimelineClipIds_.empty()
            ? engine::EntityId {}
            : selectedTimelineClipIds_.back();
        context_.timelineClipSelected = ! selectedTimelineClipIds_.empty();
        context_.activePanel = UiPanel::Timeline;
        ++context_.commandDispatchCount;
        return { id, state, true };
    }

    // E9: the piano roll follows the timeline — a double-clicked MIDI clip becomes ITS clip.
    [[nodiscard]] bool openPianoRollOnMidiClip (engine::EntityId midiClipId) noexcept
    {
        if (findMidiClip (midiClipId) == nullptr)
            return false;

        selectedMidiClipId_ = midiClipId;
        selectedMidiNoteId_ = {};
        selectedMidiNoteIds_.clear();
        showPianoRollTab();
        syncProjectEditContext();
        return true;
    }

    [[nodiscard]] bool selectFirstMidiClip() noexcept
    {
        if (! context_.projectLoaded || project_.midiClips.empty())
        {
            selectedMidiClipId_ = {};
            selectedMidiNoteId_ = {};
            syncProjectEditContext();
            return false;
        }

        if (findMidiClip (selectedMidiClipId_) == nullptr)
        {
            selectedMidiClipId_ = project_.midiClips.front().id;
            selectedMidiNoteId_ = {};
        }

        showPianoRollTab();
        syncProjectEditContext();
        return true;
    }

    [[nodiscard]] UiActionDispatchResult selectPianoRollNote (engine::EntityId midiClipId,
                                                              engine::EntityId noteId) noexcept
    {
        const UiActionId id = UiActionId::PianoRollNoteSelect;
        if (! midiClipId.isValid() || ! noteId.isValid())
            return { id, { false, "invalid piano roll selection" }, false };

        const engine::MidiClip* const midiClip = findMidiClip (midiClipId);
        if (midiClip == nullptr)
            return { id, { false, "MIDI clip missing" }, false };

        selectedMidiClipId_ = midiClipId;
        selectedMidiNoteId_ = {};
        showPianoRollTab();
        syncProjectEditContext();

        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (findNote (*midiClip, noteId) == nullptr)
            return { id, { false, "MIDI note missing" }, false };

        selectedMidiNoteId_ = noteId;
        selectedMidiNoteIds_.assign (1, noteId);
        syncProjectEditContext();
        ++context_.commandDispatchCount;
        return { id, state, true };
    }

    // Select every Note in the selected MIDI Clip (B34); the first Note becomes the primary so
    // single-note edit paths stay valid.
    [[nodiscard]] bool selectAllPianoRollNotes() noexcept
    {
        const engine::MidiClip* const midiClip = findMidiClip (selectedMidiClipId_);
        if (midiClip == nullptr || midiClip->notes.empty())
            return false;

        selectedMidiNoteIds_.clear();
        for (const engine::Note& note : midiClip->notes)
            selectedMidiNoteIds_.push_back (note.id);
        selectedMidiNoteId_ = midiClip->notes.front().id;
        showPianoRollTab();
        syncProjectEditContext();
        ++context_.commandDispatchCount;
        return true;
    }

    [[nodiscard]] std::span<const engine::EntityId> selectedMidiNoteIds() const noexcept
    {
        return { selectedMidiNoteIds_.data(), selectedMidiNoteIds_.size() };
    }

    // Piano-roll selection tools (E11): Shift+click toggles a note in the multi-selection, the
    // Pointer marquee replaces it, and a Pointer empty click clears it.
    [[nodiscard]] bool togglePianoRollNoteSelection (engine::EntityId midiClipId,
                                                     engine::EntityId noteId) noexcept
    {
        const engine::MidiClip* const midiClip = findMidiClip (midiClipId);
        if (midiClip == nullptr || findNote (*midiClip, noteId) == nullptr)
            return false;

        selectedMidiClipId_ = midiClipId;
        const auto selected = std::find (selectedMidiNoteIds_.begin(), selectedMidiNoteIds_.end(), noteId);
        if (selected == selectedMidiNoteIds_.end())
        {
            selectedMidiNoteIds_.push_back (noteId);
            selectedMidiNoteId_ = noteId;
        }
        else
        {
            selectedMidiNoteIds_.erase (selected);
            selectedMidiNoteId_ = selectedMidiNoteIds_.empty()
                ? engine::EntityId {}
                : selectedMidiNoteIds_.back();
        }
        showPianoRollTab();
        syncProjectEditContext();
        ++context_.commandDispatchCount;
        return true;
    }

    [[nodiscard]] bool selectPianoRollNotes (std::span<const engine::EntityId> noteIds) noexcept
    {
        const engine::MidiClip* const midiClip = findMidiClip (selectedMidiClipId_);
        if (midiClip == nullptr)
            return false;

        std::vector<engine::EntityId> nextSelection;
        nextSelection.reserve (noteIds.size());
        for (engine::EntityId noteId : noteIds)
        {
            if (findNote (*midiClip, noteId) == nullptr)
                return false;
            if (std::find (nextSelection.begin(), nextSelection.end(), noteId) == nextSelection.end())
                nextSelection.push_back (noteId);
        }

        selectedMidiNoteIds_ = std::move (nextSelection);
        selectedMidiNoteId_ = selectedMidiNoteIds_.empty()
            ? engine::EntityId {}
            : selectedMidiNoteIds_.back();
        showPianoRollTab();
        syncProjectEditContext();
        ++context_.commandDispatchCount;
        return true;
    }

    void clearPianoRollNoteSelection() noexcept
    {
        selectedMidiNoteId_ = {};
        selectedMidiNoteIds_.clear();
        syncProjectEditContext();
    }

    // E12: a plain press on an ALREADY-SELECTED note keeps the group for the drag (the timeline
    // gesture law); an unselected note collapses the selection to itself.
    [[nodiscard]] bool selectPianoRollNoteForGesture (engine::EntityId midiClipId,
                                                      engine::EntityId noteId) noexcept
    {
        const engine::MidiClip* const midiClip = findMidiClip (midiClipId);
        if (midiClip == nullptr || findNote (*midiClip, noteId) == nullptr)
            return false;

        selectedMidiClipId_ = midiClipId;
        if (std::find (selectedMidiNoteIds_.begin(), selectedMidiNoteIds_.end(), noteId)
            == selectedMidiNoteIds_.end())
        {
            selectedMidiNoteIds_.assign (1, noteId);
        }
        selectedMidiNoteId_ = noteId;
        showPianoRollTab();
        syncProjectEditContext();
        return true;
    }

    // E12: move the WHOLE note selection by a tick and key delta as one undo transaction; any
    // member leaving the clip window or the 0-127 key range refuses the whole group.
    [[nodiscard]] UiActionDispatchResult moveSelectedPianoRollNotesBy (engine::Tick tickDelta, int keyDelta)
    {
        const UiActionId id = UiActionId::PianoRollNoteMove;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const engine::MidiClip* const midiClip = findMidiClip (selectedMidiClipId_);
        if (midiClip == nullptr || (tickDelta == 0 && keyDelta == 0))
            return { id, { false, "note move needs a selection and a real delta" }, false };

        const std::vector<engine::EntityId> targets = selectedMidiNoteIds_.empty()
            ? std::vector<engine::EntityId> { selectedMidiNoteId_ }
            : selectedMidiNoteIds_;
        for (engine::EntityId noteId : targets)
        {
            const engine::Note* const note = findNote (*midiClip, noteId);
            if (note == nullptr)
                return { id, { false, "MIDI note missing" }, false };
            const engine::Tick nextStart = note->startTick + tickDelta;
            const int nextKey = static_cast<int> (note->key) + keyDelta;
            if (nextStart < 0
                || nextStart + note->lengthTicks > midiClip->timelineLength
                || nextKey < 0 || nextKey > 127)
                return { id, { false, "note move would leave the clip" }, false };
        }

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        for (engine::EntityId noteId : targets)
        {
            const engine::Note* const note = findNote (*midiClip, noteId);
            if (tickDelta != 0
                && ! nextUndo.apply (nextProject,
                                     engine::ProjectEditCommand::moveNote (
                                         selectedMidiClipId_, noteId, note->startTick + tickDelta)).applied())
                return { id, state, false };
            if (keyDelta != 0
                && ! nextUndo.apply (nextProject,
                                     engine::ProjectEditCommand::transposeNote (
                                         selectedMidiClipId_, noteId, keyDelta)).applied())
                return { id, state, false };
        }
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "note edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    // E12: trim the selected note's HEAD — the end stays fixed while the start moves.
    [[nodiscard]] UiActionDispatchResult trimSelectedPianoRollNoteHeadTo (engine::Tick newStart)
    {
        const UiActionId id = UiActionId::PianoRollNoteSetLength;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const engine::MidiClip* const midiClip = findMidiClip (selectedMidiClipId_);
        const engine::Note* const note = midiClip != nullptr
            ? findNote (*midiClip, selectedMidiNoteId_)
            : nullptr;
        if (note == nullptr)
            return { id, { false, "MIDI note missing" }, false };

        const engine::Tick noteEnd = note->startTick + note->lengthTicks;
        if (newStart < 0 || newStart >= noteEnd || newStart == note->startTick)
            return { id, { false, "head trim must stay inside the note" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::moveNote (
                                  selectedMidiClipId_, selectedMidiNoteId_, newStart)).applied()
            || ! nextUndo.apply (nextProject,
                                 engine::ProjectEditCommand::setNoteLength (
                                     selectedMidiClipId_, selectedMidiNoteId_, noteEnd - newStart)).applied())
            return { id, state, false };
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "note edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    // Transpose the whole note selection as one atomic undo group (B34): any out-of-range note
    // refuses the entire group.
    [[nodiscard]] UiActionDispatchResult transposeSelectedPianoRollNotes (std::int32_t semitones)
    {
        const UiActionId id = UiActionId::PianoRollNoteTranspose;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const std::vector<engine::EntityId> targets = selectedMidiNoteIds_.empty()
            ? std::vector<engine::EntityId> { selectedMidiNoteId_ }
            : selectedMidiNoteIds_;

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const bool grouped = nextUndo.beginTransactionGroup();
        for (const engine::EntityId noteId : targets)
        {
            if (! nextUndo.apply (nextProject,
                                  engine::ProjectEditCommand::transposeNote (selectedMidiClipId_,
                                                                             noteId,
                                                                             semitones)).applied())
            {
                if (grouped)
                    (void) nextUndo.endTransactionGroup();
                return { id, { false, "transpose out of range" }, false };
            }
        }
        if (grouped)
            (void) nextUndo.endTransactionGroup();

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "note edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    // Delete the whole note selection as one atomic undo group (B34).
    [[nodiscard]] UiActionDispatchResult deleteSelectedPianoRollNotes()
    {
        const UiActionId id = UiActionId::PianoRollNoteDelete;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const std::vector<engine::EntityId> targets = selectedMidiNoteIds_.empty()
            ? std::vector<engine::EntityId> { selectedMidiNoteId_ }
            : selectedMidiNoteIds_;

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const bool grouped = nextUndo.beginTransactionGroup();
        for (const engine::EntityId noteId : targets)
        {
            if (! nextUndo.apply (nextProject,
                                  engine::ProjectEditCommand::cutNote (selectedMidiClipId_, noteId)).applied())
            {
                if (grouped)
                    (void) nextUndo.endTransactionGroup();
                return { id, state, false };
            }
        }
        if (grouped)
            (void) nextUndo.endTransactionGroup();

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "note edit did not persist" }, false };

        selectedMidiNoteId_ = {};
        selectedMidiNoteIds_.clear();
        context_.midiNoteSelected = false;
        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    // Ctrl+drag copies the pressed note to the drag target.
    [[nodiscard]] UiActionDispatchResult duplicatePianoRollNote (engine::EntityId midiClipId,
                                                                 engine::EntityId noteId,
                                                                 engine::Tick newStartTick)
    {
        return duplicatePianoRollNotes (midiClipId, { &noteId, 1 }, newStartTick);
    }

    // G3.2: Left / Right in the roll select the adjacent note (Logic): by start tick, then key.
    [[nodiscard]] UiActionDispatchResult selectAdjacentPianoRollNote (int direction)
    {
        const UiActionId id = UiActionId::PianoRollNoteSelect;
        const engine::MidiClip* const midiClip = findMidiClip (selectedMidiClipId_);
        if (midiClip == nullptr || midiClip->notes.empty())
            return { id, { false, "no MIDI clip" }, false };
        std::vector<const engine::Note*> ordered;
        ordered.reserve (midiClip->notes.size());
        for (const engine::Note& note : midiClip->notes)
            ordered.push_back (&note);
        std::sort (ordered.begin(), ordered.end(), [] (const engine::Note* a, const engine::Note* b) {
            return a->startTick != b->startTick ? a->startTick < b->startTick : a->key < b->key;
        });
        std::size_t current = ordered.size();
        for (std::size_t i = 0; i < ordered.size(); ++i)
            if (ordered[i]->id == selectedMidiNoteId_)
                current = i;
        std::size_t next = 0;
        if (current < ordered.size())
        {
            const std::ptrdiff_t moved = static_cast<std::ptrdiff_t> (current) + (direction < 0 ? -1 : 1);
            next = static_cast<std::size_t> (std::clamp<std::ptrdiff_t> (moved, 0, static_cast<std::ptrdiff_t> (ordered.size()) - 1));
        }
        else
            next = direction < 0 ? ordered.size() - 1 : 0;
        return selectPianoRollNote (midiClip->id, ordered[next]->id);
    }

    // G3.2: the Scissors tool splits a note at a tick inside it (one undoable SplitNote).
    [[nodiscard]] UiActionDispatchResult splitPianoRollNoteAt (engine::EntityId midiClipId,
                                                               engine::EntityId noteId,
                                                               engine::Tick tick)
    {
        const UiActionId id = UiActionId::PianoRollNoteAdd;
        const engine::MidiClip* const midiClip = findMidiClip (midiClipId);
        const engine::Note* const note = midiClip != nullptr ? findNote (*midiClip, noteId) : nullptr;
        if (note == nullptr)
            return { id, { false, "no note to split" }, false };
        const engine::Tick leftLength = tick - note->startTick;
        if (leftLength <= 0 || leftLength >= note->lengthTicks)
            return { id, { false, "split tick outside the note" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::EntityId rightId = allocateSessionEntityId (0xC3u, nextProject);
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::splitNote (midiClipId, noteId, rightId, leftLength)).applied())
            return { id, { false, "note split refused" }, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "note split did not persist" }, false };
        ++context_.commandDispatchCount;
        return { id, registry_.stateFor (id, context_), true };
    }

    [[nodiscard]] UiActionDispatchResult duplicateSelectedPianoRollNotes()
    {
        const auto selected = selectedMidiNoteIds_.empty()
            ? std::span<const engine::EntityId> { &selectedMidiNoteId_, 1 } : selectedMidiNoteIds();
        return duplicatePianoRollNotes (selectedMidiClipId_, selected, std::nullopt);
    }

    // ---------------------------------------------------------------------------------------
    // G3.4: the quantize panel's settings live in the context; Q applies them.

    [[nodiscard]] UiActionDispatchResult selectQuantizeGrid (int choice)
    {
        const UiActionId id = UiActionId::QuantizeGridSelect;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        context_.quantizeGridChoice = std::clamp (choice, 0, 3);
        return registry_.dispatch (id, context_);
    }

    [[nodiscard]] UiActionDispatchResult setQuantizeStrength (int percent)
    {
        const UiActionId id = UiActionId::QuantizeStrengthSet;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        context_.quantizeStrengthPercent = std::clamp (percent, 0, 100);
        return registry_.dispatch (id, context_);
    }

    [[nodiscard]] UiActionDispatchResult setQuantizeSwing (int percent)
    {
        const UiActionId id = UiActionId::QuantizeSwingSet;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        context_.quantizeSwingPercent = std::clamp (percent, 0, static_cast<int> (engine::kQuantizeSwingMaxPercent));
        return registry_.dispatch (id, context_);
    }

    [[nodiscard]] UiActionDispatchResult toggleQuantizeNoteEnds()
    {
        return dispatch (UiActionId::QuantizeNoteEndsToggle);
    }

    [[nodiscard]] UiActionDispatchResult setQuantizeHumanize (int percent)
    {
        const UiActionId id = UiActionId::QuantizeHumanizeSet;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        context_.quantizeHumanizePercent = std::clamp (percent, 0, 100);
        return registry_.dispatch (id, context_);
    }

    [[nodiscard]] PianoGridDivision pianoRollSnapDivision() const noexcept
    {
        return { snapUnit_ == UiSnapUnit::Bar ? MusicalGridLevel::Bar
               : snapUnit_ == UiSnapUnit::Sixteenth ? MusicalGridLevel::Sixteenth : MusicalGridLevel::Beat, 0 };
    }

    [[nodiscard]] PianoGridDivision pianoRollQuantizeDivision() const noexcept
    {
        switch (context_.quantizeGridChoice)
        {
            case 1: return { MusicalGridLevel::Beat, 1 };
            case 2: return { MusicalGridLevel::Sixteenth, 0 };
            case 3: return { MusicalGridLevel::Sixteenth, 1 };
            default: return context_.snapEnabled ? pianoRollSnapDivision() : PianoGridDivision {};
        }
    }

    [[nodiscard]] PianoRollGrid pianoRollGrid (const engine::MidiClip& clip) const noexcept
    {
        return { playback_ != nullptr ? playback_->metronomeClock() : nullptr,
                 clip.timeBase, clip.timelineStart, clip.timelineLength, project_.meterMap };
    }

    [[nodiscard]] engine::Tick pianoRollNoteLengthAt (engine::Tick tick) const noexcept
    {
        const auto* clip = findMidiClip (selectedMidiClipId_);
        engine::Tick end = 0;
        return clip != nullptr && pianoRollGrid (*clip).advance (tick, { MusicalGridLevel::Beat, 2 }, true, end)
            ? std::max<engine::Tick> (1, end - tick) : 0;
    }

    [[nodiscard]] engine::Tick quantizeGridTicks() const noexcept
    {
        const auto* clip = findMidiClip (selectedMidiClipId_);
        const auto* note = clip != nullptr ? findNote (*clip, selectedMidiNoteId_) : nullptr;
        const auto start = note != nullptr ? note->startTick : 0;
        engine::Tick end = 0;
        return clip != nullptr && pianoRollGrid (*clip).advance (start, pianoRollQuantizeDivision(), true, end)
            ? std::max<engine::Tick> (1, end - start) : 1;
    }

    // The settings Q applies right now. The humanize seed advances per apply so a repeated Q with
    // humanize re-rolls (Logic's Humanize does); the probe publishes the seed the NEXT apply uses.
    [[nodiscard]] engine::QuantizeSettings currentQuantizeSettings() const noexcept
    {
        engine::QuantizeSettings settings;
        settings.grid = engine::SnapGrid { quantizeGridTicks() };
        settings.strengthPercent = static_cast<std::uint8_t> (std::clamp (context_.quantizeStrengthPercent, 0, 100));
        settings.swingPercent = static_cast<std::uint8_t> (std::clamp (context_.quantizeSwingPercent, 0, static_cast<int> (engine::kQuantizeSwingMaxPercent)));
        settings.noteEnds = context_.quantizeNoteEnds;
        settings.humanizePercent = static_cast<std::uint8_t> (std::clamp (context_.quantizeHumanizePercent, 0, 100));
        settings.humanizeSeed = quantizeSeed_;
        return settings;
    }

    [[nodiscard]] std::uint32_t quantizeSeed() const noexcept { return quantizeSeed_; }

    // Quantize the whole note selection as one atomic undo group (B36). G3.4: the grid, strength,
    // swing, note ends and humanize come from the panel's settings; with the plain settings the
    // E12 law holds exactly (notes already on the grid are skipped; all on the grid = a no-op).
    [[nodiscard]] UiActionDispatchResult quantizeSelectedPianoRollNotesToCurrentGrid()
    {
        const UiActionId id = UiActionId::PianoRollNoteQuantizeSelection;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const engine::MidiClip* const midiClip = findMidiClip (selectedMidiClipId_);
        if (midiClip == nullptr)
            return { id, { false, "MIDI clip missing" }, false };

        const engine::QuantizeSettings settings = currentQuantizeSettings();
        const auto nativeGrid = pianoRollGrid (*midiClip);
        const auto division = pianoRollQuantizeDivision();
        const bool legacyUniform = midiClip->timeBase == engine::TimeBase::SampleLocked
            && midiClip->timelineStart == 0 && project_.tempoMap.size() <= 1u && project_.meterMap.size() <= 1u
            && settings.grid.intervalTicks <= INT64_MAX / 100
            && settings.grid.intervalTicks <= (UINT32_MAX - 1u) / 2u
            && [&] {
                engine::MusicalTime time;
                std::uint64_t numerator = 0;
                std::uint32_t denominator = 0;
                engine::RationalTick boundary;
                engine::click_detail::Enclosure frame;
                return nativeGrid.musicalTime (0, time) && nativeGrid.span (time, division, numerator, denominator)
                    && musical_grid_detail::offset ({}, 1, numerator, denominator, boundary) == MusicalGridStatus::Ok
                    && nativeGrid.rationalFrame (boundary, frame) && frame.low == frame.high
                    && frame.low == static_cast<double> (settings.grid.intervalTicks);
            }();
        const std::vector<engine::EntityId> targets = selectedMidiNoteIds_.empty()
            ? std::vector<engine::EntityId> { selectedMidiNoteId_ }
            : selectedMidiNoteIds_;

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const bool grouped = nextUndo.beginTransactionGroup();
        bool anyQuantized = false;
        for (const engine::EntityId noteId : targets)
        {
            const engine::Note* const note = findNote (*midiClip, noteId);
            if (note == nullptr) continue;
            engine::Tick snapped = 0;
            if (legacyUniform)
            {
                if (! engine::snapTick (note->startTick, settings.grid, snapped)
                    || (settings.isPlainGrid() && snapped == note->startTick)) continue;
                if (! nextUndo.apply (nextProject, settings.isPlainGrid()
                    ? engine::ProjectEditCommand::quantizeNote (selectedMidiClipId_, noteId, settings.grid)
                    : engine::ProjectEditCommand::quantizeNoteWith (selectedMidiClipId_, noteId, settings)).applied())
                    return { id, { false, "quantize does not fit the clip" }, false };
            }
            else
            {
                if (! nativeGrid.quantized (note->startTick, division, settings.swingPercent, settings.strengthPercent, snapped))
                    return { id, { false, "quantize grid is unavailable" }, false };
                if (settings.isPlainGrid() && snapped == note->startTick) continue;
                engine::Note edited = *note;
                edited.startTick = snapped;
                engine::Tick interval = 1;
                if (settings.noteEnds || settings.humanizePercent > 0)
                {
                    engine::Tick nextStep = 0;
                    if (! nativeGrid.advance (note->startTick, division, true, nextStep))
                        return { id, { false, "quantize span is unavailable" }, false };
                    interval = std::max<engine::Tick> (1, nextStep - note->startTick);
                }
                if (settings.noteEnds && note->lengthTicks > 0)
                {
                    const auto end = note->startTick + note->lengthTicks;
                    engine::Tick endTarget = 0;
                    if (! nativeGrid.quantized (end, division, 0, settings.strengthPercent, endTarget))
                        return { id, { false, "quantize end grid is unavailable" }, false };
                    const auto movedEnd = endTarget;
                    edited.lengthTicks = movedEnd > edited.startTick ? movedEnd - edited.startTick : interval;
                }
                auto humanize = settings;
                humanize.grid.intervalTicks = interval;
                const auto offset = pianoHumanizeOffset (humanize, note->id);
                if (offset > 0 && edited.startTick > INT64_MAX - offset)
                    return { id, { false, "quantize does not fit the clip" }, false };
                edited.startTick = std::max<engine::Tick> (0, edited.startTick + offset);
                if (edited.startTick > midiClip->timelineLength || edited.lengthTicks > midiClip->timelineLength - edited.startTick)
                    return { id, { false, "quantize does not fit the clip" }, false };
                if (edited.lengthTicks < note->lengthTicks
                    && ! nextUndo.apply (nextProject, engine::ProjectEditCommand::setNoteLength (selectedMidiClipId_, noteId, edited.lengthTicks)).applied())
                    return { id, state, false };
                if (edited.startTick != note->startTick
                    && ! nextUndo.apply (nextProject, engine::ProjectEditCommand::moveNote (selectedMidiClipId_, noteId, edited.startTick)).applied())
                    return { id, state, false };
                if (edited.lengthTicks > note->lengthTicks
                    && ! nextUndo.apply (nextProject, engine::ProjectEditCommand::setNoteLength (selectedMidiClipId_, noteId, edited.lengthTicks)).applied())
                    return { id, state, false };
            }
            anyQuantized = true;
        }
        if (grouped)
            (void) nextUndo.endTransactionGroup();

        if (! anyQuantized)
            return { id, { false, "selection already on the grid" }, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "note edit did not persist" }, false };

        if (settings.humanizePercent > 0)
            ++quantizeSeed_;   // the next Q re-rolls the feel
        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult moveSelectedPianoRollNoteTo (engine::Tick startTick)
    {
        const UiActionId id = UiActionId::PianoRollNoteMove;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        return editSelectedMidiNote (
            id,
            state,
            engine::ProjectEditCommand::moveNote (selectedMidiClipId_, selectedMidiNoteId_, startTick));
    }

    [[nodiscard]] UiActionDispatchResult setSelectedPianoRollNoteLength (engine::Tick lengthTicks)
    {
        const UiActionId id = UiActionId::PianoRollNoteSetLength;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        return editSelectedMidiNote (
            id,
            state,
            engine::ProjectEditCommand::setNoteLength (selectedMidiClipId_, selectedMidiNoteId_, lengthTicks));
    }

    [[nodiscard]] UiActionDispatchResult transposeSelectedPianoRollNote (std::int32_t semitones)
    {
        const UiActionId id = UiActionId::PianoRollNoteTranspose;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        return editSelectedMidiNote (
            id,
            state,
            engine::ProjectEditCommand::transposeNote (selectedMidiClipId_, selectedMidiNoteId_, semitones));
    }

    [[nodiscard]] UiActionDispatchResult setSelectedPianoRollNoteVelocity (double normalizedVelocity)
    {
        const UiActionId id = UiActionId::PianoRollNoteSetVelocity;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        return editSelectedMidiNote (
            id,
            state,
            engine::ProjectEditCommand::setNoteVelocity (selectedMidiClipId_,
                                                         selectedMidiNoteId_,
                                                         normalizedVelocity));
    }

    // E13: the velocity-lane drag paints a batch of note velocities as ONE undo transaction; an
    // unknown note or an out-of-range velocity refuses the whole batch.
    [[nodiscard]] UiActionDispatchResult paintPianoRollNoteVelocities (
        engine::EntityId midiClipId,
        std::span<const std::pair<engine::EntityId, double>> edits)
    {
        const UiActionId id = UiActionId::PianoRollNoteSetVelocity;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const engine::MidiClip* const midiClip = findMidiClip (midiClipId);
        if (midiClip == nullptr || edits.empty())
            return { id, { false, "velocity paint needs a MIDI Clip and at least one note" }, false };
        for (const auto& [noteId, velocity] : edits)
            if (findNote (*midiClip, noteId) == nullptr || velocity < 0.0 || velocity > 1.0)
                return { id, { false, "velocity paint targets must exist with velocities in 0..1" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        for (const auto& [noteId, velocity] : edits)
            if (! nextUndo.apply (nextProject,
                                  engine::ProjectEditCommand::setNoteVelocity (
                                      midiClipId, noteId, velocity)).applied())
                return { id, state, false };
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "velocity paint did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    // ---------------------------------------------------------------------------------------
    // G3.6: musical typing and step input. A typed note key plays the Track's instrument through
    // the live note lane (the audition law) and, with step input on, is ENTERED at the playhead with
    // the step length before the playhead advances by it. Both modes live in the context.

    struct MusicalTypingPress
    {
        bool handled = false;      // the key belonged to typing (the shell swallows it)
        std::int16_t key = -1;     // the note sounded (the shell releases it on key-up), -1 for a control key
    };

    // Every path to the toggle (the Ctrl+K chord, the header button, the harness) comes through here,
    // so turning typing off always releases what it holds.
    [[nodiscard]] UiActionDispatchResult toggleMusicalTyping()
    {
        const UiActionId id = UiActionId::PianoRollMusicalTypingToggle;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        const UiActionDispatchResult result = registry_.dispatch (id, context_);
        if (result.dispatched && ! context_.musicalTypingOn)
            releaseAllTypedNotes();
        return result;
    }

    [[nodiscard]] UiActionDispatchResult toggleStepInput()
    {
        return dispatch (UiActionId::PianoRollStepInputToggle);
    }

    // A typing key went down. Note keys sound (and enter, with step input on); Z / X / C / V adjust.
    [[nodiscard]] MusicalTypingPress musicalTypingPress (char c)
    {
        if (! context_.musicalTypingOn)
            return {};
        const char lower = static_cast<char> (std::tolower (static_cast<unsigned char> (c)));
        switch (musicalTypingControlForChar (lower))
        {
            case MusicalTypingControl::OctaveDown: context_.typingBaseKey = std::max (0, context_.typingBaseKey - 12); return { true, -1 };
            case MusicalTypingControl::OctaveUp:   context_.typingBaseKey = std::min (108, context_.typingBaseKey + 12); return { true, -1 };
            case MusicalTypingControl::VelocityDown: context_.typingVelocityPercent = std::max (10, context_.typingVelocityPercent - 10); return { true, -1 };
            case MusicalTypingControl::VelocityUp:   context_.typingVelocityPercent = std::min (100, context_.typingVelocityPercent + 10); return { true, -1 };
            case MusicalTypingControl::None: break;
        }
        const int semitone = musicalTypingSemitoneForChar (lower);
        if (semitone < 0)
            return {};
        const int key = context_.typingBaseKey + semitone;
        if (key > 127)
            return { true, -1 };
        const auto note = static_cast<std::int16_t> (key);
        if (context_.stepInputOn)
            (void) stepInputEnter (note);
        if (std::find (typedHeldKeys_.begin(), typedHeldKeys_.end(), note) == typedHeldKeys_.end())
        {
            (void) auditionNote (note, true, static_cast<double> (context_.typingVelocityPercent) / 100.0);
            typedHeldKeys_.push_back (note);
        }
        lastTypedKey_ = note;
        return { true, note };
    }

    void musicalTypingRelease (std::int16_t key) noexcept
    {
        const auto held = std::find (typedHeldKeys_.begin(), typedHeldKeys_.end(), key);
        if (held == typedHeldKeys_.end())
            return;
        typedHeldKeys_.erase (held);
        (void) auditionNote (key, false);
    }

    void releaseAllTypedNotes() noexcept
    {
        while (! typedHeldKeys_.empty())
            musicalTypingRelease (typedHeldKeys_.back());
    }

    [[nodiscard]] int typedHeldCount() const noexcept { return static_cast<int> (typedHeldKeys_.size()); }
    [[nodiscard]] int lastTypedKey() const noexcept { return lastTypedKey_; }

    // The playhead as the clip counts ticks (absolute in the project; subtract the clip's start).
    [[nodiscard]] std::optional<engine::Tick> playheadTickForClip (const engine::MidiClip& midiClip) const
    {
        if (midiClip.timeBase == engine::TimeBase::SampleLocked)
            return static_cast<engine::Tick> (std::max<std::int64_t> (0, context_.playheadFrame));
        const auto clock = playback_ != nullptr ? playback_->metronomeClock() : nullptr;
        engine::Tick tick = 0;
        const auto frame = engine::click_detail::integer (static_cast<std::uint64_t> (std::max<std::int64_t> (0, context_.playheadFrame)));
        if (clock == nullptr || clock->tickAtFramePosition (frame, tick) != engine::TimeLookupStatus::Ok)
            return std::nullopt;
        return tick;
    }

    struct PianoStepMap
    {
        std::vector<engine::TempoChange> tempo;
        std::vector<engine::MeterChange> meter;
        double sampleRate = 0.0;
    };

    struct PianoStepCursor
    {
        engine::EntityId clipId;
        std::uint64_t attachment = 0;
        std::uint64_t locateGeneration = 0;
        std::shared_ptr<const PianoStepMap> map;
        engine::TimeBase timeBase = engine::TimeBase::SampleLocked;
        engine::Tick origin = 0;
        engine::Tick length = 0;
        std::int64_t frame = -1;
        engine::Tick native = 0;
        engine::RationalTick musical;
    };

    [[nodiscard]] std::optional<PianoStepCursor> pianoStepPosition (const engine::MidiClip& clip) const
    {
        if (pianoStepCursor_.clipId == clip.id && pianoStepCursor_.attachment == attachGeneration_
            && pianoStepCursor_.locateGeneration == pianoLocateGeneration_ && pianoStepCursor_.frame == context_.playheadFrame
            && pianoStepCursor_.timeBase == clip.timeBase && pianoStepCursor_.origin == clip.timelineStart
            && pianoStepCursor_.length == clip.timelineLength && pianoStepCursor_.map != nullptr
            && pianoStepCursor_.map->tempo == project_.tempoMap && pianoStepCursor_.map->meter == project_.meterMap
            && pianoStepCursor_.map->sampleRate == project_.sampleRate.hz)
            return pianoStepCursor_;
        const auto tick = playheadTickForClip (clip);
        if (! tick || *tick < 0 || clip.timelineStart < 0) return std::nullopt;
        PianoStepCursor cursor;
        cursor.clipId = clip.id;
        cursor.attachment = attachGeneration_;
        cursor.map = std::make_shared<const PianoStepMap> (PianoStepMap { project_.tempoMap, project_.meterMap, project_.sampleRate.hz });
        cursor.timeBase = clip.timeBase;
        cursor.origin = clip.timelineStart;
        cursor.length = clip.timelineLength;
        cursor.frame = context_.playheadFrame;
        cursor.native = *tick - clip.timelineStart;
        cursor.musical = { *tick, 0, 1 };
        return cursor;
    }

    [[nodiscard]] engine::Tick stepInputTicks() const noexcept
    {
        const auto* clip = findMidiClip (selectedMidiClipId_);
        if (clip == nullptr) return 0;
        auto position = pianoStepPosition (*clip);
        if (! position) return 0;
        auto& cursor = *position;
        engine::Tick target = 0;
        return pianoRollGrid (*clip).advance (cursor.native, context_.snapEnabled ? pianoRollSnapDivision() : PianoGridDivision {},
            true, target, &cursor.musical) ? std::max<engine::Tick> (1, target - cursor.native) : 0;
    }

    [[nodiscard]] UiActionDispatchResult movePianoStepCursor (bool right, std::optional<std::int16_t> key = std::nullopt)
    {
        const auto id = key ? UiActionId::PianoRollNoteAdd
                            : right ? UiActionId::TransportLocateNextGrid : UiActionId::TransportLocatePreviousGrid;
        const auto refused = [this, id] (const char* reason) {
            reportStatus (std::string ("Step input: ") + reason, true);
            return UiActionDispatchResult { id, { false, reason }, false };
        };
        const auto* clip = findMidiClip (selectedMidiClipId_);
        if (clip == nullptr) return refused ("open a MIDI clip in the piano roll first");
        const auto position = pianoStepPosition (*clip);
        if (! position) return refused ("the playhead has no supported musical position");
        auto cursor = *position;
        const auto grid = pianoRollGrid (*clip);
        engine::Tick target = 0;
        auto musical = cursor.musical;
        if (! grid.advance (cursor.native, context_.snapEnabled ? pianoRollSnapDivision() : PianoGridDivision {}, right, target, &musical))
            return refused ("the step grid is unavailable");
        if (clip->timeBase == engine::TimeBase::SampleLocked && target == cursor.native)
        {
            if (right)
            {
                if (target == INT64_MAX - clip->timelineStart) return refused ("the next step is outside the transport range");
                ++target;
            }
            else if (target > -clip->timelineStart) --target;
        }
        if (right && target < cursor.native) return refused ("the step destination is unavailable");
        std::int64_t frame = 0;
        if (clip->timeBase == engine::TimeBase::TempoLocked)
        {
            TimelineFramePoint point;
            if (! grid.rationalFrame (musical, point.offset)
                || timelineNativeFrameTarget (grid.clock, engine::TimeBase::SampleLocked, point, frame) != TimelineCoordinateStatus::Ok)
                return refused ("the step destination is unavailable");
        }
        else if (! grid.frameForNative (target, frame)) return refused ("the step destination is unavailable");
        // PlaybackEngine::locate's existing domain is private. Keep this preflight in
        // sync with its [0, 1<<60] limit, before any Note can become durable.
        if (frame < 0 || frame > (std::int64_t { 1 } << 60)) return refused ("the next step is outside the transport range");
        // Control is the sole transport producer; Audio only frees slots. Note-only
        // adoption uses the separate driver lane; a rebuild restores and drains a fresh queue.
        if (playback_ == nullptr || ! playback_->canQueuePlay()) return refused ("transport is busy");
        UiActionDispatchResult result;
        if (key)
        {
            if (cursor.native < 0 || cursor.native >= clip->timelineLength)
                return refused ("move the playhead inside the MIDI clip");
            const auto duration = std::max<engine::Tick> (1, target - cursor.native);
            result = addPianoRollNoteAt (cursor.native, std::min (duration, clip->timelineLength - cursor.native), *key);
            if (! result.dispatched) return result;
        }
        const auto located = locatePlaybackAbsolute (id, frame);
        if (! located.dispatched) return key ? result : located;
        cursor.locateGeneration = pianoLocateGeneration_;
        cursor.frame = frame;
        cursor.native = target;
        cursor.musical = musical;
        pianoStepCursor_ = cursor;
        return key ? result : located;
    }

    [[nodiscard]] UiActionDispatchResult stepInputEnter (std::int16_t key) { return movePianoStepCursor (true, key); }
    [[nodiscard]] UiActionDispatchResult stepInputRest() { return movePianoStepCursor (true); }
    [[nodiscard]] UiActionDispatchResult stepInputBack() { return movePianoStepCursor (false); }

    // ---------------------------------------------------------------------------------------
    // G3.5: the selected MIDI clip's settings (the inspector's CLIP tab rows) — undoable edits.

    [[nodiscard]] UiActionDispatchResult editSelectedMidiClip (UiActionId id, const engine::ProjectEditCommand& command)
    {
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        if (findMidiClip (selectedMidiClipId_) == nullptr)
            return { id, { false, "no MIDI clip selected" }, false };
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, command).applied())
            return { id, { false, "the MIDI clip setting is out of range" }, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "MIDI clip edit did not persist" }, false };
        syncProjectEditContext();
        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    // The inspector's Mute row mutes THE MIDI clip the rows show (the roll's clip), whether or not it
    // is also the timeline selection; Ctrl+M stays the timeline selection's verb.
    [[nodiscard]] UiActionDispatchResult toggleSelectedMidiClipMute()
    {
        const engine::MidiClip* const midiClip = findMidiClip (selectedMidiClipId_);
        if (midiClip == nullptr)
            return { UiActionId::MidiClipMuteToggle, { false, "no MIDI clip selected" }, false };
        return editSelectedMidiClip (UiActionId::MidiClipMuteToggle,
                                     engine::ProjectEditCommand::setMidiClipMuted (selectedMidiClipId_, ! midiClip->muted));
    }

    [[nodiscard]] UiActionDispatchResult setSelectedMidiClipTranspose (int semitones)
    {
        return editSelectedMidiClip (UiActionId::MidiClipTransposeSet,
                                     engine::ProjectEditCommand::setMidiClipTranspose (selectedMidiClipId_, semitones));
    }

    [[nodiscard]] UiActionDispatchResult setSelectedMidiClipVelocityOffset (double offset)
    {
        return editSelectedMidiClip (UiActionId::MidiClipVelocityOffsetSet,
                                     engine::ProjectEditCommand::setMidiClipVelocityOffset (selectedMidiClipId_, offset));
    }

    // The loop chooser: 0 off, 1 a beat, 2 a bar, 3 two bars, 4 four bars (the head tempo / meter law).
    [[nodiscard]] engine::Tick midiClipLoopTicksForChoice (int choice) const noexcept
    {
        switch (choice)
        {
            case 1: return snapFramesForUnit (UiSnapUnit::Beat);
            case 2: return snapFramesForUnit (UiSnapUnit::Bar);
            case 3: return snapFramesForUnit (UiSnapUnit::Bar) * 2;
            case 4: return snapFramesForUnit (UiSnapUnit::Bar) * 4;
            default: break;
        }
        return 0;
    }

    [[nodiscard]] int midiClipLoopChoiceFor (const engine::MidiClip& midiClip) const noexcept
    {
        for (int choice = 1; choice <= 4; ++choice)
            if (midiClipLoopTicksForChoice (choice) == midiClip.loopLengthTicks)
                return choice;
        return midiClip.loopLengthTicks == 0 ? 0 : -1;   // -1: a loop length the chooser has no word for
    }

    [[nodiscard]] UiActionDispatchResult setSelectedMidiClipLoopChoice (int choice)
    {
        return editSelectedMidiClip (UiActionId::MidiClipLoopSelect,
                                     engine::ProjectEditCommand::setMidiClipLoopLength (selectedMidiClipId_, midiClipLoopTicksForChoice (choice)));
    }

    [[nodiscard]] const engine::MidiClip* selectedMidiClip() const noexcept { return findMidiClip (selectedMidiClipId_); }

    // ---------------------------------------------------------------------------------------
    // G3.3: the control lane's chooser — the choice lives in the context (the probe and the paint
    // read it there); the registry counts the dispatch like every other view verb.
    [[nodiscard]] UiActionDispatchResult selectPianoRollControlLane (int choice)
    {
        const UiActionId id = UiActionId::PianoRollControlLaneSelect;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        context_.pianoRollControlLaneChoice = clampPianoRollControlLaneChoice (choice);
        return registry_.dispatch (id, context_);
    }

    // G3.8: the project's key / scale (the roll header's choosers). The loop-region law: a project
    // setting written straight to the bundle (not an undo step — Logic's key signature is in the
    // signature list; parked), mirrored into the context for the header.
    [[nodiscard]] UiActionDispatchResult setProjectScale (int rootKey, int scale, bool rootChanged)
    {
        const UiActionId id = rootChanged ? UiActionId::PianoRollScaleRootSelect : UiActionId::PianoRollScaleSelect;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        engine::ProjectScale next;
        next.rootKey = std::clamp (rootKey, 0, 11);
        next.scale = std::clamp (scale, 0, engine::ProjectScale::kScaleCount - 1);
        if (next != project_.scale)
        {
            engine::Project nextProject = project_;
            nextProject.scale = next;
            if (bundleDb_.isOpen())
            {
                const persistence::BundleResult written = bundleDb_.writeProjectSnapshot (nextProject);
                if (! written.ok())
                {
                    reportStatus ("Key / scale did not persist: " + written.message, true);
                    return { id, { false, "scale did not persist" }, false };
                }
            }
            project_ = std::move (nextProject);
        }
        context_.pianoRollScaleRoot = next.rootKey;
        context_.pianoRollScaleChoice = next.scale;
        return registry_.dispatch (id, context_);
    }

    // G3.3: the control lane's verbs. Every point the roll creates carries the wildcard voice
    // address (port -1, channel -1); the lane shows every channel's points together. A Program lane
    // point stores its value as the program number (makePianoRollControlPoint is the one law).

    [[nodiscard]] UiActionDispatchResult addPianoRollControlPoint (engine::EntityId midiClipId,
                                                                   int controlLaneChoice,
                                                                   engine::Tick tick,
                                                                   double value)
    {
        const UiActionId id = UiActionId::PianoRollControlPointAdd;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        if (findMidiClip (midiClipId) == nullptr)
            return { id, { false, "no such MIDI Clip" }, false };

        engine::Project nextProject = project_;
        const engine::MidiControlEvent control = makePianoRollControlPoint (
            controlLaneChoice, allocateSessionEntityId (0xB3u, nextProject), tick, value);
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addMidiControlEvent (midiClipId, control)).applied())
            return { id, { false, "the controller point is outside the Clip or its lane's range" }, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "controller edit did not persist" }, false };

        lastControlPointId_ = control.id;
        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    // A drag's release: the point lands at (tick, value). On the Program lane the number is the
    // value, which SetMidiControlEvent cannot change, so a move there is a remove + add in one group.
    [[nodiscard]] UiActionDispatchResult movePianoRollControlPoint (engine::EntityId midiClipId,
                                                                    engine::EntityId eventId,
                                                                    engine::Tick tick,
                                                                    double value)
    {
        const UiActionId id = UiActionId::PianoRollControlPointMove;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        const engine::MidiClip* const midiClip = findMidiClip (midiClipId);
        const engine::MidiControlEvent* const existing = midiClip != nullptr ? findControlEvent (*midiClip, eventId) : nullptr;
        if (existing == nullptr)
            return { id, { false, "no such controller point" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        bool applied = false;
        if (existing->kind == engine::MidiControlKind::ProgramChange)
        {
            const int choice = controlLaneChoiceFor (*existing);
            const engine::MidiControlEvent replacement = makePianoRollControlPoint (
                choice, allocateSessionEntityId (0xB3u, nextProject), tick, value);
            applied = nextUndo.beginTransactionGroup()
                   && nextUndo.apply (nextProject, engine::ProjectEditCommand::removeMidiControlEvent (midiClipId, eventId)).applied()
                   && nextUndo.apply (nextProject, engine::ProjectEditCommand::addMidiControlEvent (midiClipId, replacement)).applied()
                   && nextUndo.endTransactionGroup();
            if (applied)
                lastControlPointId_ = replacement.id;
        }
        else
        {
            const double clamped = std::clamp (value, engine::midiControlValueMin (existing->kind), 1.0);
            applied = nextUndo.apply (nextProject, engine::ProjectEditCommand::setMidiControlEvent (midiClipId, eventId, tick, clamped)).applied();
            if (applied)
                lastControlPointId_ = eventId;
        }
        if (! applied)
            return { id, { false, "the controller point cannot move there" }, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "controller edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult deletePianoRollControlPoint (engine::EntityId midiClipId,
                                                                      engine::EntityId eventId)
    {
        const UiActionId id = UiActionId::PianoRollControlPointDelete;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::removeMidiControlEvent (midiClipId, eventId)).applied())
            return { id, { false, "no such controller point" }, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "controller edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    // The pencil: replace the lane's points inside [firstTick, lastTick] with the painted ones, as
    // ONE undo transaction (Logic's MIDI Draw replaces what the pencil sweeps).
    [[nodiscard]] UiActionDispatchResult paintPianoRollControlLane (engine::EntityId midiClipId,
                                                                    int controlLaneChoice,
                                                                    std::span<const std::pair<engine::Tick, double>> points,
                                                                    engine::Tick firstTick,
                                                                    engine::Tick lastTick)
    {
        const UiActionId id = UiActionId::PianoRollControlLanePaint;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        const engine::MidiClip* const midiClip = findMidiClip (midiClipId);
        if (midiClip == nullptr || points.empty() || lastTick < firstTick)
            return { id, { false, "a lane paint needs a MIDI Clip and at least one point" }, false };

        std::vector<engine::EntityId> swept;
        for (const engine::MidiControlEvent& control : midiClip->controlEvents)
            if (controlEventOnLane (control, controlLaneChoice) && control.tick >= firstTick && control.tick <= lastTick)
                swept.push_back (control.id);

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        for (const engine::EntityId eventId : swept)
            if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::removeMidiControlEvent (midiClipId, eventId)).applied())
                return { id, state, false };
        for (const auto& [tick, value] : points)
        {
            const engine::MidiControlEvent control = makePianoRollControlPoint (
                controlLaneChoice, allocateSessionEntityId (0xB3u, nextProject), tick, value);
            if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addMidiControlEvent (midiClipId, control)).applied())
                return { id, { false, "a painted point is outside the Clip" }, false };
        }
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "lane paint did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    // The last point a control-lane verb created or moved (the harness reads it).
    [[nodiscard]] engine::EntityId lastControlPointId() const noexcept { return lastControlPointId_; }

    [[nodiscard]] static const engine::MidiControlEvent* findControlEvent (const engine::MidiClip& midiClip,
                                                                           engine::EntityId eventId) noexcept
    {
        for (const engine::MidiControlEvent& control : midiClip.controlEvents)
            if (control.id == eventId)
                return &control;
        return nullptr;
    }

    // The chooser index a stored event belongs to (0 when none matches — the CC1 lane).
    [[nodiscard]] static int controlLaneChoiceFor (const engine::MidiControlEvent& control) noexcept
    {
        for (std::size_t i = 0; i < kPianoRollControlLaneChoices.size(); ++i)
            if (controlEventOnLane (control, static_cast<int> (i)))
                return static_cast<int> (i);
        return 0;
    }

    [[nodiscard]] UiActionDispatchResult quantizeSelectedPianoRollNoteTo (engine::SnapGrid grid)
    {
        const UiActionId id = UiActionId::PianoRollNoteQuantize;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        return editSelectedMidiNote (
            id,
            state,
            engine::ProjectEditCommand::quantizeNote (selectedMidiClipId_, selectedMidiNoteId_, grid));
    }

    [[nodiscard]] UiActionDispatchResult readPianoRollExpressionLanes()
    {
        const UiActionId id = UiActionId::PianoRollReadExpressionLanes;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        // G2.1 cp2: a READ verb (the shell calls it while painting) sets focus only — it must
        // never open the dock tab, or X would flip straight back to the piano roll.
        context_.activePanel = UiPanel::PianoRoll;
        ++context_.commandDispatchCount;
        ++context_.midiReadCount;
        return { id, state, true };
    }

    // ADR-0067 §5: read the max of every block since the last read (0 when no block ran or no
    // tap exists for the Track). Non-const because the read advances the source's cursor.
    [[nodiscard]] float readTrackMeterPeak (engine::EntityId trackId) noexcept
    {
        return playback_ != nullptr ? playback_->readTrackMeterPeak (trackId) : 0.0f;
    }

    // G4.2 cp2: the gain reduction (dB) a compressor / limiter insert published for its last block, on
    // the same tap contract; nullopt with no engine or no reduction node for the insert.
    [[nodiscard]] std::optional<float> fxInsertGainReductionDb (engine::EntityId insertId) const noexcept
    {
        if (playback_ == nullptr)
            return std::nullopt;
        return playback_->fxInsertGainReductionDb (insertId);
    }

    // V5: the per-channel twin for the rail's stereo L/R meter (channel 0 = left, 1 = right).
    [[nodiscard]] float readTrackMeterPeakChannel (engine::EntityId trackId, int channel) noexcept
    {
        return playback_ != nullptr ? playback_->readTrackMeterPeakChannel (trackId, channel) : 0.0f;
    }

    // E22: the latest per-bus meter peak (0 for unrouted buses, which project no meter node).
    [[nodiscard]] float readBusMeterPeak (engine::EntityId busId) noexcept
    {
        return playback_ != nullptr ? playback_->readBusMeterPeak (busId) : 0.0f;
    }

    // Which Track strip (surface order) the mixer target currently points at; -1 when the target is
    // unset or a Bus. The shell positions its interactive strip controls from this.
    [[nodiscard]] int selectedMixerTrackStripIndex() const noexcept
    {
        if (! context_.mixerTargetSelected || selectedMixerTarget_.kind != MixerTargetKind::Track)
            return -1;

        return static_cast<int> (selectedMixerTarget_.index);
    }

    // showMixerPanel=false selects the strip target without stealing the active panel — the Track
    // rail uses it so arrangement clicks keep the Timeline in front while mixer controls retarget.
    [[nodiscard]] bool selectMixerTrack (std::size_t index, bool showMixerPanel = true) noexcept
    {
        if (! context_.projectLoaded || index >= project_.tracks.size())
        {
            clearMixerTargetSelection();
            return false;
        }

        selectedMixerTarget_ = { MixerTargetKind::Track, index };
        context_.mixerTargetSelected = true;
        if (showMixerPanel)
            showMixerTab();
        return true;
    }

    // E16: bus strips are selectable mixer targets, exactly like tracks.
    [[nodiscard]] bool selectMixerBus (std::size_t index, bool showMixerPanel = true) noexcept
    {
        if (! context_.projectLoaded || index >= project_.buses.size())
        {
            clearMixerTargetSelection();
            return false;
        }

        selectedMixerTarget_ = { MixerTargetKind::Bus, index };
        context_.mixerTargetSelected = true;
        if (showMixerPanel)
            showMixerTab();
        return true;
    }

    // R11: the master strip is selectable exactly like tracks and buses — for its FX chain.
    [[nodiscard]] bool selectMixerMaster (bool showMixerPanel = true) noexcept
    {
        if (! context_.projectLoaded)
        {
            clearMixerTargetSelection();
            return false;
        }

        selectedMixerTarget_ = { MixerTargetKind::Master, 0 };
        context_.mixerTargetSelected = true;
        if (showMixerPanel)
            showMixerTab();
        return true;
    }

    [[nodiscard]] bool selectedMixerTargetIsMaster() const noexcept
    {
        return context_.mixerTargetSelected
            && selectedMixerTarget_.kind == MixerTargetKind::Master;
    }

    // E16: the selected strip (track OR bus — R11: or master) for UI display; nullptr
    // without a selection.
    [[nodiscard]] const engine::MixerStripState* selectedMixerStripView() const noexcept
    {
        if (! context_.mixerTargetSelected)
            return nullptr;

        if (selectedMixerTarget_.kind == MixerTargetKind::Track)
            return selectedMixerTarget_.index < project_.tracks.size()
                ? &project_.tracks[selectedMixerTarget_.index].strip
                : nullptr;

        if (selectedMixerTarget_.kind == MixerTargetKind::Master)
            return &project_.masterStrip;

        return selectedMixerTarget_.index < project_.buses.size()
            ? &project_.buses[selectedMixerTarget_.index].strip
            : nullptr;
    }

    // E19: the persisted, undoable master gain — the master fader's one edit.
    [[nodiscard]] UiActionDispatchResult setMasterFader (float linearGain)
    {
        const UiActionId id = UiActionId::MixerMasterSetFader;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (! engine::mixerGainIsValid (linearGain))
            return { id, { false, "invalid master gain" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::setMasterGain (linearGain)).applied())
            return { id, { false, "master gain unchanged" }, false };

        // R12: the master fader is a live gain too (no master automation role exists, so no
        // automation fallback is needed). Its NodeId comes from the one shared id law.
        if (canTakeScalarEditLive())
        {
            LiveScalarDelta delta;
            delta.gain = LiveScalarDelta::GainPost {
                engine::MixerProjectionInputs::masterFaderNodeIdFor (
                    playbackBuildOptions().masterSumNodeId),
                linearGain };
            if (! adoptScalarEditLive (std::move (nextProject), std::move (nextUndo), delta))
                return { id, { false, "master edit did not persist" }, false };
        }
        else if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "master edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // E17: rename a bus by index through the undoable RenameBus verb; empty names refuse.
    [[nodiscard]] UiActionDispatchResult renameBusAt (std::size_t busIndex, const std::string& name)
    {
        const UiActionId id = UiActionId::MixerBusRename;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (busIndex >= project_.buses.size())
            return { id, { false, "no bus at index" }, false };
        if (name.empty())
            return { id, { false, "bus name must not be empty" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::renameBus (
                                  project_.buses[busIndex].id, name)).applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "bus rename did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // E17: remove the SELECTED bus; the engine's routed-send refusal surfaces honestly (the
    // click reports failure and the bus stays).
    [[nodiscard]] UiActionDispatchResult removeSelectedBus()
    {
        const UiActionId id = UiActionId::MixerBusRemove;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (! context_.mixerTargetSelected || selectedMixerTarget_.kind != MixerTargetKind::Bus
            || selectedMixerTarget_.index >= project_.buses.size())
            return { id, { false, "no bus selected" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult removed = nextUndo.apply (
            nextProject, engine::ProjectEditCommand::removeBus (project_.buses[selectedMixerTarget_.index].id));
        if (! removed.applied())
        {
            if (removed.editStatus == engine::ProjectEditStatus::SidechainSourceInUse)   // ADR-0051
                reportStatus ("Remove refused: " + project_.buses[selectedMixerTarget_.index].strip.name
                                  + " keys a compressor's sidechain; set that sidechain to None first",
                              true);
            return { id, { false, "bus removal refused (sends still route to it)" }, false };
        }

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "bus removal did not persist" }, false };

        clearMixerTargetSelection();
        showMixerTab();
        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // N5: the selected mixer strip's Track id — invalid unless the selection is a Track (buses
    // carry no automation lanes in this model). Lets a Touch/Latch fader/pan ride resolve which
    // Track's automation lane to write to, independent of the timeline rail's own selection.
    [[nodiscard]] engine::EntityId selectedMixerTargetTrackId() const noexcept
    {
        if (! context_.mixerTargetSelected || selectedMixerTarget_.kind != MixerTargetKind::Track)
            return {};

        return selectedMixerTarget_.index < project_.tracks.size()
            ? project_.tracks[selectedMixerTarget_.index].id
            : engine::EntityId {};
    }

    // E16: the selected strip's display ordinal (tracks first, then buses) for lane placement.
    [[nodiscard]] int selectedMixerStripOrdinal() const noexcept
    {
        if (! context_.mixerTargetSelected)
            return -1;

        if (selectedMixerTarget_.kind == MixerTargetKind::Track)
            return selectedMixerTarget_.index < project_.tracks.size()
                ? static_cast<int> (selectedMixerTarget_.index)
                : -1;

        if (selectedMixerTarget_.kind == MixerTargetKind::Master)   // R11: the lane after the buses
            return static_cast<int> (project_.tracks.size() + project_.buses.size());

        return selectedMixerTarget_.index < project_.buses.size()
            ? static_cast<int> (project_.tracks.size() + selectedMixerTarget_.index)
            : -1;
    }

    // E21: strip-scalar gestures — the shell brackets a drag so its repeated verb applies
    // coalesce into ONE undo step; discrete clicks and non-scalar edits stay their own steps
    // (the stack auto-ends the gesture on any non-coalescable verb).
    void beginStripGesture() noexcept { undo_.beginScalarCoalescing(); }
    void endStripGesture() noexcept { undo_.endScalarCoalescing(); }
    // UI correctness pass 2b: the header tempo cell's drag is one undo step, the same E21 gesture as a fader's, and it
    // keeps editing the tempo it started on - the playhead may cross another change while playing.
    void beginTempoGesture() noexcept
    {
        undo_.beginScalarCoalescing();
        const engine::TempoChange* const inForce = tempoChangeInForceAtPlayhead();
        tempoGestureTick_ = inForce != nullptr ? std::optional<engine::Tick> { inForce->tick } : std::nullopt;
    }
    void endTempoGesture() noexcept
    {
        undo_.endScalarCoalescing();
        tempoGestureTick_.reset();
    }

    [[nodiscard]] UiActionDispatchResult setSelectedMixerFader (float linearGain)
    {
        const UiActionId id = UiActionId::MixerTargetSetFader;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (! engine::mixerGainIsValid (linearGain))
            return { id, { false, "invalid mixer fader" }, false };

        return editSelectedScalarStrip (id, state, [linearGain] (engine::MixerStripState& strip) {
            strip.linearGain = linearGain;
        });
    }

    [[nodiscard]] UiActionDispatchResult setSelectedMixerPan (float pan)
    {
        const UiActionId id = UiActionId::MixerTargetSetPan;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (! engine::mixerPanIsValid (pan))
            return { id, { false, "invalid mixer pan" }, false };

        return editSelectedScalarStrip (id, state, [pan] (engine::MixerStripState& strip) {
            strip.pan = pan;
        });
    }

    [[nodiscard]] UiActionDispatchResult toggleSelectedMixerMute()
    {
        const UiActionId id = UiActionId::MixerTargetToggleMute;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        return editSelectedScalarStrip (id, state, [] (engine::MixerStripState& strip) {
            strip.muted = ! strip.muted;
        });
    }

    [[nodiscard]] UiActionDispatchResult toggleSelectedMixerSolo()
    {
        const UiActionId id = UiActionId::MixerTargetToggleSolo;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        return editSelectedScalarStrip (id, state, [] (engine::MixerStripState& strip) {
            strip.soloed = ! strip.soloed;
        });
    }

    // R10: solo-safe on the selected strip — the SIP mask never mutes a safe strip, so a
    // solo elsewhere leaves it audible (returns and submix buses live here).
    [[nodiscard]] UiActionDispatchResult toggleSelectedMixerSoloSafe()
    {
        const UiActionId id = UiActionId::MixerTargetToggleSoloSafe;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        return editSelectedScalarStrip (id, state, [] (engine::MixerStripState& strip) {
            strip.soloSafe = ! strip.soloSafe;
        });
    }

    // Selected-track strip toggles (B28): the same persisted strip edit as the mixer controls, but
    // panel-preserving and targeted by Track id — the shell passes the selected rail row so the
    // Timeline stays in front and the mixer never opens.
    [[nodiscard]] UiActionDispatchResult toggleTrackMute (engine::EntityId trackId)
    {
        return editTrackStripPanelPreserving (UiActionId::TrackToggleMute, trackId,
                                              [] (engine::MixerStripState& strip) {
                                                  strip.muted = ! strip.muted;
                                              });
    }

    [[nodiscard]] UiActionDispatchResult toggleTrackSolo (engine::EntityId trackId)
    {
        return editTrackStripPanelPreserving (UiActionId::TrackToggleSolo, trackId,
                                              [] (engine::MixerStripState& strip) {
                                                  strip.soloed = ! strip.soloed;
                                              });
    }

    // G4.5: solo ONLY `stripId` (a Track or Bus) — every other strip's solo clears — as ONE undo step.
    // When it is already the only soloed strip, the same gesture clears it (Pro Tools' exclusive solo).
    [[nodiscard]] UiActionDispatchResult soloStripExclusively (engine::EntityId stripId)
    {
        const UiActionId id = UiActionId::MixerTargetSoloExclusive;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! context_.projectLoaded)
            return { id, state, false };
        if (findTrack (stripId) == nullptr && project_.findBus (stripId) == nullptr)
            return { id, { false, "no track or bus strip" }, false };

        bool targetSoloed = false, othersSoloed = false;
        for (const engine::Track& track : project_.tracks)
            (track.id == stripId ? targetSoloed : othersSoloed) |= track.strip.soloed;
        for (const engine::Bus& bus : project_.buses)
            (bus.id == stripId ? targetSoloed : othersSoloed) |= bus.strip.soloed;
        const bool clearIt = targetSoloed && ! othersSoloed;
        return applySoloSet (id, state, [stripId, clearIt] (engine::EntityId strip) { return ! clearIt && strip == stripId; });
    }

    // G4.5: clear every solo — the header's lit SOLO — as ONE undo step.
    [[nodiscard]] UiActionDispatchResult clearAllSolos()
    {
        const UiActionId id = UiActionId::MixerSoloClear;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        return applySoloSet (id, state, [] (engine::EntityId) { return false; });
    }

    // N1: the Bus twins — a painted Mute/Solo cell on a BUS strip toggles that bus by id, with
    // the same undoable verb and the same "never steal the selection" law as the Track ones.
    [[nodiscard]] UiActionDispatchResult toggleBusMute (engine::EntityId busId)
    {
        return editBusStripPanelPreserving (UiActionId::MixerTargetToggleMute, busId,
                                            [] (engine::MixerStripState& strip) {
                                                strip.muted = ! strip.muted;
                                            });
    }

    [[nodiscard]] UiActionDispatchResult toggleBusSolo (engine::EntityId busId)
    {
        return editBusStripPanelPreserving (UiActionId::MixerTargetToggleSolo, busId,
                                            [] (engine::MixerStripState& strip) {
                                                strip.soloed = ! strip.soloed;
                                            });
    }

    // Toggle the transient recording arm onto a specific Track (B28). Arming ADDS this Track to
    // the arm SET (M11) on input 0; pressing again on an armed Track drops just that Track and
    // leaves the rest of the set armed. Arm state is honestly transient session state.
    [[nodiscard]] UiActionDispatchResult toggleRecordingArmForTrack (std::size_t trackIndex)
    {
        syncRecordingContext();

        const UiActionId id = UiActionId::TrackToggleArm;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (trackIndex >= project_.tracks.size())
            return { id, { false, "selected track missing" }, false };

        if (! recordingDevice_.selected || recordingDevice_.inputChannels == 0u)
            return { id, { false, "no armed recording Track/input" }, false };

        // Arming never changes the take path mid-capture.
        if (captureActive_.load (std::memory_order_acquire))
            return { id, { false, "capture session live" }, false };

        const engine::EntityId trackId = project_.tracks[trackIndex].id;
        const auto existing = std::find_if (
            armedTrackInputs_.begin(),
            armedTrackInputs_.end(),
            [trackId] (const UiRecordingTrackInputSelection& armed) { return armed.trackId == trackId; });

        if (existing != armedTrackInputs_.end())
        {
            armedTrackInputs_.erase (existing);
        }
        else
        {
            if (armedTrackInputs_.size() >= kMaxArmedRecordingTracks)
                return { id, { false, "arm set full" }, false };

            UiRecordingTrackInputSelection armed;
            armed.armed = true;
            armed.trackId = trackId;
            armed.trackIndex = trackIndex;
            armed.inputChannel = 0;
            armedTrackInputs_.push_back (armed);
        }

        ++context_.commandDispatchCount;
        ++context_.recordingArmCount;
        syncRecordingContext();
        return { id, state, true };
    }

    // G4.1: the strip's INPUT slot — pick the input ONE Track records from. The model's input pick is
    // per ARMED Track (M11), so an unarmed Track is armed on the pick (one gesture: "record from In
    // 2"); an armed one re-picks. Transient like the arm itself; the status line names the pick.
    [[nodiscard]] UiActionDispatchResult setRecordingInputForTrack (std::size_t trackIndex,
                                                                    std::uint16_t baseChannel,
                                                                    bool stereoPair)
    {
        syncRecordingContext();
        const UiActionId id = UiActionId::MixerTrackSetInput;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        if (trackIndex >= project_.tracks.size())
            return { id, { false, "track missing" }, false };
        if (! isRecordingTrackIndexArmed (trackIndex))
        {
            const UiActionDispatchResult armed = toggleRecordingArmForTrack (trackIndex);
            if (! armed.dispatched)
                return { id, armed.state, false };
        }
        if (! setRecordingInputChannelForTrack (trackIndex, baseChannel, stereoPair))
            return { id, { false, "input refused" }, false };
        const std::string name = project_.tracks[trackIndex].strip.name.empty()
                                     ? "Track " + std::to_string (trackIndex + 1)
                                     : project_.tracks[trackIndex].strip.name;
        reportStatus (name + " records from In " + std::to_string (baseChannel + 1)
                          + (stereoPair ? "+" + std::to_string (baseChannel + 2) : std::string {}),
                      false);
        return { id, state, true };
    }

    // G4.1 (the promoted parking-lot item): the FX kinds the SELECTED strip takes — a Track every
    // kind (its MIDI path carries the MIDI FX), a Bus or the master the audio kinds only. Logic hides
    // the MIDI FX slot on non-instrument strips; the engine refused them by name — now they are never
    // offered. Every chooser and menu that adds an insert reads this one list.
    [[nodiscard]] std::vector<engine::FxKind> fxKindsForSelectedStrip() const
    {
        std::vector<engine::FxKind> kinds;
        const bool track = context_.mixerTargetSelected && selectedMixerTarget_.kind == MixerTargetKind::Track;
        for (std::uint8_t k = 0; k <= static_cast<std::uint8_t> (engine::FxKind::MidiChord); ++k)
        {
            const auto kind = static_cast<engine::FxKind> (k);
            if (track || ! engine::fxKindIsMidi (kind))
                kinds.push_back (kind);
        }
        // G4.7 / ADR-0053: the master's list leads with the Limiter (what a master chain ends with).
        if (context_.mixerTargetSelected && selectedMixerTarget_.kind == MixerTargetKind::Master)
            std::stable_partition (kinds.begin(), kinds.end(), [] (engine::FxKind kind) { return kind == engine::FxKind::Limiter; });
        return kinds;
    }

    [[nodiscard]] bool selectedMixerTargetIsBus() const noexcept
    {
        return context_.mixerTargetSelected && selectedMixerTarget_.kind == MixerTargetKind::Bus;
    }

    // G4.1: the view state's load — the narrow flag lives in the context (the registry toggles it).
    void setMixerStripsNarrow (bool narrow) noexcept { context_.mixerStripsNarrow = narrow; }

    // FX insert chain on the SELECTED strip (usable-DAW P0): add/remove/bypass are undoable engine
    // commands; the audible graph rebuilds through the same adopt path as every other edit.
    [[nodiscard]] bool selectedMixerOwnerId (engine::EntityId& out) const noexcept
    {
        if (! context_.mixerTargetSelected)
            return false;

        if (selectedMixerTarget_.kind == MixerTargetKind::Track)
        {
            if (selectedMixerTarget_.index >= project_.tracks.size())
                return false;
            out = project_.tracks[selectedMixerTarget_.index].id;
            return true;
        }

        if (selectedMixerTarget_.kind == MixerTargetKind::Master)   // R11
        {
            out = engine::kMasterStripOwnerId;
            return true;
        }

        if (selectedMixerTarget_.index >= project_.buses.size())
            return false;
        out = project_.buses[selectedMixerTarget_.index].id;
        return true;
    }

    // M2: every automation lane whose TARGET is this entity (an FX insert owns its param lanes).
    // Callers remove them in the same transaction as the target itself.
    [[nodiscard]] std::vector<engine::AutomationLaneData> automationLanesOwnedBy (
        engine::EntityId ownerEntity) const
    {
        std::vector<engine::AutomationLaneData> owned;
        for (const engine::AutomationLaneData& lane : project_.automationLanes)
            if (lane.ownerEntity == ownerEntity)
                owned.push_back (lane);
        return owned;
    }

    [[nodiscard]] UiActionDispatchResult addFxInsertToSelectedStrip (engine::FxKind kind)
    {
        const UiActionId id = UiActionId::MixerFxInsertAdd;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId ownerId;
        if (! selectedMixerOwnerId (ownerId))
            return { id, { false, "no mixer strip selected" }, false };

        const engine::MixerStripState* const strip = engine::detail::findMixerStrip (project_, ownerId);
        if (strip == nullptr)
            return { id, { false, "selected strip missing" }, false };

        engine::Project nextProject = project_;
        const engine::EntityId insertId = allocateSessionEntityId (0xF1u, nextProject);
        engine::ProjectEditCommand command;
        command.verb = engine::ProjectEditVerb::AddFxInsert;
        command.fxOwnerId = ownerId;
        command.fxInsertId = insertId;
        command.fxKind = kind;
        command.fxEnabled = true;
        command.fxPosition = strip->fxChain.size();

        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (nextProject, command);
        if (! applied.applied())
        {
            // G3.8: a MIDI FX needs a Track's MIDI path — the refusal is named, never silent.
            if (applied.editStatus == engine::ProjectEditStatus::MidiFxNeedsTrack)
                reportStatus ("MIDI FX (Transpose, Scale, Arpeggiator, Chord) need a Track: a Bus has no MIDI path", true);
            return { id, state, false };
        }

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "FX edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult removeFxInsertFromSelectedStrip (std::size_t slotIndex)
    {
        const UiActionId id = UiActionId::MixerFxInsertRemove;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId ownerId;
        if (! selectedMixerOwnerId (ownerId))
            return { id, { false, "no mixer strip selected" }, false };

        const engine::MixerStripState* const strip = engine::detail::findMixerStrip (project_, ownerId);
        if (strip == nullptr || slotIndex >= strip->fxChain.size())
            return { id, { false, "no FX slot at index" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        engine::ProjectEditCommand command;
        command.verb = engine::ProjectEditVerb::RemoveFxInsert;
        command.fxOwnerId = ownerId;
        command.fxInsertId = strip->fxChain[slotIndex].id;

        // M2: automation lanes owned by this insert go WITH it, in the same undo step. Leaving them
        // behind makes the Project unprojectable, which turned this button into a dead click.
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        for (const engine::AutomationLaneData& lane : automationLanesOwnedBy (command.fxInsertId))
            if (! nextUndo.apply (nextProject,
                                  engine::ProjectEditCommand::removeAutomationLane (lane.id)).applied())
                return { id, state, false };
        if (! nextUndo.apply (nextProject, command).applied())
            return { id, state, false };
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "FX edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // E14: move an FX insert one step within the selected strip's chain (the first UI caller of
    // the engine's ReorderFxInsert verb). Out-of-range targets refuse honestly.
    [[nodiscard]] UiActionDispatchResult moveFxInsertOnSelectedStrip (std::size_t slotIndex, int delta)
    {
        const UiActionId id = UiActionId::MixerFxInsertReorder;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId ownerId;
        if (! selectedMixerOwnerId (ownerId))
            return { id, { false, "no mixer strip selected" }, false };

        const engine::MixerStripState* const strip = engine::detail::findMixerStrip (project_, ownerId);
        if (strip == nullptr || slotIndex >= strip->fxChain.size())
            return { id, { false, "no FX slot at index" }, false };

        const std::int64_t target = static_cast<std::int64_t> (slotIndex) + static_cast<std::int64_t> (delta);
        if (delta == 0 || target < 0 || target >= static_cast<std::int64_t> (strip->fxChain.size()))
            return { id, { false, "FX move target is outside the chain" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::reorderFxInsert (
                                  ownerId,
                                  strip->fxChain[slotIndex].id,
                                  static_cast<std::size_t> (target))).applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "FX edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // G4.2 cp7 / ADR-0050: a preset's complete setting onto one insert of the selected strip — every
    // parameter as one transaction group, so loading a preset is one undo step. The caller has already
    // decoded and validated the file; anything this kind does not accept still refuses here, whole.
    [[nodiscard]] UiActionDispatchResult applyFxPresetOnSelectedStrip (
        std::size_t slotIndex, const std::vector<std::pair<std::uint32_t, double>>& normalizedParams)
    {
        const UiActionId id = UiActionId::MixerFxInsertParamSet;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId ownerId;
        if (! selectedMixerOwnerId (ownerId))
            return { id, { false, "no mixer strip selected" }, false };

        const engine::MixerStripState* const strip = engine::detail::findMixerStrip (project_, ownerId);
        if (strip == nullptr || slotIndex >= strip->fxChain.size())
            return { id, { false, "no FX slot at index" }, false };

        const engine::FxInsert& insert = strip->fxChain[slotIndex];
        if (normalizedParams.empty())
            return { id, { false, "the preset has no parameters" }, false };
        for (const auto& [paramId, value] : normalizedParams)
            if (! engine::fxKindAcceptsParameterId (insert.kind, paramId) || ! engine::normalizedFxParamValueIsValid (value))
                return { id, { false, "the preset does not fit this effect" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        for (const auto& [paramId, value] : normalizedParams)
            if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setFxInsertParam (ownerId, insert.id, paramId, value)).applied())
                return { id, state, false };
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "FX edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // G4.4 (ADR-0051): a Compressor's Sidechain choices on the selected strip's slot — None, the Tracks,
    // the Buses (never the master); its own strip and any source that would loop the routing are listed
    // disabled. `selected` is the current key's index (0 = None). Empty when the slot is not a Compressor.
    struct UiSidechainChoice
    {
        engine::EntityId sourceId {};
        std::string name;
        bool enabled = true;
    };
    [[nodiscard]] std::vector<UiSidechainChoice> fxSidechainChoicesOnSelectedStrip (std::size_t slotIndex, int& selected) const
    {
        selected = 0;
        std::vector<UiSidechainChoice> choices;
        engine::EntityId ownerId;
        if (! selectedMixerOwnerId (ownerId))
            return choices;
        const engine::MixerStripState* const strip = engine::detail::findMixerStrip (project_, ownerId);
        if (strip == nullptr || slotIndex >= strip->fxChain.size() || strip->fxChain[slotIndex].kind != engine::FxKind::Compressor)
            return choices;
        const engine::EntityId current = strip->fxChain[slotIndex].sidechainSourceId;
        choices.push_back ({ {}, "None", true });
        const auto offer = [&] (engine::EntityId sourceId, const std::string& name)
        {
            if (sourceId == current)
                selected = static_cast<int> (choices.size());
            const bool usable = sourceId != ownerId && ! project_.stripSignalReaches (ownerId, sourceId);
            choices.push_back ({ sourceId, name, usable || sourceId == current });
        };
        for (const engine::Track& track : project_.tracks)
            offer (track.id, track.strip.name);
        for (const engine::Bus& bus : project_.buses)
            offer (bus.id, bus.strip.name);
        return choices;
    }

    // G4.4 (ADR-0051): key the selected strip's Compressor slot with a Track or Bus (an invalid source
    // clears it) — one undo step; a refusal says why on the status line.
    [[nodiscard]] UiActionDispatchResult setFxInsertSidechainOnSelectedStrip (std::size_t slotIndex, engine::EntityId sourceId)
    {
        const UiActionId id = UiActionId::MixerFxInsertSetSidechain;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId ownerId;
        if (! selectedMixerOwnerId (ownerId))
            return { id, { false, "no mixer strip selected" }, false };
        const engine::MixerStripState* const strip = engine::detail::findMixerStrip (project_, ownerId);
        if (strip == nullptr || slotIndex >= strip->fxChain.size())
            return { id, { false, "no FX slot at index" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject, engine::ProjectEditCommand::setFxInsertSidechain (ownerId, strip->fxChain[slotIndex].id, sourceId));
        if (! applied.applied())
        {
            if (applied.editStatus == engine::ProjectEditStatus::RoutingCycle)
                reportStatus ("Sidechain refused: that source already hears this compressor (it would loop)", true);
            else
                reportStatus ("Sidechain refused: a compressor listens to another track or bus, never its own strip or the master", true);
            return { id, { false, "sidechain refused" }, false };
        }
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "sidechain edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult toggleFxInsertEnabledOnSelectedStrip (std::size_t slotIndex)
    {
        const UiActionId id = UiActionId::MixerFxInsertToggle;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId ownerId;
        if (! selectedMixerOwnerId (ownerId))
            return { id, { false, "no mixer strip selected" }, false };

        const engine::MixerStripState* const strip = engine::detail::findMixerStrip (project_, ownerId);
        if (strip == nullptr || slotIndex >= strip->fxChain.size())
            return { id, { false, "no FX slot at index" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        engine::ProjectEditCommand command;
        command.verb = engine::ProjectEditVerb::SetFxInsertEnabled;
        command.fxOwnerId = ownerId;
        command.fxInsertId = strip->fxChain[slotIndex].id;
        command.fxEnabled = ! strip->fxChain[slotIndex].enabled;
        if (! nextUndo.apply (nextProject, command).applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "FX edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // Send routing on the SELECTED Track (ADR-0044): bus creation and per-track send rows are
    // undoable engine commands through the same adopt path as every other edit.
    [[nodiscard]] UiActionDispatchResult addBusToMixer()
    {
        const UiActionId id = UiActionId::MixerBusAdd;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        const engine::EntityId busId = allocateSessionEntityId (0xE1u, nextProject);
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addBus (busId, nextBusName (nextProject))).applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "bus edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // R13: sends live on a Track OR a Bus strip (buses route and send like tracks); Master has
    // none. The selected strip is the send owner.
    [[nodiscard]] bool selectedSendOwnerId (engine::EntityId& out) const noexcept
    {
        if (! context_.mixerTargetSelected)
            return false;

        if (selectedMixerTarget_.kind == MixerTargetKind::Track
            && selectedMixerTarget_.index < project_.tracks.size())
        {
            out = project_.tracks[selectedMixerTarget_.index].id;
            return true;
        }

        if (selectedMixerTarget_.kind == MixerTargetKind::Bus
            && selectedMixerTarget_.index < project_.buses.size())
        {
            out = project_.buses[selectedMixerTarget_.index].id;
            return true;
        }

        return false;
    }

    // R13: the selected send owner for the shell's enablement/self-exclusion laws (invalid when
    // the selection is missing or Master).
    [[nodiscard]] engine::EntityId selectedSendOwnerEntityId() const noexcept
    {
        engine::EntityId ownerId;
        return selectedSendOwnerId (ownerId) ? ownerId : engine::EntityId {};
    }

    [[nodiscard]] const std::vector<engine::SendRow>* findOwnerSends (engine::EntityId ownerId) const noexcept
    {
        if (const engine::Track* const track = findTrack (ownerId))
            return &track->sends;

        for (const engine::Bus& bus : project_.buses)
            if (bus.id == ownerId)
                return &bus.sends;

        return nullptr;
    }

    [[nodiscard]] std::vector<engine::SendRow> selectedTrackSends() const
    {
        engine::EntityId ownerId;
        if (! selectedSendOwnerId (ownerId))
            return {};

        const std::vector<engine::SendRow>* const sends = findOwnerSends (ownerId);
        return sends != nullptr ? *sends : std::vector<engine::SendRow> {};
    }

    [[nodiscard]] UiActionDispatchResult addSendOnSelectedTrack (std::size_t busIndex)
    {
        const UiActionId id = UiActionId::MixerSendAdd;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId trackId;
        if (! selectedSendOwnerId (trackId))
            return { id, { false, "no track strip selected" }, false };

        if (busIndex >= project_.buses.size())
            return { id, { false, "no bus at index" }, false };

        // R17: the strip paints exactly mixerSendVisibleRowCount send rows — a 5th send would
        // exist with no row to edit or remove it. The add REFUSES at the painted capacity with
        // an R4 reason (the run brief's recommended law: refuse honestly, don't scroll).
        if (const std::vector<engine::SendRow>* const ownerSends = findOwnerSends (trackId);
            ownerSends != nullptr && ownerSends->size() >= UiThemeLayout::mixerSendVisibleRowCount)
        {
            reportStatus ("Send refused: this strip already has "
                              + std::to_string (UiThemeLayout::mixerSendVisibleRowCount)
                              + " sends (the mixer's row capacity)",
                          true);
            return { id, { false, "send rows full" }, false };
        }

        engine::Project nextProject = project_;
        const engine::EntityId sendId = allocateSessionEntityId (0xE2u, nextProject);
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::addSend (
                trackId, sendId, project_.buses[busIndex].id,
                engine::SendTap::PostFader, 1.0f));
        if (! applied.applied())
        {
            // R13: the routing DAG law refuses a loop honestly, with the reason painted (R4).
            if (applied.editStatus == engine::ProjectEditStatus::RoutingCycle)
                reportStatus ("Send refused: routing to " + project_.buses[busIndex].strip.name
                                  + " would loop the signal back into itself",
                              true);
            return { id, state, false };
        }

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "send edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // E18: flip a send's tap point (pre/post fader) through the undoable SetSendTap verb.
    [[nodiscard]] UiActionDispatchResult toggleSendTapOnSelectedTrack (std::size_t sendIndex)
    {
        const UiActionId id = UiActionId::MixerSendSetTap;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId trackId;
        if (! selectedSendOwnerId (trackId))
            return { id, { false, "no track strip selected" }, false };

        const std::vector<engine::SendRow>* const ownerSends = findOwnerSends (trackId);
        if (ownerSends == nullptr || sendIndex >= ownerSends->size())
            return { id, { false, "no send at index" }, false };

        const engine::SendRow& send = (*ownerSends)[sendIndex];
        const engine::SendTap nextTap = send.tap == engine::SendTap::PostFader
            ? engine::SendTap::PreFader
            : engine::SendTap::PostFader;

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::setSendTap (trackId, send.id, nextTap)).applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "send edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // E18: re-route a send to another bus as remove+add in ONE undo group, preserving the send's
    // id, tap, and level. Routing to the send's current bus refuses as a no-op.
    [[nodiscard]] UiActionDispatchResult setSendDestinationOnSelectedTrack (std::size_t sendIndex,
                                                                            std::size_t busIndex)
    {
        const UiActionId id = UiActionId::MixerSendSetDestination;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId trackId;
        if (! selectedSendOwnerId (trackId))
            return { id, { false, "no track strip selected" }, false };

        const std::vector<engine::SendRow>* const ownerSends = findOwnerSends (trackId);
        if (ownerSends == nullptr || sendIndex >= ownerSends->size() || busIndex >= project_.buses.size())
            return { id, { false, "no send or bus at index" }, false };

        const engine::SendRow send = (*ownerSends)[sendIndex];
        if (send.busId == project_.buses[busIndex].id)
            return { id, { false, "send already routes there" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::removeSend (trackId, send.id)).applied())
            return { id, state, false };
        const engine::ProjectEditApplyResult rerouted = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::addSend (
                trackId, send.id, project_.buses[busIndex].id,
                send.tap, send.linearGain));
        if (! rerouted.applied())
        {
            // R13: a re-route that would loop is refused with a painted reason (R4); the whole
            // grouped edit is discarded, so the original send stays exactly as it was.
            if (rerouted.editStatus == engine::ProjectEditStatus::RoutingCycle)
                reportStatus ("Send refused: routing to " + project_.buses[busIndex].strip.name
                                  + " would loop the signal back into itself",
                              true);
            return { id, state, false };
        }
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "send edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult removeSendOnSelectedTrack (std::size_t sendIndex)
    {
        const UiActionId id = UiActionId::MixerSendRemove;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId trackId;
        if (! selectedSendOwnerId (trackId))
            return { id, { false, "no track strip selected" }, false };

        const std::vector<engine::SendRow>* const ownerSends = findOwnerSends (trackId);
        if (ownerSends == nullptr || sendIndex >= ownerSends->size())
            return { id, { false, "no send at index" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;

        // M2: SendLevel lanes address sends by ORDINAL, so removing a send both orphans the lane
        // that pointed at it and would silently hand every later lane a DIFFERENT send row. In one
        // undo step: drop the removed send's lane, then re-seat each later lane one ordinal down
        // (remove + re-add with its own breakpoints, keeping its lane id).
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };

        std::vector<engine::AutomationLaneData> reseated;
        for (const engine::AutomationLaneData& lane : project_.automationLanes)
        {
            if (lane.role != engine::AutomationTargetRole::SendLevel || ! (lane.ownerEntity == trackId))
                continue;
            if (static_cast<std::size_t> (lane.paramId) < sendIndex)
                continue;

            if (! nextUndo.apply (nextProject,
                                  engine::ProjectEditCommand::removeAutomationLane (lane.id)).applied())
                return { id, state, false };

            if (static_cast<std::size_t> (lane.paramId) > sendIndex)
            {
                engine::AutomationLaneData moved = lane;
                moved.paramId = lane.paramId - 1u;
                reseated.push_back (std::move (moved));
            }
        }

        for (const engine::AutomationLaneData& lane : reseated)
        {
            if (! nextUndo.apply (nextProject,
                                  engine::ProjectEditCommand::addAutomationLane (
                                      lane.id, lane.ownerEntity, lane.role, lane.paramId)).applied())
                return { id, state, false };

            for (const engine::AutomationBreakpoint& point : lane.points)
                if (! nextUndo.apply (nextProject,
                                      engine::ProjectEditCommand::addAutomationBreakpoint (
                                          lane.id, point.tick, point.value, point.curveType)).applied())
                    return { id, state, false };
        }

        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::removeSend (
                                  trackId, (*ownerSends)[sendIndex].id)).applied())
            return { id, state, false };
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "send edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // M3: route the selected Track's MAIN output. An invalid busId means master (the default);
    // otherwise the bus must exist. This is a submix group, not a parallel send: the whole strip
    // lands on the bus and the bus's fader/FX carry it.
    // G3.1 / ADR-0047: the selected Track's instrument slot — the kind (the chooser) and one
    // normalized parameter (a panel row). Every edit is an undoable Track verb; a knob drag
    // coalesces inside its gesture group (E21). An instrument edit rebuilds the graph (the live
    // knob post is recorded for later); the panel reads the value back from the project.
    [[nodiscard]] const engine::Track* selectedTrackForInstrument() const noexcept
    {
        engine::EntityId trackId;
        if (! selectedSendOwnerId (trackId))
            return nullptr;
        return project_.findTrack (trackId);
    }

    // G3.2 / ADR-0047: audition - a live note through the selected Track's Instrument, transport playing or
    // stopped (the piano roll's keyboard column, a note press, a pencil-added note). Posts to the live note
    // lane; false when no Track with an Instrument is selected, the key is off the keyboard, the engine is
    // absent, or the lane is full. Not an edit: nothing to undo, nothing on the status line.
    [[nodiscard]] bool auditionNote (std::int16_t key, bool on, double normalizedVelocity = 0.8) noexcept
    {
        // The roll's clip names the Track first (the roll is where the press lands); else the selected
        // strip. Every Track that owns MIDI carries an Instrument node (ADR-0047), whatever its kind.
        const engine::Track* track = nullptr;
        for (const engine::MidiClip& clip : project_.midiClips)
            if (clip.id == selectedMidiClipId_)
            {
                track = project_.findTrack (clip.trackId);
                break;
            }
        if (track == nullptr)
            track = selectedTrackForInstrument();
        if (playback_ == nullptr || track == nullptr || key < 0 || key > 127)
            return false;

        engine::Event event;
        event.type = on ? engine::EventType::NoteOn : engine::EventType::NoteOff;
        event.voice.key = key;
        event.voice.channel = 0;
        event.voice.noteId = key;
        event.payload.note.normalizedVelocity = on ? std::clamp (normalizedVelocity, 0.0, 1.0) : 0.0;
        event.payload.note.targetNode =
            engine::projectMixerNodeIdForTrack (track->id, engine::ProjectMixerNodeRole::Instrument);
        return playback_->postLiveEvent (event);
    }

    // G3.10: MIDI input and thru. postMidiInputNote runs on the DEVICE thread: it touches nothing but
    // the queue (no model state, no allocation, no lock); the queue stamps the thru target the control
    // thread keeps current (updateMidiThruTarget — the selected Track's Instrument, or 0).
    [[nodiscard]] bool postMidiInputNote (bool on, int key, double normalizedVelocity, int channel = 0) noexcept
    {
        if (key < 0 || key > 127)
            return false;
        engine::Event event;
        event.type = on ? engine::EventType::NoteOn : engine::EventType::NoteOff;
        event.voice.key = static_cast<std::int16_t> (key);
        event.voice.channel = static_cast<std::int16_t> (std::clamp (channel, 0, 15));
        event.voice.noteId = key;
        event.payload.note.normalizedVelocity = on ? std::clamp (normalizedVelocity, 0.0, 1.0) : 0.0;
        event.payload.note.pitchNote = static_cast<double> (key);
        event.payload.note.targetNode = 0;   // the queue stamps the thru target on the audio thread
        return midiInput_.push (event);
    }

    void updateMidiThruTarget() noexcept
    {
        const engine::Track* const track = selectedTrackForInstrument();
        midiInput_.setThruTarget (track != nullptr && context_.projectLoaded
                                      ? engine::projectMixerNodeIdForTrack (track->id, engine::ProjectMixerNodeRole::Instrument)
                                      : 0u);
    }

    [[nodiscard]] const engine::MidiInputQueue& midiInputQueue() const noexcept { return midiInput_; }
    [[nodiscard]] std::uint32_t midiInputDrained() const noexcept { return playback_ != nullptr ? playback_->midiInputDrained() : 0u; }

    [[nodiscard]] UiActionDispatchResult setInstrumentOnSelectedTrack (engine::TrackInstrumentKind kind)
    {
        const UiActionId id = UiActionId::TrackSetInstrument;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId trackId;
        if (! selectedSendOwnerId (trackId) || project_.findTrack (trackId) == nullptr)
            return { id, { false, "no track selected" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setTrackInstrument (trackId, kind)).applied())
            return { id, { false, "instrument refused" }, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "instrument did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // G3.9 / ADR-0048: a WAV onto a Sampler pad of the selected Track — the file becomes a Project Asset
    // exactly like a Clip import (the bundle's content-hashed copy, the model's decoded table), then the
    // pad row is set (one-shot at its own key, named from the file) as the one undoable act.
    [[nodiscard]] UiAppImportResult importSamplerPadFromSource (const std::filesystem::path& sourcePath,
                                                                UiDecodedAsset decoded,
                                                                std::int16_t padKey)
    {
        UiAppImportResult result;
        engine::EntityId trackId;
        const engine::Track* const track = selectedSendOwnerId (trackId) ? project_.findTrack (trackId) : nullptr;
        if (track == nullptr)
        {
            reportStatus ("Sampler pad: select a Track first", true);
            result.status = UiAppImportStatus::InvalidDecodedAudio;
            return result;
        }
        if (! bundleDb_.isOpen())
        {
            reportStatus ("Sampler pad: no project is open", true);
            result.status = UiAppImportStatus::NoBundleOpen;
            return result;
        }
        if (! decodedAudioIsValid (decoded))
        {
            reportStatus ("Sampler pad refused: " + yesdaw::io::utf8Text (sourcePath.filename()) + " is not usable audio", true);
            result.status = UiAppImportStatus::InvalidDecodedAudio;
            return result;
        }
        if (! io::importSampleRateSupported (decoded.sampleRate.hz))   // ADR-0055: a cross-rate pad plays its view
        {
            reportStatus ("Sampler pad refused: " + yesdaw::io::utf8Text (sourcePath.filename()) + ": unsupported sample rate ("
                              + std::to_string (static_cast<long long> (decoded.sampleRate.hz)) + " Hz)",
                          true);
            result.status = UiAppImportStatus::SampleRateMismatch;
            return result;
        }
        engine::Asset imported;
        const persistence::AssetImportRequest request { sourcePath, allocateSessionEntityId (0xA7u), decoded.frames, decoded.sampleRate, decoded.channels };
        result.bundleResult = bundleDb_.importAssetBytes (request, imported);
        if (! result.bundleResult.ok())
        {
            reportStatus ("Sampler pad failed: could not copy " + yesdaw::io::utf8Text (sourcePath.filename()) + " into the project bundle", true);
            result.status = UiAppImportStatus::AssetImportFailed;
            return result;
        }
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (nextProject.findAsset (imported.id) == nullptr)
            nextProject.assets.push_back (imported);
        engine::SamplerPad pad;
        pad.key = std::clamp<std::int16_t> (padKey, 0, 127);
        pad.assetId = imported.id;
        pad.rootKey = pad.key;
        pad.oneShot = true;
        pad.gain = 1.0;
        pad.setName (yesdaw::io::utf8Text (sourcePath.stem()));
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setSamplerPad (trackId, pad)).applied()
            || ! nextProject.hasValidAssetClipIndirection())
        {
            reportStatus ("Sampler pad failed: " + yesdaw::io::utf8Text (sourcePath.filename()) + " produced an invalid project", true);
            result.status = UiAppImportStatus::InvalidDecodedAudio;
            return result;
        }
        decoded.assetId = imported.id;
        std::vector<UiDecodedAsset> previousDecoded = decodedAssets_;
        upsertDecodedAsset (decodedAssets_, std::move (decoded));
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
        {
            decodedAssets_ = std::move (previousDecoded);
            reportStatus ("Sampler pad failed: the project could not be saved or rebuilt", true);
            result.status = UiAppImportStatus::ProjectWriteFailed;
            return result;
        }
        enqueueWaveformBuildsForDecodedAssets();
        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        reportStatus ("Pad " + std::string (yesdaw::ui::pianoRollKeyName (pad.key)) + ": " + std::string (pad.nameView()), false);
        result.status = UiAppImportStatus::Ok;
        return result;
    }

    [[nodiscard]] UiActionDispatchResult clearSamplerPadOnSelectedTrack (std::int16_t padKey)
    {
        const UiActionId id = UiActionId::SamplerPadClear;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        engine::EntityId trackId;
        const engine::Track* const track = selectedSendOwnerId (trackId) ? project_.findTrack (trackId) : nullptr;
        if (track == nullptr || track->findSamplerPad (padKey) == nullptr)
            return { id, { false, "no sampler pad on that key" }, false };
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::clearSamplerPad (trackId, padKey)).applied())
            return { id, { false, "sampler pad refused" }, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "sampler pad did not persist" }, false };
        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult toggleSamplerPadModeOnSelectedTrack (std::int16_t padKey)
    {
        const UiActionId id = UiActionId::SamplerPadModeToggle;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        engine::EntityId trackId;
        const engine::Track* const track = selectedSendOwnerId (trackId) ? project_.findTrack (trackId) : nullptr;
        const engine::SamplerPad* const existing = track != nullptr ? track->findSamplerPad (padKey) : nullptr;
        if (existing == nullptr)
            return { id, { false, "no sampler pad on that key" }, false };
        engine::SamplerPad pad = *existing;
        pad.oneShot = ! pad.oneShot;
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setSamplerPad (trackId, pad)).applied())
            return { id, { false, "sampler pad refused" }, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "sampler pad did not persist" }, false };
        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        reportStatus ("Pad " + std::string (yesdaw::ui::pianoRollKeyName (pad.key)) + ": " + (pad.oneShot ? "one-shot" : "pitched"), false);
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult setInstrumentParamOnSelectedTrack (std::uint32_t paramId, double normalizedValue)
    {
        const UiActionId id = UiActionId::TrackInstrumentParamSet;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId trackId;
        const engine::Track* const track = selectedSendOwnerId (trackId) ? project_.findTrack (trackId) : nullptr;
        if (track == nullptr)
            return { id, { false, "no track selected" }, false };
        if (! engine::instrumentKindAcceptsParameterId (track->instrumentKind, paramId))
            return { id, { false, "instrument does not accept parameter" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setTrackInstrumentParam (trackId, paramId, normalizedValue)).applied())
            return { id, { false, "instrument parameter refused" }, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "instrument parameter did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // A new bus's name: "Bus N", N the bus count + 1, stepping past a name already taken (a removed or
    // renamed bus never makes two strips read the same).
    [[nodiscard]] static std::string nextBusName (const engine::Project& project)
    {
        for (std::size_t n = project.buses.size() + 1u;; ++n)
        {
            const std::string name = "Bus " + std::to_string (n);
            if (std::none_of (project.buses.begin(), project.buses.end(),
                              [&name] (const engine::Bus& bus) { return bus.strip.name == name; }))
                return name;
        }
    }

    // G4.3: Send to New Bus — a bus that does not exist yet and the selected strip's post-fader send to it,
    // as ONE undo step. The send-row capacity refuses before anything is made.
    [[nodiscard]] UiActionDispatchResult addSendToNewBusOnSelectedStrip()
    {
        const UiActionId id = UiActionId::MixerSendAddNewBus;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId ownerId;
        if (! selectedSendOwnerId (ownerId))
            return { id, { false, "no track or bus strip selected" }, false };
        if (const std::vector<engine::SendRow>* const ownerSends = findOwnerSends (ownerId);
            ownerSends != nullptr && ownerSends->size() >= UiThemeLayout::mixerSendVisibleRowCount)
        {
            reportStatus ("Send refused: this strip already has "
                              + std::to_string (UiThemeLayout::mixerSendVisibleRowCount)
                              + " sends (the mixer's row capacity)",
                          true);
            return { id, { false, "send rows full" }, false };
        }

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::EntityId busId = allocateSessionEntityId (0xE1u, nextProject);
        const std::string name = nextBusName (nextProject);
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addBus (busId, name)).applied())
            return { id, state, false };
        const engine::EntityId sendId = allocateSessionEntityId (0xE2u, nextProject);
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addSend (ownerId, sendId, busId,
                                                                              engine::SendTap::PostFader, 1.0f)).applied())
            return { id, state, false };
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "send edit did not persist" }, false };

        reportStatus ("Sent to new " + name, false);
        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // G4.3: Route to New Bus — a new bus and the selected strip's main output routed to it, ONE undo step.
    [[nodiscard]] UiActionDispatchResult routeSelectedStripToNewBus()
    {
        const UiActionId id = UiActionId::MixerTrackRouteToNewBus;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId ownerId;
        if (! selectedSendOwnerId (ownerId))
            return { id, { false, "no track or bus strip selected" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::EntityId busId = allocateSessionEntityId (0xE1u, nextProject);
        const std::string name = nextBusName (nextProject);
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addBus (busId, name)).applied())
            return { id, state, false };
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setTrackOutput (ownerId, busId)).applied())
            return { id, { false, "track output refused" }, false };
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "track output did not persist" }, false };

        reportStatus ("Routed to new " + name, false);
        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult setOutputOnSelectedTrack (engine::EntityId busId)
    {
        const UiActionId id = UiActionId::MixerTrackSetOutput;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId trackId;
        if (! selectedSendOwnerId (trackId))
            return { id, { false, "no track strip selected" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject, engine::ProjectEditCommand::setTrackOutput (trackId, busId));
        if (! applied.applied())
        {
            // R13: a bus output that would loop is refused with a painted reason (R4).
            if (applied.editStatus == engine::ProjectEditStatus::RoutingCycle)
            {
                const engine::Bus* const destBus = project_.findBus (busId);
                reportStatus ("Output refused: routing to "
                                  + (destBus != nullptr ? destBus->strip.name : std::string { "that bus" })
                                  + " would loop the signal back into itself",
                              true);
            }
            return { id, { false, "track output refused" }, false };
        }

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "track output did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // N6: the persisted, undoable, coalescable row height for ANY track by id (a rail drag
    // targets the row under the pointer, not necessarily the selected strip). No UiActionId —
    // like the automation mode chooser, a row-boundary drag has no natural keyboard shortcut;
    // enablement is decided directly (the track must exist).
    [[nodiscard]] UiActionDispatchResult setTrackHeight (engine::EntityId trackId, int heightPx)
    {
        constexpr UiActionId id = UiActionId::Count;
        if (! context_.projectLoaded || findTrack (trackId) == nullptr)
            return { id, { false, "track not found" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::setTrackHeight (trackId, heightPx)).applied())
            return { id, { false, "invalid track height" }, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "track height did not persist" }, false };

        ++context_.commandDispatchCount;
        return { id, {}, true };
    }

    // N7: the persisted, undoable colour for ANY track by id (a swatch picker targets the row it
    // was opened from, not necessarily the selected strip). No UiActionId — like the row-resize
    // drag, a swatch click has no natural keyboard shortcut; enablement is decided directly (the
    // track must exist). colour == engine::kTrackColourUnset clears back to no override.
    [[nodiscard]] UiActionDispatchResult setTrackColour (engine::EntityId trackId, std::uint32_t colour)
    {
        constexpr UiActionId id = UiActionId::Count;
        if (! context_.projectLoaded || findTrack (trackId) == nullptr)
            return { id, { false, "track not found" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::setTrackColour (trackId, colour)).applied())
            return { id, { false, "invalid track colour" }, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "track colour did not persist" }, false };

        ++context_.commandDispatchCount;
        return { id, {}, true };
    }

    // The selected strip's current main-output destination (invalid = master). R13: the owner
    // may be a Track or a Bus.
    [[nodiscard]] engine::EntityId selectedTrackOutputBusId() const noexcept
    {
        engine::EntityId ownerId;
        if (! selectedSendOwnerId (ownerId))
            return {};

        if (const engine::Track* const track = findTrack (ownerId))
            return track->outputBusId;

        for (const engine::Bus& bus : project_.buses)
            if (bus.id == ownerId)
                return bus.outputBusId;

        return {};
    }

    [[nodiscard]] UiActionDispatchResult setSendLevelOnSelectedTrack (std::size_t sendIndex, float linearGain)
    {
        const UiActionId id = UiActionId::MixerSendSetLevel;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId trackId;
        if (! selectedSendOwnerId (trackId))
            return { id, { false, "no track strip selected" }, false };

        const std::vector<engine::SendRow>* const ownerSends = findOwnerSends (trackId);
        if (ownerSends == nullptr || sendIndex >= ownerSends->size())
            return { id, { false, "no send at index" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::setSendLevel (
                                  trackId, (*ownerSends)[sendIndex].id, linearGain)).applied())
            return { id, state, false };

        // R12: a send level is a live gain on the send's own compiled FaderNode. The production
        // send ordinal IS the index in the owner's sends (the options sendRoutes test seam is
        // empty in the shell), and the id law is owner-generic — R13 bus sends ride this exact
        // path. SendLevel automation lanes address the same ordinal, so an automated send falls
        // back to the rebuild path exactly like an automated fader.
        if (canTakeScalarEditLive()
            && ! automationLaneExistsFor (trackId, engine::AutomationTargetRole::SendLevel,
                                          static_cast<std::uint32_t> (sendIndex)))
        {
            LiveScalarDelta delta;
            delta.gain = LiveScalarDelta::GainPost {
                engine::projectMixerSendLevelNodeIdForTrack (
                    trackId, static_cast<std::uint32_t> (sendIndex)),
                linearGain };
            if (! adoptScalarEditLive (std::move (nextProject), std::move (nextUndo), delta))
                return { id, { false, "send edit did not persist" }, false };
        }
        else if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "send edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // FX parameter editing (usable-DAW P1): one undoable SetFxInsertParam per committed gesture.
    [[nodiscard]] UiActionDispatchResult setFxInsertParamOnSelectedStrip (std::size_t slotIndex,
                                                                          std::uint32_t paramId,
                                                                          double normalizedValue)
    {
        const UiActionId id = UiActionId::MixerFxInsertParamSet;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::EntityId ownerId;
        if (! selectedMixerOwnerId (ownerId))
            return { id, { false, "no mixer strip selected" }, false };

        const engine::MixerStripState* const strip = engine::detail::findMixerStrip (project_, ownerId);
        if (strip == nullptr || slotIndex >= strip->fxChain.size())
            return { id, { false, "no FX slot at index" }, false };

        if (! engine::fxKindAcceptsParameterId (strip->fxChain[slotIndex].kind, paramId))
            return { id, { false, "FX kind does not accept parameter" }, false };

        const engine::FxInsert& insert = strip->fxChain[slotIndex];
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditCommand command = engine::ProjectEditCommand::setFxInsertParam (
            ownerId, insert.id, paramId, normalizedValue);
        if (! nextUndo.apply (nextProject, command).applied())
            return { id, state, false };

        // R12: an FX param rides the live lane to the insert's own compiled node. A DISABLED
        // insert persists the value but posts nothing — its live node keeps the transparent
        // factory defaults, one law with applyFxInsertParams (bypass toggling stays a rebuild).
        // A param with an automation lane falls back to the rebuild path (automation owns it).
        if (canTakeScalarEditLive()
            && ! automationLaneExistsFor (insert.id, engine::AutomationTargetRole::FxInsertParam, paramId))
        {
            LiveScalarDelta delta;
            if (insert.enabled)
                delta.fxParam = LiveScalarDelta::FxPost {
                    engine::projectMixerNodeIdForEntity (insert.id, engine::ProjectMixerNodeRole::Fx),
                    paramId,
                    normalizedValue };
            if (! adoptScalarEditLive (std::move (nextProject), std::move (nextUndo), delta))
                return { id, { false, "FX edit did not persist" }, false };
        }
        else if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "FX edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // Current normalized value of an FX param on the selected strip (spec default when unset).
    [[nodiscard]] double fxInsertParamValueOnSelectedStrip (std::size_t slotIndex, std::uint32_t paramId) const
    {
        engine::EntityId ownerId;
        if (! selectedMixerOwnerId (ownerId))
            return 0.0;

        const engine::MixerStripState* const strip = engine::detail::findMixerStrip (project_, ownerId);
        if (strip == nullptr || slotIndex >= strip->fxChain.size())
            return 0.0;

        const engine::FxInsert& insert = strip->fxChain[slotIndex];
        for (const auto& [id_, value] : insert.normalizedParams)
            if (id_ == paramId)
                return value;

        return engine::normalizedDefault (engine::fxParamSpecForKind (insert.kind, paramId));
    }

    // The selected strip's FX chain for UI display (empty when no selection).
    [[nodiscard]] std::vector<engine::FxInsert> selectedStripFxChain() const
    {
        engine::EntityId ownerId;
        if (! selectedMixerOwnerId (ownerId))
            return {};

        const engine::MixerStripState* const strip = engine::detail::findMixerStrip (project_, ownerId);
        return strip != nullptr ? strip->fxChain : std::vector<engine::FxInsert> {};
    }

    // User-defined loop region (usable-DAW P1): shift-drag on the ruler sets the transport loop to an
    // arbitrary frame range; the loop toggle then clears/re-enables it.
    [[nodiscard]] UiActionDispatchResult setPlaybackLoopRegion (std::int64_t startFrame, std::int64_t endFrame)
    {
        const UiActionId id = UiActionId::TransportToggleLoop;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (playback_ == nullptr || startFrame < 0 || endFrame <= startFrame)
            return { id, { false, "loop region must be a positive range" }, false };

        if (! playback_->setLoop (startFrame, endFrame))
            return { id, { false, "loop region rejected" }, false };

        drainTransport (*playback_);
        refreshTransportSnapshot();
        context_.loopEnabled = true;
        if (! persistLoopRegionFromPlayback())
            return { id, { false, "loop region did not persist" }, false };
        ++context_.commandDispatchCount;
        return { id, state, true };
    }

    [[nodiscard]] std::int64_t playbackLoopStartFrame() const noexcept
    {
        return playback_ != nullptr ? playback_->loopStartFrame() : 0;
    }

    [[nodiscard]] std::int64_t playbackLoopEndFrame() const noexcept
    {
        return playback_ != nullptr ? playback_->loopEndFrame() : 0;
    }

    // Ruler range selection (parity item 25): plain ruler drag paints a transient time range.
    // It is honestly view/transport state — never persisted — so it lives beside the loop region,
    // converts to it on Shift+L, and stands in for it as the export "Loop Region" source when set.
    [[nodiscard]] bool setTimelineRangeSelection (std::int64_t startFrame, std::int64_t endFrame)
    {
        if (! context_.projectLoaded || startFrame < 0 || endFrame <= startFrame)
            return false;

        timelineRangeStartFrame_ = startFrame;
        timelineRangeEndFrame_ = endFrame;
        context_.timelineRangeSelected = true;
        return true;
    }

    void clearTimelineRangeSelection() noexcept
    {
        timelineRangeStartFrame_ = -1;
        timelineRangeEndFrame_ = -1;
        context_.timelineRangeSelected = false;
    }

    [[nodiscard]] std::int64_t timelineRangeStartFrame() const noexcept { return timelineRangeStartFrame_; }
    [[nodiscard]] std::int64_t timelineRangeEndFrame() const noexcept { return timelineRangeEndFrame_; }

    // G2.15: the tempo and meter MAPS at the playhead. The playhead's tick comes from the compiled
    // map's inverse (frame -> tick); "in force" is the change at or before that tick (the head when
    // none is later). The tempo field edits the change in force, so the head is what it always was
    // while the playhead sits before any later change.
    [[nodiscard]] bool compiledTempoMap (engine::CompiledTempoMap& out) const
    {
        return engine::CompiledTempoMap::build (
            engine::TempoMapView { project_.tempoMap.data(), project_.tempoMap.size() }, project_.sampleRate, out);
    }

    [[nodiscard]] std::optional<engine::Tick> playheadTick() const
    {
        engine::CompiledTempoMap compiled;
        engine::Tick tick = 0;
        if (! project_.sampleRate.isValid() || ! compiledTempoMap (compiled)
            || ! compiled.tickForFrame (static_cast<double> (std::max<std::int64_t> (0, context_.playheadFrame)), tick))
            return std::nullopt;
        return tick;
    }

    // The change a tempo edit targets: an open drag's own (UI correctness pass 2b), else the one in force at the playhead.
    [[nodiscard]] const engine::TempoChange* tempoChangeForTempoEdit() const
    {
        if (tempoGestureTick_)
            for (const engine::TempoChange& change : project_.tempoMap)
                if (change.tick == *tempoGestureTick_)
                    return &change;
        return tempoChangeInForceAtPlayhead();
    }

    [[nodiscard]] const engine::TempoChange* tempoChangeInForceAtPlayhead() const
    {
        const std::optional<engine::Tick> tick = playheadTick();
        if (! tick || project_.tempoMap.empty())
            return nullptr;
        const engine::TempoChange* inForce = &project_.tempoMap.front();
        for (const engine::TempoChange& change : project_.tempoMap)
            if (change.tick <= *tick)
                inForce = &change;
        return inForce;
    }

    [[nodiscard]] const engine::MeterChange* meterChangeInForceAtPlayhead() const
    {
        const std::optional<engine::Tick> tick = playheadTick();
        if (! tick || project_.meterMap.empty())
            return nullptr;
        const engine::MeterChange* inForce = &project_.meterMap.front();
        for (const engine::MeterChange& change : project_.meterMap)
            if (change.tick <= *tick)
                inForce = &change;
        return inForce;
    }

    [[nodiscard]] double tempoAtPlayhead() const
    {
        const engine::TempoChange* const change = tempoChangeInForceAtPlayhead();
        return change != nullptr ? change->bpm : (project_.tempoMap.empty() ? 120.0 : project_.tempoMap.front().bpm);
    }

    [[nodiscard]] UiActionDispatchResult applyMapEdit (UiActionId id, const engine::ProjectEditCommand& command)
    {
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, command).applied())
            return { id, { false, "map edit refused" }, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "map edit did not persist" }, false };
        refreshSnapGrid();
        applyMetronomeToPlayback();
        syncProjectEditContext();
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult addTempoChangeAtPlayhead()
    {
        const UiActionId id = UiActionId::TimelineTempoChangeAdd;
        const std::optional<engine::Tick> tick = playheadTick();
        if (! tick)
            return { id, { false, "no tempo map at the playhead" }, false };
        return applyMapEdit (id, engine::ProjectEditCommand::addTempoChange (*tick, tempoAtPlayhead(), engine::TempoCurve::Jump));
    }

    [[nodiscard]] UiActionDispatchResult removeTempoChangeAtPlayhead()
    {
        const UiActionId id = UiActionId::TimelineTempoChangeRemove;
        const engine::TempoChange* const change = tempoChangeInForceAtPlayhead();
        if (change == nullptr || change->tick <= 0)
            return { id, { false, "no tempo change at the playhead (the head tempo stays)" }, false };
        return applyMapEdit (id, engine::ProjectEditCommand::removeTempoChange (change->tick));
    }

    [[nodiscard]] UiActionDispatchResult toggleTempoRampAtPlayhead()
    {
        const UiActionId id = UiActionId::TimelineTempoChangeToggleRamp;
        const engine::TempoChange* const change = tempoChangeInForceAtPlayhead();
        if (change == nullptr)
            return { id, { false, "no tempo map at the playhead" }, false };
        const engine::TempoCurve next = change->curveToNext == engine::TempoCurve::LinearRamp
                                          ? engine::TempoCurve::Jump : engine::TempoCurve::LinearRamp;
        return applyMapEdit (id, engine::ProjectEditCommand::addTempoChange (change->tick, change->bpm, next));
    }

    [[nodiscard]] UiActionDispatchResult addMeterChangeAtPlayhead()
    {
        const UiActionId id = UiActionId::TimelineMeterChangeAdd;
        const std::optional<engine::Tick> tick = playheadTick();
        if (! tick)
            return { id, { false, "no tempo map at the playhead" }, false };
        const engine::MeterChange* const meter = meterChangeInForceAtPlayhead();
        return applyMapEdit (id, engine::ProjectEditCommand::addMeterChange (*tick,
                                                                           meter != nullptr ? meter->numerator : 4,
                                                                           meter != nullptr ? meter->denominator : 4));
    }

    [[nodiscard]] UiActionDispatchResult removeMeterChangeAtPlayhead()
    {
        const UiActionId id = UiActionId::TimelineMeterChangeRemove;
        const engine::MeterChange* const meter = meterChangeInForceAtPlayhead();
        if (meter == nullptr || meter->tick <= 0)
            return { id, { false, "no meter change at the playhead (the head meter stays)" }, false };
        return applyMapEdit (id, engine::ProjectEditCommand::removeMeterChange (meter->tick));
    }

    [[nodiscard]] UiActionDispatchResult setProjectTempoBpm (double bpm)
    {
        const UiActionId id = UiActionId::TransportSetTempo;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        // G2.15: the field edits the change in force at the playhead (the head before any later change); during a drag,
        // the change the drag started on (UI correctness pass 2b).
        const engine::TempoChange* const inForce = tempoChangeForTempoEdit();
        const engine::ProjectEditCommand command = inForce != nullptr && inForce->tick > 0
            ? engine::ProjectEditCommand::addTempoChange (inForce->tick, bpm, inForce->curveToNext)
            : engine::ProjectEditCommand::setProjectTempo (bpm);
        if (! nextUndo.apply (nextProject, command).applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "tempo edit did not persist" }, false };

        refreshSnapGrid();
        applyMetronomeToPlayback();
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult setProjectMeterSignature (std::uint16_t numerator,
                                                                   std::uint16_t denominator)
    {
        const UiActionId id = UiActionId::TransportSetMeter;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setProjectMeter (numerator, denominator)).applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "meter edit did not persist" }, false };

        refreshSnapGrid();
        applyMetronomeToPlayback();
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult toggleFirstTrackFxSlotEnabled()
    {
        const UiActionId id = UiActionId::MixerToggleFirstFxSlotEnabled;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (project_.tracks.empty() || project_.tracks.front().strip.fxChain.empty())
            return { id, { false, "no first Track FX slot" }, false };

        const engine::EntityId ownerId = project_.tracks.front().id;
        const engine::FxInsert& firstInsert = project_.tracks.front().strip.fxChain.front();

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::setFxInsertEnabled (ownerId, firstInsert.id, ! firstInsert.enabled));

        if (! applied.applied())
            return { id, state, false };

        if (decodedAssets_.empty() && project_.clips.empty() && nextProject.clips.empty())
        {
            if (! adoptEditedProjectWithoutPlaybackRebuild (std::move (nextProject), std::move (nextUndo)))
                return { id, { false, "FX slot edit did not persist" }, false };
        }
        else if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
        {
            return { id, { false, "FX slot edit did not persist" }, false };
        }

        showMixerTab();
        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult setFirstTrackFirstSendLevel()
    {
        const UiActionId id = UiActionId::MixerSetFirstSendLevel;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const engine::AutomationLaneData* const lane = firstTrackFirstSendAutomationLane();
        if (lane == nullptr)
            return { id, { false, "first Track send level lane missing" }, false };

        if (lane->points.empty())
            return { id, { false, "first Track send level lane has no breakpoints" }, false };

        const engine::Tick tick = lane->points.back().tick;
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::setAutomationBreakpointValue (
                lane->id, tick, kFirstTrackSendLevelEditValue));

        if (! applied.applied())
            return { id, state, false };

        if (canAdoptEditWithoutPlaybackRebuild (nextProject))
        {
            if (! adoptEditedProjectWithoutPlaybackRebuild (std::move (nextProject), std::move (nextUndo)))
                return { id, { false, "send level edit did not persist" }, false };
        }
        else if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
        {
            return { id, { false, "send level edit did not persist" }, false };
        }

        showMixerTab();
        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    enum class TimelinePlacement { Move, CrossTrack, Copy };

    [[nodiscard]] std::optional<double> snapTimelineMoveFrame (double frame, MusicalGridLevel level, int subdivisions) const
    {
        const auto clock = playback_ != nullptr ? playback_->metronomeClock() : nullptr;
        if (clock == nullptr) return std::nullopt;
        return timelineSnapFrame (clock->tempoMap(), clock->meterMap(), { project_.meterMap.data(), project_.meterMap.size() },
                                   frame, level, subdivisions);
    }

    [[nodiscard]] UiActionDispatchResult moveSelectedTimelineClipTo (TimelineFrameTarget target)
    {
        return placeSelectedTimelineClips (target, {}, TimelinePlacement::Move);
    }

    [[nodiscard]] UiActionDispatchResult placeSelectedTimelineClips (TimelineFrameTarget target,
        engine::EntityId targetTrackId, TimelinePlacement placement)
    {
        const auto clock = playback_ != nullptr ? playback_->metronomeClock() : nullptr;
        const auto anchor = timelineEntityView (selectedTimelineClipId_);
        TimelineFrameDisplacement shift;
        if (clock == nullptr || ! anchor.valid)
            return timelineCoordinateRefusal (TimelineCoordinateStatus::InvalidInput);
        const auto status = timelineDisplacementTo (*clock, { anchor.timeBase, anchor.timelineStart }, target, shift);
        if (status != TimelineCoordinateStatus::Ok) return timelineCoordinateRefusal (status);
        return placeSelectedTimelineClips (shift, targetTrackId, placement);
    }

    [[nodiscard]] UiActionDispatchResult timelineCoordinateRefusal (TimelineCoordinateStatus status,
                                                                  UiActionId id = UiActionId::TimelineClipMove)
    {
        const char* reason = status == TimelineCoordinateStatus::Overflow ? "timeline destination would overflow"
                           : status == TimelineCoordinateStatus::InvalidInput ? "invalid timeline destination"
                           : "timing precision cannot represent the timeline destination";
        reportStatus (reason, true);
        return { id, { false, reason }, false };
    }

    [[nodiscard]] UiActionDispatchResult placeSelectedTimelineClips (TimelineFrameDisplacement shift,
        engine::EntityId targetTrackId, TimelinePlacement placement, bool provedBeforeOrigin = false)
    {
        const bool copy = placement == TimelinePlacement::Copy;
        const UiActionId id = copy ? UiActionId::TimelineClipDuplicate : UiActionId::TimelineClipMove;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled) return { id, state, false };
        const auto clock = playback_ != nullptr ? playback_->metronomeClock() : nullptr;
        if (clock == nullptr) return timelineCoordinateRefusal (TimelineCoordinateStatus::Precision);
        const auto trackIndexFor = [this] (engine::EntityId trackId) {
            const auto track = std::find_if (project_.tracks.begin(), project_.tracks.end(),
                [trackId] (const auto& candidate) { return candidate.id == trackId; });
            return track == project_.tracks.end() ? -1 : static_cast<int> (track - project_.tracks.begin());
        };
        const auto anchor = timelineEntityView (selectedTimelineClipId_);
        const int anchorLane = anchor.valid ? trackIndexFor (anchor.trackId) : -1;
        if (anchorLane < 0) return { id, state, false };
        const int targetLane = placement == TimelinePlacement::Move ? anchorLane : trackIndexFor (targetTrackId);
        if (targetLane < 0) return { id, state, false };
        int minimumLane = anchorLane, maximumLane = anchorLane;
        std::vector<TimelineNativePosition> origins;
        origins.reserve (selectedTimelineClipIds_.size());
        for (const auto clipId : selectedTimelineClipIds_)
        {
            const auto view = timelineEntityView (clipId);
            const int lane = view.valid ? trackIndexFor (view.trackId) : -1;
            if (lane < 0) return { id, state, false };
            minimumLane = std::min (minimumLane, lane);
            maximumLane = std::max (maximumLane, lane);
            origins.push_back ({ view.timeBase, view.timelineStart });
        }
        const int laneDelta = std::clamp (targetLane - anchorLane, -minimumLane,
            static_cast<int> (project_.tracks.size()) - 1 - maximumLane);
        auto status = timelineClampToOrigin (*clock, origins, shift, provedBeforeOrigin);
        if (status != TimelineCoordinateStatus::Ok) return timelineCoordinateRefusal (status);
        std::vector<engine::Tick> destinations;
        destinations.reserve (origins.size());
        for (const auto origin : origins)
        {
            engine::Tick destination = 0;
            status = timelineNativeDestination (*clock, origin, shift, destination);
            if (status != TimelineCoordinateStatus::Ok) return timelineCoordinateRefusal (status);
            destinations.push_back (destination);
        }
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup()) return { id, state, false };
        std::vector<engine::EntityId> copiedIds;
        engine::EntityId copiedAnchor;
        bool changed = false;
        for (std::size_t index = 0; index < selectedTimelineClipIds_.size(); ++index)
        {
            const auto clipId = selectedTimelineClipIds_[index];
            const auto view = timelineEntityView (clipId);
            const auto nextTrack = project_.tracks[static_cast<std::size_t> (trackIndexFor (view.trackId) + laneDelta)].id;
            const auto destination = destinations[index];
            if (destination > INT64_MAX - view.timelineLength)
                return timelineCoordinateRefusal (TimelineCoordinateStatus::Overflow);
            if (! copy && destination == view.timelineStart && nextTrack == view.trackId)
                continue;
            if (copy)
            {
                engine::EntityId copiedId;
                if (view.isMidi)
                {
                    if (! appendMidiClipCopy (nextProject, nextUndo, *findMidiClip (clipId), nextTrack, destination, copiedId))
                        return { id, state, false };
                }
                else
                {
                    auto clip = *findClip (clipId);
                    clip.id = allocateSessionEntityId (0xC3u, nextProject);
                    clip.trackId = nextTrack;
                    clip.timelineStart = destination;
                    if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addClip (clip)).applied())
                        return { id, state, false };
                    copiedId = clip.id;
                }
                copiedIds.push_back (copiedId);
                if (clipId == selectedTimelineClipId_) copiedAnchor = copiedId;
            }
            else
            {
                const auto command = view.isMidi
                    ? engine::ProjectEditCommand::moveMidiClipToTrack (clipId, nextTrack, destination)
                    : engine::ProjectEditCommand::moveClipToTrack (clipId, nextTrack, destination);
                if (! nextUndo.apply (nextProject, command).applied()) return { id, state, false };
                if (placement == TimelinePlacement::Move && ! view.isMidi && destination != view.timelineStart
                    && (! applyEditModeAfterRemoval (nextProject, nextUndo, view.trackId, view.timelineStart, view.timelineLength)
                        || ! applyEditModeAfterPlacement (nextProject, nextUndo, clipId)))
                    return { id, { false, "edit mode refused the move" }, false };
            }
            changed = true;
        }
        if (! changed) return { id, { false, "selection is at the move boundary" }, false };
        if (! copy && ! applyAutomationFollowingClips (nextProject, nextUndo, clipMovesBetween (project_, nextProject)))
            return { id, { false, "automation could not follow the move" }, false };
        if (! nextUndo.endTransactionGroup()) return { id, state, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };
        if (copy)
        {
            selectedTimelineClipIds_ = std::move (copiedIds);
            selectedTimelineClipId_ = copiedAnchor.isValid() ? copiedAnchor : selectedTimelineClipIds_.back();
            context_.timelineClipSelected = true;
        }
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult deleteSelectedTimelineClip()
    {
        const UiActionId id = UiActionId::TimelineClipDelete;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        for (engine::EntityId clipId : selectedTimelineClipIds_)
        {
            const UiTimelineEntityView view = timelineEntityView (clipId);
            const engine::Clip* audio = view.isMidi ? nullptr : findClip (clipId);
            const engine::EntityId trackId = audio != nullptr ? audio->trackId : engine::EntityId {};
            const engine::ProjectEditCommand command = view.isMidi
                ? engine::ProjectEditCommand::removeMidiClip (clipId)
                : engine::ProjectEditCommand::deleteClip (clipId);
            if (! view.valid || ! nextUndo.apply (nextProject, command).applied())
                return { id, state, false };
            if (audio != nullptr && ! applyEditModeAfterRemoval (nextProject, nextUndo, trackId, view.timelineStart, view.timelineLength))
                return { id, { false, "edit mode refused the delete" }, false };   // G2.6
        }
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };

        clearTimelineClipSelection();
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult moveSelectedTimelineClipToTrack (engine::EntityId targetTrackId,
                                                                          TimelineFrameTarget target)
    {
        return placeSelectedTimelineClips (target, targetTrackId, TimelinePlacement::CrossTrack);
    }

    // G4.6 / ADR-0052: the Automation Follows Clips setting — an undoable project scalar.
    [[nodiscard]] UiActionDispatchResult toggleAutomationFollowsClips()
    {
        const UiActionId id = UiActionId::TimelineAutomationFollowsClipsToggle;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setAutomationFollowsClips (! project_.automationFollowsClips)).applied())
            return { id, state, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "automation setting did not persist" }, false };

        ++context_.commandDispatchCount;
        return { id, state, true };
    }

    // G4.6 / ADR-0052: every clip that moved in time on its own track between `before` and `after` — the
    // selected clips and any the edit mode shuffled — each in its own time base (a SampleLocked clip's frames,
    // a TempoLocked clip's ticks). A clip that changed track or length (a trim) is not a move.
    [[nodiscard]] static std::vector<std::pair<engine::EntityId, engine::AutomationClipMove>> clipMovesBetween (
        const engine::Project& before, const engine::Project& after)
    {
        std::vector<std::pair<engine::EntityId, engine::AutomationClipMove>> moves;
        const auto collect = [&moves] (const auto& beforeClips, const auto& afterClips) {
            for (const auto& was : beforeClips)
                for (const auto& now : afterClips)
                    if (now.id == was.id)
                    {
                        if (now.trackId == was.trackId && now.timelineLength == was.timelineLength
                            && now.timelineStart != was.timelineStart)
                            moves.push_back ({ was.trackId, { was.timeBase, was.timelineStart, was.timelineLength,
                                                              now.timelineStart - was.timelineStart } });
                        break;
                    }
        };
        collect (before.clips, after.clips);
        collect (before.midiClips, after.midiClips);
        return moves;
    }

    // G4.6 / ADR-0052: with Automation Follows Clips on, clips moved in time on their own track carry the
    // automation in their spans — every lane the track owns (its fader, pan, sends and instrument, its inserts'
    // parameters), each as ONE lane edit inside the move's own transaction group. False refuses the move.
    [[nodiscard]] bool applyAutomationFollowingClips (engine::Project& nextProject,
                                                      engine::ProjectUndoStack& nextUndo,
                                                      const std::vector<std::pair<engine::EntityId, engine::AutomationClipMove>>& moves)
    {
        if (! nextProject.automationFollowsClips || moves.empty() || nextProject.automationLanes.empty())
            return true;

        engine::CompiledTempoMap tempoMap;
        if (! engine::CompiledTempoMap::build (
                engine::TempoMapView { nextProject.tempoMap.data(), nextProject.tempoMap.size() }, nextProject.sampleRate, tempoMap))
            return false;

        for (const engine::Track& track : nextProject.tracks)
        {
            std::vector<engine::AutomationClipMove> trackMoves;
            for (const auto& [trackId, move] : moves)
                if (trackId == track.id && move.length > 0 && move.delta != 0)
                    trackMoves.push_back (move);
            if (trackMoves.empty())
                continue;

            const auto ownedByTrack = [&track] (engine::EntityId owner) {
                if (owner == track.id)
                    return true;
                for (const engine::FxInsert& insert : track.strip.fxChain)
                    if (insert.id == owner)
                        return true;
                return false;
            };
            std::vector<engine::EntityId> laneIds;
            for (const engine::AutomationLaneData& lane : nextProject.automationLanes)
                if (ownedByTrack (lane.ownerEntity))
                    laneIds.push_back (lane.id);

            for (const engine::EntityId laneId : laneIds)
            {
                const auto lane = std::find_if (nextProject.automationLanes.begin(), nextProject.automationLanes.end(),
                                                [laneId] (const engine::AutomationLaneData& candidate) { return candidate.id == laneId; });
                std::vector<engine::AutomationBreakpoint> points;
                if (engine::moveAutomationWithClips (lane->points, trackMoves, tempoMap, points) != engine::AutomationSpanEditStatus::Ok)
                    return false;
                if (points != lane->points && ! nextUndo.replaceAutomationLanePoints (nextProject, laneId, std::move (points)).applied())
                    return false;
            }
        }
        return true;
    }


    [[nodiscard]] bool appendMidiClipCopy (engine::Project& nextProject,
                                           engine::ProjectUndoStack& nextUndo,
                                           const engine::MidiClip& source,
                                           engine::EntityId targetTrackId,
                                           engine::Tick timelineStart,
                                           engine::EntityId& copiedId,
                                           std::uint8_t clipIdSeed = 0xC5u,
                                           std::uint8_t noteIdSeed = 0xC6u)
    {
        engine::MidiClip copy = source;
        copy.id = allocateSessionEntityId (clipIdSeed, nextProject);
        copy.trackId = targetTrackId;
        copy.timelineStart = timelineStart;
        for (engine::Note& note : copy.notes)
            note.id = allocateSessionEntityId (noteIdSeed, nextProject);
        for (engine::MidiControlEvent& control : copy.controlEvents)
            control.id = allocateSessionEntityId (0xB3u, nextProject);
        const engine::EntityId newId = copy.id;
        if (! nextUndo.addMidiClip (nextProject, std::move (copy)).applied())
            return false;
        copiedId = newId;
        return true;
    }

    [[nodiscard]] UiActionDispatchResult copySelectedTimelineClipsTo (engine::EntityId targetTrackId,
                                                                      TimelineFrameTarget target)
    {
        return placeSelectedTimelineClips (target, targetTrackId, TimelinePlacement::Copy);
    }

    [[nodiscard]] UiActionDispatchResult addAudioTrack()
    {
        const UiActionId id = UiActionId::TrackAdd;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        const engine::EntityId trackId = allocateSessionEntityId (0xB1u, nextProject);
        const std::string name = "Audio " + std::to_string (nextProject.tracks.size() + 1u);

        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied =
            nextUndo.apply (nextProject, engine::ProjectEditCommand::addTrack (trackId, name));

        if (! applied.applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "track edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.trackEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult renameProjectTrack (engine::EntityId trackId, const std::string& newName)
    {
        const UiActionId id = UiActionId::TrackRename;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (newName.empty() || newName.size() > engine::ProjectEditCommand::kMaxTrackNameLength)
            return { id, { false, "track name must be 1-127 characters" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied =
            nextUndo.apply (nextProject, engine::ProjectEditCommand::renameTrack (trackId, newName));

        if (! applied.applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "track edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.trackEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult renameSelectedTimelineClip (std::string_view newName)
    {
        const UiActionId id = UiActionId::EditRenameSelection;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled || ! context_.timelineClipSelected)
            return { id, state, false };

        if (newName.empty() || newName.size() > engine::ProjectEditCommand::kMaxClipNameLength)
            return { id, { false, "clip name must be 1-127 characters" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::renameClip (selectedTimelineClipId_, newName));

        if (! applied.applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "clip rename did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    // G2.18: the undo history as rows, and a jump to a row (N undo or redo steps as one call —
    // each step goes through dispatchUndo / dispatchRedo so every law they keep stays kept).
    [[nodiscard]] engine::ProjectUndoStack::HistoryView undoHistory() const { return undo_.history(); }

    [[nodiscard]] UiActionDispatchResult jumpToUndoHistoryStep (std::size_t row)
    {
        const engine::ProjectUndoStack::HistoryView view = undo_.history();
        if (row > view.steps.size())
            return { UiActionId::EditShowUndoHistory, {}, false };
        UiActionDispatchResult last { UiActionId::EditShowUndoHistory, {}, row == view.current };
        while (row < undo_.history().current)
        {
            last = dispatchUndo (UiActionId::EditUndo, {});
            if (! last.dispatched)
                return last;
        }
        while (row > undo_.history().current)
        {
            last = dispatchRedo (UiActionId::EditRedo, {});
            if (! last.dispatched)
                return last;
        }
        return last;
    }

    [[nodiscard]] UiActionDispatchResult reorderProjectTrack (engine::EntityId trackId, std::size_t newIndex)
    {
        const UiActionId id = UiActionId::TrackReorder;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied =
            nextUndo.apply (nextProject, engine::ProjectEditCommand::reorderTrack (trackId, newIndex));

        if (! applied.applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "track edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.trackEditCount;
        return { id, state, true };
    }

    // Duplicate a Track with its Clips, MIDI Clips, scalar strip state, FX chain, and sends as one
    // transaction group of existing undoable verbs; every duplicated entity gets a fresh session
    // EntityId. Recording Takes and automation lanes stay on the source Track (no duplicate verbs
    // exist for those); the copy lands directly below the source as "<name> copy".
    [[nodiscard]] UiActionDispatchResult duplicateProjectTrack (engine::EntityId trackId)
    {
        const UiActionId id = UiActionId::TrackDuplicate;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        std::size_t sourceIndex = project_.tracks.size();
        for (std::size_t i = 0; i < project_.tracks.size(); ++i)
        {
            if (project_.tracks[i].id == trackId)
            {
                sourceIndex = i;
                break;
            }
        }
        if (sourceIndex >= project_.tracks.size())
            return { id, { false, "track to duplicate missing" }, false };

        const engine::Track source = project_.tracks[sourceIndex];

        constexpr std::string_view copySuffix = " copy";
        std::string copyName = source.strip.name;
        const std::size_t maxBaseLength = engine::ProjectEditCommand::kMaxTrackNameLength - copySuffix.size();
        if (copyName.size() > maxBaseLength)
            copyName.resize (maxBaseLength);
        copyName += copySuffix;

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const bool grouped = nextUndo.beginTransactionGroup();

        const engine::EntityId newTrackId = allocateSessionEntityId (0xB2u, nextProject);
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addTrack (newTrackId, copyName)).applied())
            return { id, { false, "duplicate track add failed" }, false };

        // G3.1 checkpoint (SS-2 found it): a fresh track already carries the default strip, and a
        // no-op scalar edit is not RECORDED (an empty diff) — so copying an untouched strip used to
        // fail the whole duplicate. Copy only what differs.
        {
            const engine::Track* const fresh = nextProject.findTrack (newTrackId);
            const bool stripDiffers = fresh == nullptr
                || fresh->strip.linearGain != source.strip.linearGain
                || fresh->strip.pan != source.strip.pan
                || fresh->strip.muted != source.strip.muted
                || fresh->strip.soloed != source.strip.soloed
                || fresh->strip.soloSafe != source.strip.soloSafe;
            if (stripDiffers
                && ! nextUndo.apply (nextProject,
                                     engine::ProjectEditCommand::setTrackMixScalars (newTrackId,
                                                                                     source.strip.linearGain,
                                                                                     source.strip.pan,
                                                                                     source.strip.muted,
                                                                                     source.strip.soloed,
                                                                                     source.strip.soloSafe)).applied())
                return { id, { false, "duplicate strip copy failed" }, false };
        }

        for (std::size_t position = 0; position < source.strip.fxChain.size(); ++position)
        {
            const engine::FxInsert& insert = source.strip.fxChain[position];
            const engine::EntityId newInsertId = allocateSessionEntityId (0xD2u, nextProject);
            if (! nextUndo.apply (nextProject,
                                  engine::ProjectEditCommand::addFxInsert (newTrackId,
                                                                           newInsertId,
                                                                           insert.kind,
                                                                           insert.enabled,
                                                                           position)).applied())
                return { id, { false, "duplicate FX insert failed" }, false };

            for (const auto& [paramId, value] : insert.normalizedParams)
            {
                if (! nextUndo.apply (nextProject,
                                      engine::ProjectEditCommand::setFxInsertParam (newTrackId,
                                                                                    newInsertId,
                                                                                    paramId,
                                                                                    value)).applied())
                    return { id, { false, "duplicate FX param failed" }, false };
            }
        }

        for (const engine::SendRow& send : source.sends)
        {
            const engine::EntityId newSendId = allocateSessionEntityId (0xE2u, nextProject);
            if (! nextUndo.apply (nextProject,
                                  engine::ProjectEditCommand::addSend (newTrackId,
                                                                       newSendId,
                                                                       send.busId,
                                                                       send.tap,
                                                                       send.linearGain)).applied())
                return { id, { false, "duplicate send failed" }, false };
        }

        for (const engine::Clip& clip : project_.clips)
        {
            if (clip.trackId != trackId)
                continue;

            engine::Clip copy = clip;
            copy.id = allocateSessionEntityId (0xC4u, nextProject);
            copy.trackId = newTrackId;
            if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addClip (copy)).applied())
                return { id, { false, "duplicate clip failed" }, false };
        }

        for (const engine::MidiClip& midiClip : project_.midiClips)
        {
            if (midiClip.trackId != trackId)
                continue;

            engine::EntityId copiedId;
            if (! appendMidiClipCopy (nextProject, nextUndo, midiClip, newTrackId,
                                      midiClip.timelineStart, copiedId))
                return { id, { false, "duplicate MIDI clip failed" }, false };
        }

        // AddTrack appends at the back; only reorder when the copy is not already directly below
        // the source (a same-position reorder is a no-op the diff recorder rightly refuses).
        if (sourceIndex + 2u < nextProject.tracks.size())
        {
            const engine::ProjectEditApplyResult reordered =
                nextUndo.apply (nextProject, engine::ProjectEditCommand::reorderTrack (newTrackId, sourceIndex + 1u));
            if (! reordered.applied())
            {
                if (grouped)
                    (void) nextUndo.endTransactionGroup();
                return { id, { false, "duplicate track reorder failed" }, false };
            }
        }
        if (grouped)
            (void) nextUndo.endTransactionGroup();

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "track duplicate did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.trackEditCount;
        return { id, state, true };
    }

    // Pro Tools-style remove-with-contents: deletes the Track's audio Clips and automation lanes as
    // their own undoable commands inside one transaction group, then removes the Track. Tracks that
    // still own MIDI Clips or recording Takes are refused (no delete verbs exist for those yet).
    [[nodiscard]] UiActionDispatchResult removeProjectTrack (engine::EntityId trackId)
    {
        const UiActionId id = UiActionId::TrackRemove;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        for (const engine::MidiClip& midiClip : project_.midiClips)
            if (midiClip.trackId == trackId)
                return { id, { false, "track still owns MIDI clips" }, false };

        for (const engine::RecordingTake& take : project_.recordingTakes)
            if (take.trackId == trackId)
                return { id, { false, "track still owns recorded takes" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const bool grouped = nextUndo.beginTransactionGroup();

        std::vector<engine::EntityId> ownedClipIds;
        for (const engine::Clip& clip : nextProject.clips)
            if (clip.trackId == trackId)
                ownedClipIds.push_back (clip.id);
        for (const engine::EntityId clipId : ownedClipIds)
        {
            if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::deleteClip (clipId)).applied())
                return { id, { false, "track clip delete failed" }, false };
        }

        std::vector<engine::EntityId> ownedLaneIds;
        for (const engine::AutomationLaneData& lane : nextProject.automationLanes)
            if (lane.ownerEntity == trackId)
                ownedLaneIds.push_back (lane.id);
        for (const engine::EntityId laneId : ownedLaneIds)
        {
            if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::removeAutomationLane (laneId)).applied())
                return { id, { false, "track lane delete failed" }, false };
        }

        const engine::ProjectEditApplyResult removed =
            nextUndo.apply (nextProject, engine::ProjectEditCommand::removeTrack (trackId));
        if (grouped)
            (void) nextUndo.endTransactionGroup();

        if (! removed.applied())
        {
            if (removed.editStatus == engine::ProjectEditStatus::SidechainSourceInUse)   // ADR-0051
                if (const engine::Track* const keyed = findTrack (trackId))
                    reportStatus ("Remove refused: " + keyed->strip.name
                                      + " keys a compressor's sidechain; set that sidechain to None first",
                                  true);
            return { id, state, false };
        }

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "track edit did not persist" }, false };

        if (selectedTimelineClipId_.isValid() && findClip (selectedTimelineClipId_) == nullptr)
        {
            selectedTimelineClipIds_.clear();
            selectedTimelineClipId_ = {};
            context_.timelineClipSelected = false;
        }

        ++context_.commandDispatchCount;
        ++context_.trackEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult addMidiClipAtPlayhead (
        engine::TimeBase timeBase = engine::TimeBase::TempoLocked)
    {
        const auto id = timeBase == engine::TimeBase::SampleLocked
            ? UiActionId::TimelineMidiClipAddFixed : UiActionId::TimelineMidiClipAdd;
        if (project_.tracks.empty())
            return { id, { false, "no track for the MIDI clip" }, false };
        const int selectedStrip = selectedMixerTrackStripIndex();
        const std::size_t trackIndex = selectedStrip >= 0
                && selectedStrip < static_cast<int> (project_.tracks.size())
            ? static_cast<std::size_t> (selectedStrip) : std::size_t {};
        return addMidiClipOnTrackAt (project_.tracks[trackIndex].id,
            std::max<std::int64_t> (0, context_.playheadFrame), timeBase);
    }

    [[nodiscard]] UiActionDispatchResult addMidiClipOnTrackAt (engine::EntityId trackId,
        std::int64_t insertionFrame, engine::TimeBase timeBase = engine::TimeBase::TempoLocked)
    {
        const auto id = timeBase == engine::TimeBase::SampleLocked
            ? UiActionId::TimelineMidiClipAddFixed : UiActionId::TimelineMidiClipAdd;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        if (findTrack (trackId) == nullptr)
            return { id, { false, "no track for the MIDI clip" }, false };
        MidiCreationContext geometry;
        auto status = MidiCreationContext::prepare ({ project_.tempoMap.data(), project_.tempoMap.size() },
            { project_.meterMap.data(), project_.meterMap.size() }, project_.sampleRate, insertionFrame, timeBase, geometry);
        MidiCreationSpan span;
        if (status == MidiCreationStatus::Ok) status = geometry.emptyClip (span);
        if (status != MidiCreationStatus::Ok)
            return { id, { false, midiCreationReason (status) }, false };
        engine::Project nextProject = project_;
        const auto midiClipId = allocateSessionEntityId (0xD5u, nextProject);
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addMidiClip (
                midiClipId, trackId, span.start, span.length(), timeBase)).applied())
            return { id, state, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "MIDI clip did not persist" }, false };
        selectedMidiClipId_ = midiClipId;
        selectedMidiNoteId_ = {};
        showPianoRollTab();
        syncProjectEditContext();
        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult addPianoRollNoteAt (engine::Tick startTick,
                                                             engine::Tick lengthTicks,
                                                             std::int16_t key)
    {
        const UiActionId id = UiActionId::PianoRollNoteAdd;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        const engine::EntityId noteId = allocateSessionEntityId (0xB2u, nextProject);

        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::addNote (selectedMidiClipId_, noteId, startTick, lengthTicks, key));

        if (! applied.applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "note edit did not persist" }, false };

        selectedMidiNoteId_ = noteId;
        context_.midiNoteSelected = true;
        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult deleteSelectedPianoRollNote()
    {
        const UiActionId id = UiActionId::PianoRollNoteDelete;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::cutNote (selectedMidiClipId_, selectedMidiNoteId_));

        if (! applied.applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "note edit did not persist" }, false };

        selectedMidiNoteId_ = {};
        context_.midiNoteSelected = false;
        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult splitSelectedTimelineClipAt (engine::Tick timelineTick)
    {
        const UiActionId id = UiActionId::TimelineClipSplit;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };

        for (engine::EntityId clipId : selectedTimelineClipIds_)
        {
            // G3.5: a MIDI clip splits through its own verb (notes and points re-base; a crossing
            // note is cut in two; the loop drops on both halves).
            if (const engine::MidiClip* const midiClip = findMidiClip (clipId))
            {
                if (timelineTick <= midiClip->timelineStart || timelineTick >= midiClip->timelineStart + midiClip->timelineLength)
                    return { id, { false, "split must be inside every selected clip" }, false };
                const engine::EntityId rightId = allocateSessionEntityId (0xC5u, nextProject);
                if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::splitMidiClip (
                        clipId, rightId, timelineTick - midiClip->timelineStart)).applied())
                    return { id, state, false };
                continue;
            }
            const engine::Clip* const clip = findClip (clipId);
            if (clip == nullptr || timelineTick <= clip->timelineStart)
                return { id, { false, "split must be inside every selected clip" }, false };

            engine::Tick leftTimelineLength = timelineTick - clip->timelineStart;
            std::optional<std::uint64_t> leftSourceLength =
                sourceLengthForSplit (*clip, leftTimelineLength);
            const double r = clipRateRatio (*clip);
            if (r != 1.0 && clip->stretchFactor == 1.0f && clip->srcLen > 1u
                && leftTimelineLength > 0 && leftTimelineLength < clip->timelineLength)
            {
                const auto sourceEnd = clip->srcOffset + clip->srcLen;
                const auto viewStart = engine::viewFrameFor (clip->srcOffset, r);
                const auto viewEnd = engine::viewFrameFor (sourceEnd, r);
                if (clip->timelineLength == engine::timelineLengthForSource (clip->srcLen, r)
                    || clip->timelineLength == static_cast<engine::Tick> (viewEnd - viewStart))
                {
                    // Natural cross-rate audio splits at an absolute Asset boundary. Mapping
                    // that boundary back also quantizes a request between representable frames.
                    const auto distance = std::min (static_cast<std::uint64_t> (leftTimelineLength), viewEnd - viewStart);
                    const auto target = clip->reversed ? viewEnd - distance : viewStart + distance;
                    const auto boundary = std::clamp (
                        static_cast<std::uint64_t> (std::llround (static_cast<double> (target) / r)),
                        clip->srcOffset + 1u, sourceEnd - 1u);
                    const auto mappedBoundary = engine::viewFrameFor (boundary, r);
                    leftTimelineLength = static_cast<engine::Tick> (clip->reversed
                        ? viewEnd - mappedBoundary : mappedBoundary - viewStart);
                    leftSourceLength = clip->reversed ? sourceEnd - boundary : boundary - clip->srcOffset;
                    if (leftTimelineLength <= 0 || leftTimelineLength >= clip->timelineLength)
                        return { id, { false, "split needs an interior source boundary" }, false };
                }
            }
            if (! leftSourceLength)
                return { id, { false, "split must be inside every selected clip" }, false };

            const engine::EntityId rightClipId = allocateSessionEntityId (0xC2u, nextProject);
            const engine::ProjectEditApplyResult applied = nextUndo.apply (
                nextProject,
                engine::ProjectEditCommand::splitClip (
                    clipId, rightClipId, leftTimelineLength, *leftSourceLength));
            if (! applied.applied())
                return { id, state, false };
        }

        if (! nextUndo.endTransactionGroup())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult healSelectedTimelineClips()
    {
        const UiActionId id = UiActionId::TimelineClipHeal;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (selectedTimelineClipIds_.size() != 2u)
            return { id, { false, "select exactly two clips" }, false };

        // G3.5: two MIDI clips join through their own verb — the later one onto the earlier.
        if (const engine::MidiClip* const midiA = findMidiClip (selectedTimelineClipIds_[0]))
        {
            const engine::MidiClip* const midiB = findMidiClip (selectedTimelineClipIds_[1]);
            if (midiB == nullptr)
                return { id, { false, "clips must share a track and asset" }, false };
            const engine::EntityId leftId = midiA->timelineStart <= midiB->timelineStart ? midiA->id : midiB->id;
            const engine::EntityId rightId = leftId == midiA->id ? midiB->id : midiA->id;
            engine::Project nextProject = project_;
            engine::ProjectUndoStack nextUndo = undo_;
            if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::joinMidiClips (leftId, rightId)).applied())
                return { id, { false, "MIDI clips must sit end to start on one track" }, false };
            if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
                return { id, { false, "timeline edit did not persist" }, false };
            selectedTimelineClipIds_ = { leftId };
            selectedTimelineClipId_ = leftId;
            selectedMidiClipId_ = leftId;
            syncProjectEditContext();
            ++context_.commandDispatchCount;
            ++context_.timelineEditCount;
            return { id, state, true };
        }

        const engine::Clip* first = findClip (selectedTimelineClipIds_[0]);
        const engine::Clip* second = findClip (selectedTimelineClipIds_[1]);
        if (first == nullptr || second == nullptr)
            return { id, { false, "selected clip missing" }, false };
        if (second->timelineStart < first->timelineStart)
            std::swap (first, second);

        const engine::Clip left = *first;
        const engine::Clip right = *second;
        if (left.trackId != right.trackId || left.assetId != right.assetId)
            return { id, { false, "clips must share a track and asset" }, false };
        if (left.reversed != right.reversed)
            return { id, { false, "clip reverse settings differ" }, false };
        if (left.gain != right.gain
            || left.fadeIn != right.fadeIn
            || left.fadeOut != right.fadeOut
            || left.timeBase != right.timeBase)
        {
            return { id, { false, "clip playback settings differ" }, false };
        }

        constexpr engine::Tick maxTick = std::numeric_limits<engine::Tick>::max();
        constexpr std::uint64_t maxSource = std::numeric_limits<std::uint64_t>::max();
        const engine::Clip& lowerSource = left.reversed ? right : left;
        const engine::Clip& higherSource = left.reversed ? left : right;
        if (left.timelineLength > maxTick - left.timelineStart
            || right.timelineLength > maxTick - left.timelineLength
            || lowerSource.srcLen > maxSource - lowerSource.srcOffset
            || right.srcLen > maxSource - left.srcLen)
        {
            return { id, { false, "clip window overflow" }, false };
        }

        const engine::Tick leftTimelineEnd = left.timelineStart + left.timelineLength;
        const std::uint64_t lowerSourceEnd = lowerSource.srcOffset + lowerSource.srcLen;
        if (leftTimelineEnd != right.timelineStart || lowerSourceEnd != higherSource.srcOffset)
            return { id, { false, "clip windows are not contiguous" }, false };

        const engine::Tick joinedTimelineLength = left.timelineLength + right.timelineLength;
        const std::uint64_t joinedSourceLength = left.srcLen + right.srcLen;
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        if (! nextUndo.apply (
                 nextProject,
                 engine::ProjectEditCommand::trimClip (
                     lowerSource.id, left.timelineStart, joinedTimelineLength, lowerSource.srcOffset, joinedSourceLength)).applied()
            || ! nextUndo.apply (nextProject, engine::ProjectEditCommand::deleteClip (higherSource.id)).applied()
            || ! nextUndo.endTransactionGroup())
        {
            return { id, state, false };
        }

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "healed clips did not persist" }, false };

        selectedTimelineClipIds_.assign (1, lowerSource.id);
        selectedTimelineClipId_ = lowerSource.id;
        context_.timelineClipSelected = true;
        context_.activePanel = UiPanel::Timeline;
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult crossfadeSelectedTimelineClips()
    {
        const UiActionId id = UiActionId::TimelineClipCrossfade;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (selectedTimelineClipIds_.size() != 2u)
            return { id, { false, "select exactly two clips" }, false };

        const engine::Clip* first = findClip (selectedTimelineClipIds_[0]);
        const engine::Clip* second = findClip (selectedTimelineClipIds_[1]);
        if (first == nullptr || second == nullptr)
            return { id, { false, "selected clip missing" }, false };
        if (second->timelineStart < first->timelineStart)
            std::swap (first, second);

        const engine::Clip left = *first;
        const engine::Clip right = *second;
        if (left.trackId != right.trackId)
            return { id, { false, "clips must share a track" }, false };
        if (left.timelineStart == right.timelineStart
            || left.timelineLength <= 0
            || right.timelineLength <= 0)
        {
            return { id, { false, "clips must form a staggered overlap" }, false };
        }

        constexpr engine::Tick maxTick = std::numeric_limits<engine::Tick>::max();
        if (left.timelineStart < 0
            || right.timelineStart < 0
            || left.timelineLength > maxTick - left.timelineStart
            || right.timelineLength > maxTick - right.timelineStart)
        {
            return { id, { false, "clip window overflow" }, false };
        }

        const engine::Tick leftEnd = left.timelineStart + left.timelineLength;
        const engine::Tick rightEnd = right.timelineStart + right.timelineLength;
        if (right.timelineStart >= leftEnd || leftEnd >= rightEnd)
            return { id, { false, "clips must overlap at their tail and head" }, false };

        const engine::Tick overlap = leftEnd - right.timelineStart;
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        if (! nextUndo.apply (
                 nextProject,
                 engine::ProjectEditCommand::setClipFades (left.id, left.fadeIn, overlap)).applied()
            || ! nextUndo.apply (
                 nextProject,
                 engine::ProjectEditCommand::setClipFades (right.id, overlap, right.fadeOut)).applied()
            || ! nextUndo.endTransactionGroup())
        {
            return { id, state, false };
        }

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "crossfade did not persist" }, false };

        context_.activePanel = UiPanel::Timeline;
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult nudgeSelection (UiActionId id)
    {
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const bool right = id == UiActionId::EditNudgeRight
                        || id == UiActionId::EditNudgeRightFine;
        const bool fine = id == UiActionId::EditNudgeLeftFine
                       || id == UiActionId::EditNudgeRightFine;
        const engine::Tick grid = std::max<engine::Tick> (1, nudgeFrames());
        const engine::Tick amount = fine ? std::max<engine::Tick> (1, grid / 8) : grid;

        if (context_.activePanel == UiPanel::PianoRoll)
        {
            const engine::MidiClip* const midiClip = findMidiClip (selectedMidiClipId_);
            const engine::Note* const note = midiClip != nullptr
                ? findNote (*midiClip, selectedMidiNoteId_)
                : nullptr;
            if (midiClip == nullptr || note == nullptr)
                return { id, { false, "MIDI note missing" }, false };

            const auto nativeGrid = pianoRollGrid (*midiClip);
            engine::Tick target = 0;
            const bool clockUnit = nudgeUnit_ == UiNudgeUnit::Ms1 || nudgeUnit_ == UiNudgeUnit::Ms10
                                || nudgeUnit_ == UiNudgeUnit::Frame || nudgeUnit_ == UiNudgeUnit::Sample;
            if (clockUnit)
            {
                if (midiClip->timeBase == engine::TimeBase::SampleLocked)
                    target = right ? note->startTick + std::min (amount, midiClip->timelineLength - note->startTick)
                                   : note->startTick - std::min (amount, note->startTick);
                else
                {
                    if (nativeGrid.clock == nullptr || midiClip->timelineStart < 0
                        || note->startTick > INT64_MAX - midiClip->timelineStart)
                        return { id, { false, "piano grid is unavailable" }, false };
                    const auto position = nativeGrid.clock->framePosition (midiClip->timelineStart + note->startTick);
                    const auto shifted = engine::click_detail::add (position, timelineSignedInteger (right ? amount : -amount));
                    engine::Tick absolute = 0;
                    if (shifted.high < 0.0) target = 0;
                    else if (nativeGrid.clock->tickAtFramePosition (shifted, absolute) != engine::TimeLookupStatus::Ok)
                        return { id, { false, "piano nudge destination is unavailable" }, false };
                    else target = absolute - midiClip->timelineStart;
                }
            }
            else
            {
                PianoGridDivision division = nudgeUnit_ == UiNudgeUnit::Bar ? PianoGridDivision { MusicalGridLevel::Bar, 0 }
                    : nudgeUnit_ == UiNudgeUnit::Beat ? PianoGridDivision {}
                    : nudgeUnit_ == UiNudgeUnit::Sixteenth ? PianoGridDivision { MusicalGridLevel::Sixteenth, 0 }
                    : pianoRollSnapDivision();
                if (fine) division.subdivisions = 3;
                if (! nativeGrid.advance (note->startTick, division, right, target))
                    return { id, { false, "piano nudge grid is unavailable" }, false };
            }
            target = std::clamp<engine::Tick> (target, 0, midiClip->timelineLength - note->lengthTicks);
            if (target == note->startTick)
                return { id, { false, "MIDI note is at the nudge boundary" }, false };

            UiActionDispatchResult result = moveSelectedPianoRollNoteTo (target);
            result.action = id;
            return result;
        }

        const UiTimelineEntityView anchor = timelineEntityView (selectedTimelineClipId_);
        const auto clock = playback_ != nullptr ? playback_->metronomeClock() : nullptr;
        if (! anchor.valid || clock == nullptr)
            return { id, { false, "timeline clip missing" }, false };
        TimelineFrameDisplacement shift;
        bool beforeOrigin = false;
        const bool clockUnit = nudgeUnit_ == UiNudgeUnit::Ms1 || nudgeUnit_ == UiNudgeUnit::Ms10
                            || nudgeUnit_ == UiNudgeUnit::Frame || nudgeUnit_ == UiNudgeUnit::Sample
                            || (nudgeUnit_ == UiNudgeUnit::Grid && snapUnit_ == UiSnapUnit::Off);
        if (clockUnit)
        {
            shift.exactInteger = true;
            shift.integerFrames = right ? amount : -amount;
            shift.frames = timelineSignedInteger (shift.integerFrames);
        }
        else
        {
            engine::MeterChange meter;
            auto status = clock->meterAtPosition (anchor.timelineStart,
                anchor.timeBase == engine::TimeBase::TempoLocked, meter);
            const auto unit = nudgeUnit_ == UiNudgeUnit::Bar ? UiSnapUnit::Bar
                            : nudgeUnit_ == UiNudgeUnit::Sixteenth ? UiSnapUnit::Sixteenth
                            : nudgeUnit_ == UiNudgeUnit::Beat ? UiSnapUnit::Beat : snapUnit_;
            std::int64_t numerator = unit == UiSnapUnit::Sixteenth ? 3840
                                   : unit == UiSnapUnit::Bar ? 61440LL * meter.numerator : 61440;
            std::uint64_t denominator = unit == UiSnapUnit::Sixteenth ? 1u : meter.denominator;
            if (fine) denominator *= 8u;
            if (! right) numerator = -numerator;
            if (status == engine::TimeLookupStatus::Ok)
                status = clock->frameDisplacement (anchor.timelineStart,
                    anchor.timeBase == engine::TimeBase::TempoLocked, numerator, denominator, shift.frames, beforeOrigin);
            if (status != engine::TimeLookupStatus::Ok)
            {
                auto refused = timelineCoordinateRefusal (timelineStatus (status));
                refused.action = id;
                return refused;
            }
        }
        auto result = placeSelectedTimelineClips (shift, {}, TimelinePlacement::Move, beforeOrigin);
        result.action = id;
        return result;
    }

    [[nodiscard]] UiActionDispatchResult trimSelectedTimelineClipRightTo (engine::Tick timelineEnd)
    {
        const UiActionId id = UiActionId::TimelineClipTrim;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const engine::Clip* const clip = findClip (selectedTimelineClipId_);
        if (clip == nullptr)
            return { id, { false, "timeline clip missing" }, false };

        if (timelineEnd <= clip->timelineStart)
            return { id, { false, "trim must leave a positive clip length" }, false };

        const engine::Tick nextTimelineLength = timelineEnd - clip->timelineStart;
        const std::optional<std::uint64_t> nextSourceLength =
            sourceLengthForShortenedRightEdge (*clip, nextTimelineLength);
        if (! nextSourceLength)
            return { id, { false, "trim must shorten selected clip" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::trimClip (
                selectedTimelineClipId_, clip->timelineStart, nextTimelineLength, clip->srcOffset, *nextSourceLength));

        if (! applied.applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    // Trim the selected Clip's LEFT edge inward (usable-DAW P1): the head moves later on the
    // timeline while the source window advances proportionally, so the audio under the playhead
    // never shifts. Extending the head earlier than the recorded window is out of alpha scope.
    // G2.11 (plan; Logic slip, R20): move the SOURCE under a fixed window — srcOffset changes by
    // -delta (dragging the content right pulls earlier source under the window), clamped so the
    // window keeps fitting the asset; start, length and srcLen never move. One trim edit, so it
    // coalesces and undoes like a trim.
    [[nodiscard]] UiActionDispatchResult slipSelectedTimelineClipBy (engine::Tick deltaTicks)
    {
        const UiActionId id = UiActionId::TimelineClipTrim;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        const engine::Clip* const clip = findClip (selectedTimelineClipId_);
        if (clip == nullptr)
            return { id, { false, "timeline clip missing" }, false };
        const engine::Asset* const asset = project_.findAsset (clip->assetId);
        if (asset == nullptr || clip->srcLen > asset->frames)
            return { id, { false, "timeline clip source missing" }, false };
        const std::uint64_t maxOffset = asset->frames - clip->srcLen;
        const auto current = static_cast<long long> (clip->srcOffset);
        // ADR-0055: the source moves in Asset frames — a tick delta is round (delta / r) of them.
        const long long wanted = current - static_cast<long long> (std::llround (static_cast<double> (deltaTicks) / clipRateRatio (*clip)));
        const auto nextOffset = static_cast<std::uint64_t> (std::clamp<long long> (wanted, 0, static_cast<long long> (maxOffset)));
        if (nextOffset == clip->srcOffset)
            return { id, { false, "slip has no room to move" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::trimClip (selectedTimelineClipId_, clip->timelineStart, clip->timelineLength,
                                                  nextOffset, clip->srcLen));
        if (! applied.applied())
            return { id, state, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult trimSelectedTimelineClipLeftTo (engine::Tick timelineStart)
    {
        const UiActionId id = UiActionId::TimelineClipTrim;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const engine::Clip* const clip = findClip (selectedTimelineClipId_);
        if (clip == nullptr)
            return { id, { false, "timeline clip missing" }, false };

        if (timelineStart <= clip->timelineStart
            || timelineStart >= clip->timelineStart + clip->timelineLength)
            return { id, { false, "left trim must stay inside the clip" }, false };

        const engine::Tick trimmedTicks = timelineStart - clip->timelineStart;
        const engine::Tick nextTimelineLength = clip->timelineLength - trimmedTicks;
        const std::optional<std::uint64_t> keptSourceLength =
            sourceLengthForShortenedRightEdge (*clip, nextTimelineLength);
        if (! keptSourceLength)
            return { id, { false, "left trim must keep a positive source window" }, false };

        const std::uint64_t consumedSource = clip->srcLen - *keptSourceLength;
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::trimClip (
                selectedTimelineClipId_,
                timelineStart,
                nextTimelineLength,
                clip->srcOffset + consumedSource,
                *keptSourceLength));

        if (! applied.applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    // Clip clipboard (usable-DAW P1): Copy captures the selected Clip's non-identity fields; Paste
    // creates a fresh Clip at the playhead on the selected (or owning/first) Track; Duplicate appends
    // a copy right after the source. All paste/duplicate paths run the undoable AddClip command.
    // Metronome toggle (usable-DAW P1): a monitoring click overlay in the playback engine, following
    // the project's head tempo and meter. Never part of offline Render/export. Reapplied whenever the
    // engine is replaced (edits rebuild playback) so the click survives every edit.
    // Tempo-derived snap grid (usable-DAW P1). The registry keeps abstract placeholder tick values;
    // the model overwrites snapGridTicks with REAL frame counts from the head tempo/meter so a "bar"
    // is a bar at the current BPM. Re-derived whenever tempo, meter, or the unit changes.
    enum class UiSnapUnit : std::uint8_t { Off, Bar, Beat, Sixteenth };

    // G1.4: the Nudge value. Grid follows the snap grid (a beat when snap is off); the others are
    // their own unit through the same head tempo / meter law the snap grid uses.
    // G2.8: clock units too — 1 ms, 10 ms, one SMPTE frame (30 fps), one sample — each through
    // the project sample rate, never less than one sample.
    enum class UiNudgeUnit : std::uint8_t { Grid, Bar, Beat, Sixteenth, Ms1, Ms10, Frame, Sample };
    static constexpr double kNudgeSmpteFramesPerSecond = 30.0;
    [[nodiscard]] UiNudgeUnit nudgeUnit() const noexcept { return nudgeUnit_; }
    [[nodiscard]] std::int64_t nudgeFrames() const noexcept
    {
        const double sampleRate = project_.sampleRate.isValid() ? project_.sampleRate.hz : 48000.0;
        switch (nudgeUnit_)
        {
            case UiNudgeUnit::Bar:       return snapFramesForUnit (UiSnapUnit::Bar);
            case UiNudgeUnit::Beat:      return snapFramesForUnit (UiSnapUnit::Beat);
            case UiNudgeUnit::Sixteenth: return snapFramesForUnit (UiSnapUnit::Sixteenth);
            case UiNudgeUnit::Ms1:       return std::max<std::int64_t> (1, static_cast<std::int64_t> (std::llround (sampleRate * 0.001)));
            case UiNudgeUnit::Ms10:      return std::max<std::int64_t> (1, static_cast<std::int64_t> (std::llround (sampleRate * 0.01)));
            case UiNudgeUnit::Frame:     return std::max<std::int64_t> (1, static_cast<std::int64_t> (std::llround (sampleRate / kNudgeSmpteFramesPerSecond)));
            case UiNudgeUnit::Sample:    return 1;
            case UiNudgeUnit::Grid:      break;
        }
        return std::max<std::int64_t> (1, context_.snapGridTicks);
    }

    [[nodiscard]] UiSnapUnit snapUnit() const noexcept { return snapUnit_; }

    static constexpr int kMinRepeatPasteCount = 2;
    static constexpr int kMaxRepeatPasteCount = 8;
    static constexpr int kDefaultRepeatPasteCount = 2;

    [[nodiscard]] int repeatPasteCount() const noexcept { return repeatPasteCount_; }

    void setRepeatPasteCount (int count) noexcept
    {
        repeatPasteCount_ = std::clamp (count, kMinRepeatPasteCount, kMaxRepeatPasteCount);
    }

    void refreshSnapGrid() noexcept
    {
        if (snapUnit_ == UiSnapUnit::Off)
        {
            context_.snapEnabled = false;
            return;
        }

        context_.snapEnabled = true;
        context_.snapGridTicks = snapFramesForUnit (snapUnit_);
    }

    void setSnapUnit (UiSnapUnit unit) noexcept
    {
        snapUnit_ = unit;
        refreshSnapGrid();
    }

    // Timeline markers (usable-DAW P1): add at an arbitrary tick (ruler double-click or M at the
    // playhead), remove the nearest marker to a tick (Alt+click or Shift+M). Undoable, persisted.
    [[nodiscard]] UiActionDispatchResult addTimelineMarkerAtTick (engine::Tick tick)
    {
        const UiActionId id = UiActionId::TimelineMarkerAdd;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (tick < 0)
            return { id, { false, "marker tick must be non-negative" }, false };

        engine::Project nextProject = project_;
        const engine::EntityId markerId = allocateSessionEntityId (0xE1u, nextProject);
        const std::string name = "Marker " + std::to_string (nextProject.markers.size() + 1u);

        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addMarker (markerId, tick, name)).applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "marker edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult removeTimelineMarkerNearestTick (engine::Tick tick)
    {
        const UiActionId id = UiActionId::TimelineMarkerRemove;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (project_.markers.empty())
            return { id, { false, "no markers to remove" }, false };

        const engine::Marker* nearest = &project_.markers.front();
        for (const engine::Marker& marker : project_.markers)
            if (std::llabs (marker.tick - tick) < std::llabs (nearest->tick - tick))
                nearest = &marker;

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::removeMarker (nearest->id)).applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "marker edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    // Marker editing (E7): drag-move on the ruler and inline rename, both undoable.
    [[nodiscard]] UiActionDispatchResult moveTimelineMarkerTo (engine::EntityId markerId, engine::Tick newTick)
    {
        const UiActionId id = UiActionId::TimelineMarkerAdd;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const auto marker = std::find_if (project_.markers.begin(), project_.markers.end(),
                                          [markerId] (const engine::Marker& candidate) {
                                              return candidate.id == markerId;
                                          });
        if (marker == project_.markers.end() || newTick < 0 || marker->tick == newTick)
            return { id, { false, "marker move needs a real new tick" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::moveMarker (markerId, newTick)).applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "marker edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult renameTimelineMarker (engine::EntityId markerId, const std::string& newName)
    {
        const UiActionId id = UiActionId::TimelineMarkerAdd;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (newName.empty() || newName.size() > engine::ProjectEditCommand::kMaxTrackNameLength)
            return { id, { false, "marker name must be 1-127 characters" }, false };

        const auto marker = std::find_if (project_.markers.begin(), project_.markers.end(),
                                          [markerId] (const engine::Marker& candidate) {
                                              return candidate.id == markerId;
                                          });
        if (marker == project_.markers.end() || marker->name == newName)
            return { id, { false, "marker rename needs a real new name" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::renameMarker (markerId, newName)).applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "marker edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    // G2.14: a marker's colour cycles the SAME six swatches clips and tracks use.
    [[nodiscard]] UiActionDispatchResult cycleMarkerColour (engine::EntityId markerId)
    {
        const UiActionId id = UiActionId::TimelineMarkerColourNext;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        const auto marker = std::find_if (project_.markers.begin(), project_.markers.end(),
                                          [markerId] (const engine::Marker& candidate) { return candidate.id == markerId; });
        if (marker == project_.markers.end())
            return { id, { false, "marker missing" }, false };
        const auto it = std::find (kClipColourCycle.begin(), kClipColourCycle.end(), marker->colour);
        const std::size_t index = it == kClipColourCycle.end() ? 0u : static_cast<std::size_t> (it - kClipColourCycle.begin());
        const std::uint32_t next = kClipColourCycle[(index + 1u) % kClipColourCycle.size()];
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setMarkerColour (markerId, next)).applied())
            return { id, state, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "marker edit did not persist" }, false };
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult toggleMetronome()
    {
        const UiActionId id = UiActionId::TransportToggleMetronome;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (! context_.metronomeEnabled && playback_ != nullptr
            && playback_->metronomePreparationStatus() != engine::TimeLookupStatus::Ok)
        {
            reportStatus ("Metronome unavailable: musical timing cannot be represented", true);
            return { id, { false, "metronome timing preparation failed" }, false };
        }
        context_.metronomeEnabled = ! context_.metronomeEnabled;
        applyMetronomeToPlayback();
        ++context_.commandDispatchCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult copySelectedTimelineClip()
    {
        const UiActionId id = UiActionId::TimelineClipCopy;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        UiClipClipboard clipboard;
        const auto captureStatus = makeClipboardForSelection (clipboard);
        if (captureStatus != TimelineCoordinateStatus::Ok) return timelineCoordinateRefusal (captureStatus, id);
        if (clipboard.empty())
            return { id, { false, "timeline clip missing" }, false };

        clipClipboard_ = std::move (clipboard);
        context_.clipboardHasClip = true;
        ++context_.commandDispatchCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult cutSelectedTimelineClip()
    {
        const UiActionId id = UiActionId::TimelineClipCut;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        UiClipClipboard clipboard;
        const auto captureStatus = makeClipboardForSelection (clipboard);
        if (captureStatus != TimelineCoordinateStatus::Ok) return timelineCoordinateRefusal (captureStatus, id);
        if (clipboard.empty())
            return { id, { false, "timeline clip missing" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        for (engine::EntityId clipId : selectedTimelineClipIds_)
        {
            const engine::ProjectEditCommand command = findMidiClip (clipId) != nullptr
                ? engine::ProjectEditCommand::removeMidiClip (clipId)
                : engine::ProjectEditCommand::deleteClip (clipId);
            if (! nextUndo.apply (nextProject, command).applied())
                return { id, state, false };
        }
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };

        clipClipboard_ = clipboard;
        selectedTimelineClipIds_.clear();
        selectedTimelineClipId_ = {};
        context_.clipboardHasClip = true;
        context_.timelineClipSelected = false;
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult pasteClipboardClipAtPlayhead()
    {
        const UiActionId id = UiActionId::TimelineClipPaste;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (clipClipboard_.empty())   // G3.5: MIDI entries count too
            return { id, { false, "clipboard has no clip" }, false };

        // Target: the selected mixer/rail Track, else the copied Clip's own Track family, else first.
        engine::EntityId targetTrackId;
        const int selectedStrip = selectedMixerTrackStripIndex();
        if (selectedStrip >= 0 && selectedStrip < static_cast<int> (project_.tracks.size()))
            targetTrackId = project_.tracks[static_cast<std::size_t> (selectedStrip)].id;
        else if (const engine::Clip* const sourceClip = findClip (selectedTimelineClipId_))
            targetTrackId = sourceClip->trackId;
        else if (! project_.tracks.empty())
            targetTrackId = project_.tracks.front().id;
        else
            return { id, { false, "no track to paste onto" }, false };

        return addClipsFromClipboard (id, state, clipClipboard_, targetTrackId,
                                      TimelineFramePoint::exact (std::max<std::int64_t> (0, context_.playheadFrame)),
                                      1);
    }

    [[nodiscard]] UiActionDispatchResult repeatPasteClipboardAtPlayhead()
    {
        const UiActionId id = UiActionId::TimelineClipRepeatPaste;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (clipClipboard_.empty())   // G3.5: MIDI entries count too
            return { id, { false, "clipboard has no clip" }, false };

        engine::EntityId targetTrackId;
        const int selectedStrip = selectedMixerTrackStripIndex();
        if (selectedStrip >= 0 && selectedStrip < static_cast<int> (project_.tracks.size()))
            targetTrackId = project_.tracks[static_cast<std::size_t> (selectedStrip)].id;
        else if (const engine::Clip* const sourceClip = findClip (selectedTimelineClipId_))
            targetTrackId = sourceClip->trackId;
        else if (! project_.tracks.empty())
            targetTrackId = project_.tracks.front().id;
        else
            return { id, { false, "no track to paste onto" }, false };

        return addClipsFromClipboard (
            id,
            state,
            clipClipboard_,
            targetTrackId,
            TimelineFramePoint::exact (std::max<std::int64_t> (0, context_.playheadFrame)),
            repeatPasteCount_);
    }

    [[nodiscard]] UiActionDispatchResult duplicateSelectedTimelineClip()
    {
        const UiActionId id = UiActionId::TimelineClipDuplicate;
        const auto state = registry_.stateFor (id, context_);
        if (! state.enabled) return { id, state, false };
        const auto anchor = timelineEntityView (selectedTimelineClipId_);
        UiClipClipboard copies;
        const auto status = makeClipboardForSelection (copies);
        if (status != TimelineCoordinateStatus::Ok) return timelineCoordinateRefusal (status, id);
        if (! anchor.valid || copies.empty()) return { id, { false, "timeline clip missing" }, false };
        return addClipsFromClipboard (id, state, copies, anchor.trackId, copies.sourceBounds.end, 1);
    }

    [[nodiscard]] UiActionDispatchResult setSelectedTimelineClipGain (float newGain)
    {
        return applySelectedTimelineClipGain (UiActionId::TimelineClipSetGain, newGain);
    }

    [[nodiscard]] UiActionDispatchResult stepSelectedTimelineClipGain (UiActionId id)
    {
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const engine::Clip* const clip = findClip (selectedTimelineClipId_);
        if (clip == nullptr)
            return { id, state, false };

        constexpr float oneDecibelRatio = 1.1220184543f;
        const float nextGain = id == UiActionId::TimelineClipGainIncrease
                                 ? clip->gain * oneDecibelRatio
                                 : clip->gain / oneDecibelRatio;
        return applySelectedTimelineClipGain (id, nextGain);
    }

    // All interactive stretch surfaces capture intent here. Geometry and playback stay committed
    // until serviceStretchPreparation adopts the owned worker's result on the Control thread.
    [[nodiscard]] UiActionDispatchResult stretchSelectedTimelineClipTo (engine::Tick timelineEnd)
    {
        const UiActionId id = UiActionId::TimelineClipTimeStretch;
        const engine::Clip* const clip = findClip (selectedTimelineClipId_);
        if (clip == nullptr || clip->srcLen == 0)
            return { id, { false, "timeline clip missing" }, false };
        if (timelineEnd <= clip->timelineStart)
            return { id, { false, "stretch must leave a positive clip length" }, false };
        const double factor = static_cast<double> (timelineEnd - clip->timelineStart)
                            / (static_cast<double> (clip->srcLen) * clipRateRatio (*clip));
        return applySelectedTimelineClipStretch (id, static_cast<float> (factor));
    }

    [[nodiscard]] UiActionDispatchResult setSelectedTimelineClipStretchFactor (float factor)
    {
        return applySelectedTimelineClipStretch (UiActionId::TimelineClipTimeStretch, factor);
    }

    [[nodiscard]] UiActionDispatchResult stretchSelectedTimelineClipToLoop()
    {
        const UiActionId id = UiActionId::TimelineClipStretchToLoop;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        const engine::Clip* const clip = findClip (selectedTimelineClipId_);
        const std::int64_t loopLength = playbackLoopEndFrame() - playbackLoopStartFrame();
        if (clip == nullptr || clip->srcLen == 0 || loopLength <= 0)
            return { id, { false, "no loop region" }, false };
        return applySelectedTimelineClipStretch (id, static_cast<float> (static_cast<double> (loopLength)
                                                                         / (static_cast<double> (clip->srcLen) * clipRateRatio (*clip))));
    }

    [[nodiscard]] UiActionDispatchResult applySelectedTimelineClipStretch (UiActionId id, float factor)
    {
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        const engine::Clip* const clip = findClip (selectedTimelineClipId_);
        if (clip == nullptr || clip->srcLen == 0)
            return { id, { false, "timeline clip missing" }, false };
        if (! std::isfinite (factor))
            return { id, { false, "stretch factor must be finite" }, false };
        const engine::Asset* const asset = project_.findAsset (clip->assetId);
        const auto* decoded = findDecodedAsset (clip->assetId);
        if (asset == nullptr || decoded == nullptr || decoded->samples == nullptr
            || ! clip->sourceWindowFits (*asset) || stretchViewWindow (*clip).srcLen == 0)
            return { id, { false, "stretch source audio unavailable" }, false };
        const float clamped = std::clamp (factor, 0.5f, 2.0f);
        invalidateStretchPreparation();
        PendingStretch pending;
        pending.request.key = { nextStretchRequestId_++, stretchRequestVersion_, attachGeneration_,
            project_.id, clip->trackId, clip->id, clip->assetId, asset->contentHash, decoded->samples,
            decoded->sampleRate.hz, project_.sampleRate.hz, decoded->channels,
            clip->srcOffset, clip->srcLen, static_cast<double> (clamped) };
        // Lookup only: a missing view is prepared by the worker, never during a gesture.
        pending.request.readyView = readyLiveRateMatchedView (*decoded, project_.sampleRate);
        pending.geometry = *clip;
        if (clip->timeBase != engine::TimeBase::SampleLocked)
        {
            pending.tempoMap = project_.tempoMap;
            pending.meterMap = project_.meterMap;
        }
        stretchLane_.submit (pending.request);
        pendingStretch_ = std::move (pending);
        context_.stretchPreparationPending = true;
        reportStatus ("Preparing stretch - Clip > Cancel Stretch Preparation", false);
        return { id, state, true };
    }

    [[nodiscard]] bool stretchPreparationPending() const noexcept { return pendingStretch_.has_value(); }
    [[nodiscard]] bool stretchPreparationRetiring() const noexcept
    {
        return stretchLane_.retiring();
    }

    [[nodiscard]] UiActionDispatchResult cancelStretchPreparation()
    {
        const UiActionId id = UiActionId::TimelineClipCancelStretch;
        const auto state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        invalidateStretchPreparation();
        reportStatus ("Stretch preparation cancelled", false);
        return { id, state, true };
    }

    bool serviceStretchPreparation()
    {
        if (pendingStretch_ && statusLineText_.empty())
            reportStatus ("Preparing stretch - Clip > Cancel Stretch Preparation", false);
        if (pendingStretch_ && ! stretchDependenciesMatch (*pendingStretch_))
        {
            invalidateStretchPreparation();
            reportStatus ("Stretch refused: target or source changed", true);
        }
        auto completed = stretchLane_.service();
        if (completed && pendingStretch_ && completed->key() == pendingStretch_->request.key)
        {
            const auto prepared = completed->eligibleForAdoption() ? completed->result() : nullptr;
            pendingStretch_.reset();
            context_.stretchPreparationPending = false;
            if (prepared == nullptr)
            {
                reportStatus ("Stretch refused: audio preparation failed", true);
                return false;
            }
            installPreparedStretch (*prepared);
            engine::Project nextProject = project_;
            engine::ProjectUndoStack nextUndo = undo_;
            const auto applied = nextUndo.apply (nextProject, engine::ProjectEditCommand::setClipStretch (
                prepared->key.clipId, static_cast<float> (prepared->key.stretchFactor),
                engine::timelineLengthForSource (prepared->key.srcLen,
                    engine::rateRatio (prepared->key.sourceRateHz, prepared->key.viewRateHz),
                    prepared->key.stretchFactor)));
            // Preflight every required view/stretch before entering a compiler with a synchronous
            // offline fallback. Interactive completion must have all of its prepared inputs already.
            if (! applied.applied() || ! stretchPlaybackInputsReady (nextProject))
            {
                reportStatus ("Stretch refused: required prepared audio unavailable", true);
                return false;
            }
            if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            {
                reportStatus ("Stretch refused: timeline edit did not persist", true);
                return false;
            }
            ++context_.commandDispatchCount;
            ++context_.timelineEditCount;
            reportStatus ("Stretch ready", false);
            return true;
        }
        return false;
    }

    // G2.12: the clip's own colour cycle - 0 = follow the track, then the SAME track palette the rail row cycles through
    // (the layout pass, step 1), so a clip colour always looks native. ADR-0063: shared values.
    static constexpr std::array<std::uint32_t, 1u + colours::trackPaletteSize> kClipColourCycle {
        engine::kTrackColourUnset, colours::trackPalette[0], colours::trackPalette[1], colours::trackPalette[2],
        colours::trackPalette[3], colours::trackPalette[4], colours::trackPalette[5], colours::trackPalette[6],
        colours::trackPalette[7] };
    static_assert (colours::trackPaletteSize == 8u, "kClipColourCycle lists every palette entry");

    [[nodiscard]] UiActionDispatchResult cycleSelectedTimelineClipColour()
    {
        const UiActionId id = UiActionId::TimelineClipColourNext;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        const engine::Clip* const clip = findClip (selectedTimelineClipId_);
        if (clip == nullptr)
            return { id, { false, "timeline clip missing" }, false };
        const auto it = std::find (kClipColourCycle.begin(), kClipColourCycle.end(), clip->colour);
        const std::size_t index = it == kClipColourCycle.end() ? 0u : static_cast<std::size_t> (it - kClipColourCycle.begin());
        const std::uint32_t next = kClipColourCycle[(index + 1u) % kClipColourCycle.size()];
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setClipColour (selectedTimelineClipId_, next)).applied())
            return { id, state, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    // G2.13: clip processing, all non-destructive — the asset is never touched.
    static constexpr float kNormalizeTargetPeak = 0.89125094f;      // -1 dBFS
    static constexpr float kStripSilenceThreshold = 0.01f;          // -40 dBFS
    static constexpr double kStripSilenceMinRunSeconds = 0.05;

    [[nodiscard]] const UiDecodedAsset* findDecodedAsset (engine::EntityId assetId) const noexcept
    {
        for (const UiDecodedAsset& decoded : decodedAssets_)
            if (decoded.assetId == assetId)
                return &decoded;
        return nullptr;
    }

    [[nodiscard]] UiActionDispatchResult toggleSelectedTimelineClipReverse()
    {
        const UiActionId id = UiActionId::TimelineClipReverse;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        const engine::Clip* const clip = findClip (selectedTimelineClipId_);
        if (clip == nullptr)
            return { id, { false, "timeline clip missing" }, false };
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setClipReversed (selectedTimelineClipId_, ! clip->reversed)).applied())
            return { id, state, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };
        syncProjectEditContext();
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    // Normalize: the gain that lands the window's peak at -1 dBFS (a gain edit, so it undoes as one).
    [[nodiscard]] UiActionDispatchResult normalizeSelectedTimelineClip()
    {
        const UiActionId id = UiActionId::TimelineClipNormalize;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        const engine::Clip* const clip = findClip (selectedTimelineClipId_);
        if (clip == nullptr)
            return { id, { false, "timeline clip missing" }, false };
        const UiDecodedAsset* const decoded = findDecodedAsset (clip->assetId);
        if (decoded == nullptr || decoded->channels == 0 || clip->srcOffset > decoded->frames
            || clip->srcLen > decoded->frames - clip->srcOffset)
            return { id, { false, "timeline clip source missing" }, false };
        const std::size_t stride = decoded->channels;
        const std::size_t first = static_cast<std::size_t> (clip->srcOffset) * stride;
        const std::size_t count = static_cast<std::size_t> (clip->srcLen) * stride;
        float peak = 0.0f;
        const std::span<const float> source = decoded->interleaved();
        for (std::size_t n = first; n < first + count && n < source.size(); ++n)
            peak = std::max (peak, std::abs (source[n]));
        if (! std::isfinite (peak) || peak <= 0.0f)
            return { id, { false, "normalize: the clip is silent" }, false };
        return applySelectedTimelineClipGain (id, kNormalizeTargetPeak / peak);
    }

    // Strip Silence: every silent run (-40 dBFS for 50 ms or more) becomes split + delete edits
    // inside ONE transaction group, walked from the clip's end so earlier ticks stay valid.
    [[nodiscard]] UiActionDispatchResult stripSilenceSelectedTimelineClip()
    {
        const UiActionId id = UiActionId::TimelineClipStripSilence;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        const engine::Clip* const clip = findClip (selectedTimelineClipId_);
        if (clip == nullptr)
            return { id, { false, "timeline clip missing" }, false };
        if (clip->stretchFactor != 1.0f)
            return { id, { false, "strip silence needs an unstretched clip" }, false };
        const UiDecodedAsset* const decoded = findDecodedAsset (clip->assetId);
        if (decoded == nullptr || decoded->channels == 0 || clip->srcOffset > decoded->frames
            || clip->srcLen > decoded->frames - clip->srcOffset || ! project_.sampleRate.isValid())
            return { id, { false, "timeline clip source missing" }, false };
        // ADR-0055: scan in Asset frames, with a 50 ms minimum at the Asset's rate. Map absolute
        // source endpoints into the view before subtracting the Clip's playback boundary.
        const double r = clipRateRatio (*clip);
        const std::uint64_t windowFrames = std::min<std::uint64_t> (
            clip->srcLen, static_cast<std::uint64_t> (std::llround (static_cast<double> (std::max<engine::Tick> (0, clip->timelineLength)) / r)));
        const std::size_t stride = decoded->channels;
        const std::uint64_t scanOffset = clip->reversed ? clip->srcLen - windowFrames : 0;
        const std::size_t first = static_cast<std::size_t> (clip->srcOffset + scanOffset) * stride;
        const auto minRun = static_cast<std::uint64_t> (std::llround (kStripSilenceMinRunSeconds * decoded->sampleRate.hz));
        std::vector<engine::SilentRun> runs = engine::detectSilentRuns (
            decoded->interleaved().subspan (first, static_cast<std::size_t> (windowFrames) * stride),
            static_cast<int> (stride), windowFrames, kStripSilenceThreshold, minRun);
        if (runs.empty())
            return { id, { false, "strip silence: no silent stretch found" }, false };
        const bool reversed = clip->reversed;
        if (reversed)
            std::reverse (runs.begin(), runs.end());
        const auto viewStart = engine::viewFrameFor (clip->srcOffset, r);
        const auto viewEnd = engine::viewFrameFor (clip->srcOffset + clip->srcLen, r);

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        const auto clipIn = [] (const engine::Project& project, engine::EntityId clipId) -> const engine::Clip*
        {
            for (const engine::Clip& candidate : project.clips)
                if (candidate.id == clipId)
                    return &candidate;
            return nullptr;
        };
        engine::EntityId current = selectedTimelineClipId_;
        std::uint8_t seed = 0xD0u;
        bool ok = true;
        for (auto it = runs.rbegin(); it != runs.rend() && ok; ++it)
        {
            const engine::Clip* const working = clipIn (nextProject, current);
            if (working == nullptr) { ok = false; break; }
            const auto sourceStart = clip->srcOffset + scanOffset + it->start;
            const auto sourceEnd = clip->srcOffset + scanOffset + it->end;
            const auto runStart = static_cast<engine::Tick> (reversed
                ? viewEnd - engine::viewFrameFor (sourceEnd, r)
                : engine::viewFrameFor (sourceStart, r) - viewStart);
            const auto runEnd = static_cast<engine::Tick> (reversed
                ? viewEnd - engine::viewFrameFor (sourceStart, r)
                : engine::viewFrameFor (sourceEnd, r) - viewStart);
            if (runEnd < working->timelineLength)   // keep what follows the run as its own clip
            {
                const auto leftSource = reversed ? working->srcOffset + working->srcLen - sourceStart
                                                 : sourceEnd - working->srcOffset;
                const engine::EntityId newId = allocateSessionEntityId (seed++, nextProject);
                ok = nextUndo.apply (nextProject, engine::ProjectEditCommand::splitClip (
                                         current, newId, runEnd, leftSource)).applied();
                if (! ok) break;
                if (reversed)
                    current = newId;   // the higher-source fragment is the temporal head
            }
            if (runStart > 0)   // the silent piece becomes its own clip, then goes
            {
                const engine::Clip* const head = clipIn (nextProject, current);
                if (head == nullptr) { ok = false; break; }
                const auto leftSource = reversed ? head->srcOffset + head->srcLen - sourceEnd
                                                 : sourceStart - head->srcOffset;
                const engine::EntityId newId = allocateSessionEntityId (seed++, nextProject);
                const engine::EntityId silentId = reversed ? current : newId;
                ok = nextUndo.apply (nextProject, engine::ProjectEditCommand::splitClip (current, newId, runStart, leftSource)).applied()
                  && nextUndo.apply (nextProject, engine::ProjectEditCommand::deleteClip (silentId)).applied();
                if (reversed)
                    current = newId;
            }
            else   // the run starts the clip: the head itself is the silence
            {
                ok = nextUndo.apply (nextProject, engine::ProjectEditCommand::deleteClip (current)).applied();
                current = engine::EntityId {};
                break;
            }
        }
        if (! ok || ! nextUndo.endTransactionGroup())
            return { id, { false, "strip silence: an edit was refused" }, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };
        if (! current.isValid())
            selectedTimelineClipIds_.clear();
        else
        {
            selectedTimelineClipIds_.assign (1, current);
            selectedTimelineClipId_ = current;
        }
        syncProjectEditContext();
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult toggleSelectedTimelineClipMute()
    {
        const UiActionId id = UiActionId::TimelineClipToggleMute;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        const engine::Clip* const clip = findClip (selectedTimelineClipId_);
        const engine::MidiClip* const midiClip = clip == nullptr ? findMidiClip (selectedTimelineClipId_) : nullptr;   // G3.5
        if (clip == nullptr && midiClip == nullptr)
            return { id, { false, "timeline clip missing" }, false };
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditCommand command = clip != nullptr
            ? engine::ProjectEditCommand::setClipMuted (selectedTimelineClipId_, ! clip->muted)
            : engine::ProjectEditCommand::setMidiClipMuted (selectedTimelineClipId_, ! midiClip->muted);
        if (! nextUndo.apply (nextProject, command).applied())
            return { id, state, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };
        syncProjectEditContext();
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    // G2.10: the fade shapes and curve amounts of the selected clip (both ends).
    [[nodiscard]] UiActionDispatchResult setSelectedTimelineClipFadeShapes (engine::FadeShape fadeInShape,
                                                                            float fadeInCurve,
                                                                            engine::FadeShape fadeOutShape,
                                                                            float fadeOutCurve)
    {
        const UiActionId id = UiActionId::TimelineClipSetFades;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::setClipFadeShapes (selectedTimelineClipId_, fadeInShape, fadeInCurve,
                                                           fadeOutShape, fadeOutCurve));
        if (! applied.applied())
            return { id, state, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    // G2.10: one fade gesture = the new lengths AND a bend of that end's curve amount, as ONE
    // undo step (a transaction group of the two clip edits).
    [[nodiscard]] UiActionDispatchResult adjustSelectedTimelineClipFade (engine::Tick fadeIn,
                                                                         engine::Tick fadeOut,
                                                                         bool inEnd,
                                                                         float curveDelta)
    {
        const UiActionId id = UiActionId::TimelineClipSetFades;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };
        const engine::Clip* const clip = findClip (selectedTimelineClipId_);
        if (clip == nullptr)
            return { id, { false, "timeline clip missing" }, false };
        const float nextInCurve = std::clamp (clip->fadeInCurve + (inEnd ? curveDelta : 0.0f), -1.0f, 1.0f);
        const float nextOutCurve = std::clamp (clip->fadeOutCurve + (inEnd ? 0.0f : curveDelta), -1.0f, 1.0f);

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setClipFades (selectedTimelineClipId_, fadeIn, fadeOut)).applied()
            || ! nextUndo.apply (nextProject, engine::ProjectEditCommand::setClipFadeShapes (
                                                  selectedTimelineClipId_, clip->fadeInShape, nextInCurve,
                                                  clip->fadeOutShape, nextOutCurve)).applied()
            || ! nextUndo.endTransactionGroup())
        {
            return { id, state, false };
        }
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult setSelectedTimelineClipFades (engine::Tick fadeIn, engine::Tick fadeOut)
    {
        return applySelectedTimelineClipFades (UiActionId::TimelineClipSetFades, fadeIn, fadeOut);
    }

    [[nodiscard]] UiActionDispatchResult applyDefaultTimelineClipFades()
    {
        const UiActionId id = UiActionId::TimelineClipApplyDefaultFades;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const engine::Clip* const clip = findClip (selectedTimelineClipId_);
        if (clip == nullptr || ! project_.sampleRate.isValid())
            return { id, state, false };

        const double requestedTicks = UiThemeLayout::timelineClipDefaultFadeSeconds * project_.sampleRate.hz;
        if (! std::isfinite (requestedTicks)
            || requestedTicks > static_cast<double> (std::numeric_limits<engine::Tick>::max()))
            return { id, { false, "default fade length is invalid" }, false };

        const engine::Tick defaultTicks = std::max<engine::Tick> (1, static_cast<engine::Tick> (std::llround (requestedTicks)));
        const engine::Tick fadeTicks = std::min (defaultTicks, std::max<engine::Tick> (0, clip->timelineLength / 2));
        return applySelectedTimelineClipFades (id, fadeTicks, fadeTicks);
    }

    // Automation lane canvas verbs (usable-DAW P1): target ANY track's fader lane by owner id,
    // creating the lane on first use (grouped with the first breakpoint into one undo step).
    [[nodiscard]] const engine::AutomationLaneData* trackFaderAutomationLane (engine::EntityId trackId) const noexcept
    {
        return automationLaneForTarget (trackId,
                                        engine::AutomationTargetRole::TrackFader,
                                        engine::FaderNode::kGainParameterId);
    }

    // E20: any (owner, role, paramId) automation target — the general lane finder.
    [[nodiscard]] const engine::AutomationLaneData* automationLaneForTarget (
        engine::EntityId ownerEntity,
        engine::AutomationTargetRole role,
        std::uint32_t paramId) const noexcept
    {
        for (const engine::AutomationLaneData& lane : project_.automationLanes)
            if (lane.ownerEntity == ownerEntity && lane.role == role && lane.paramId == paramId)
                return &lane;

        return nullptr;
    }

    [[nodiscard]] UiActionDispatchResult addAutomationBreakpointToTrackLane (engine::EntityId trackId,
                                                                             engine::Tick tick,
                                                                             double value)
    {
        return addAutomationBreakpointToLane (trackId,
                                              engine::AutomationTargetRole::TrackFader,
                                              engine::FaderNode::kGainParameterId,
                                              tick, value);
    }

    // E20: add a breakpoint to ANY automation target, creating the lane on first use (grouped
    // with the first breakpoint into one undo step) — the fader-only law generalized.
    [[nodiscard]] UiActionDispatchResult addAutomationBreakpointToLane (engine::EntityId ownerEntity,
                                                                        engine::AutomationTargetRole role,
                                                                        std::uint32_t paramId,
                                                                        engine::Tick tick,
                                                                        double value)
    {
        const UiActionId id = UiActionId::TimelineAutomationAddBreakpoint;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (tick < 0 || ! std::isfinite (value))
            return { id, { false, "breakpoint payload invalid" }, false };

        const double clampedValue = std::clamp (value, 0.0, 1.0);
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const bool grouped = nextUndo.beginTransactionGroup();

        engine::EntityId laneId;
        if (const engine::AutomationLaneData* const lane = automationLaneForTarget (ownerEntity, role, paramId))
        {
            laneId = lane->id;
        }
        else
        {
            laneId = allocateSessionEntityId (0xE2u, nextProject);
            engine::ProjectEditCommand createLane;
            createLane.verb = engine::ProjectEditVerb::AddAutomationLane;
            createLane.automationLaneId = laneId;
            createLane.automationOwnerId = ownerEntity;
            createLane.automationRole = role;
            createLane.automationParamId = paramId;
            if (! nextUndo.apply (nextProject, createLane).applied())
            {
                if (grouped)
                    (void) nextUndo.endTransactionGroup();
                return { id, { false, "automation lane create failed" }, false };
            }
        }

        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::addAutomationBreakpoint (laneId, tick, clampedValue,
                                                                 engine::AutomationCurveType::Linear));
        if (grouped)
            (void) nextUndo.endTransactionGroup();
        if (! applied.applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "automation edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineAutomationBreakpointEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult moveAutomationBreakpointTo (engine::EntityId laneId,
                                                                     engine::Tick oldTick,
                                                                     engine::Tick newTick,
                                                                     double newValue)
    {
        const UiActionId id = UiActionId::TimelineAutomationAddBreakpoint;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (oldTick < 0 || newTick < 0 || ! std::isfinite (newValue))
            return { id, { false, "breakpoint payload invalid" }, false };

        const double clampedValue = std::clamp (newValue, 0.0, 1.0);
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const bool grouped = nextUndo.beginTransactionGroup();

        bool ok = true;
        if (newTick != oldTick)
            ok = nextUndo.apply (nextProject,
                                 engine::ProjectEditCommand::moveAutomationBreakpoint (laneId, oldTick, newTick))
                     .applied();
        if (ok)
            ok = nextUndo.apply (nextProject,
                                 engine::ProjectEditCommand::setAutomationBreakpointValue (laneId, newTick, clampedValue))
                     .applied();
        if (grouped)
            (void) nextUndo.endTransactionGroup();
        if (! ok)
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "automation edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineAutomationBreakpointEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult removeAutomationBreakpointAtTick (engine::EntityId laneId,
                                                                           engine::Tick tick)
    {
        const UiActionId id = UiActionId::TimelineAutomationDeleteBreakpoint;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::removeAutomationBreakpoint (laneId, tick)).applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "automation edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineAutomationBreakpointEditCount;
        return { id, state, true };
    }

    // N5: the persisted, undoable automation write mode (Read/Touch/Latch). No UiActionId — like
    // the automation target chooser, this is a plain dropdown with no natural keyboard shortcut;
    // enablement is decided directly (a project must be loaded), not through the registry.
    [[nodiscard]] UiActionDispatchResult setAutomationMode (engine::AutomationMode mode)
    {
        constexpr UiActionId id = UiActionId::Count;
        if (! context_.projectLoaded)
            return { id, { false, "no project loaded" }, false };

        if (! engine::automationModeIsKnown (mode))
            return { id, { false, "invalid automation mode" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::setAutomationMode (mode)).applied())
            return { id, { false, "automation mode unchanged" }, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "automation mode did not persist" }, false };

        ++context_.commandDispatchCount;
        return { id, {}, true };
    }

    // N8: the persisted, undoable punch region. `enabled = false` clears back to no-punch — the
    // capture window is then gated only by count-in, exactly like before this field existed. No
    // UiActionId — like the automation mode chooser, a ruler drag has no natural keyboard
    // shortcut.
    [[nodiscard]] UiActionDispatchResult setPunchRegion (bool enabled, engine::Tick startFrame, engine::Tick endFrame)
    {
        constexpr UiActionId id = UiActionId::Count;
        if (! context_.projectLoaded)
            return { id, { false, "no project loaded" }, false };

        const engine::PunchRegion region { enabled, startFrame, endFrame };
        if (! region.isValid())
            return { id, { false, "invalid punch region" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::setPunchRegion (enabled, startFrame, endFrame)).applied())
            return { id, { false, "punch region unchanged" }, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "punch region did not persist" }, false };

        ++context_.commandDispatchCount;
        return { id, {}, true };
    }

    // N8: the persisted punch region, for the UI to paint/hit-test on the ruler.
    [[nodiscard]] engine::PunchRegion punchRegion() const noexcept { return project_.punchRegion; }

    // G4.6 / ADR-0052: while a ride lasts you hear it. Its start suspends the target's compiled lane on the
    // running graph (the lane emits nothing and the live sets below are accepted for that one target); its
    // end resumes the lane. Both ride the ordered command lane, ahead of the ride's own live values. A
    // target with no lane yet suspends nothing — no lane owns it, so its live values are heard anyway.
    [[nodiscard]] bool setAutomationRideSuspended (engine::EntityId owner,
                                                   engine::AutomationTargetRole role,
                                                   std::uint32_t paramId,
                                                   bool suspended)
    {
        engine::NodeId node = 0;
        engine::ParameterId parameter = 0;
        if (playback_ == nullptr || ! playback_->hasLiveGraph()
            || ! engine::projectAutomationRideTarget (owner, role, paramId, node, parameter))
            return false;
        return playback_->postLiveSetAutomationSuspended (node, parameter, suspended);
    }

    // G4.6 / ADR-0052: a ride's live value (the lane's normalized 0..1, mapped by the node's own event law
    // so what you hear riding is what the written lane plays back). Not persisted — the ride commits once,
    // at its end. A disabled insert's node keeps its transparent defaults (one law with the FX param edit).
    [[nodiscard]] bool postAutomationRideValue (engine::EntityId owner,
                                                engine::AutomationTargetRole role,
                                                std::uint32_t paramId,
                                                double normalized)
    {
        engine::NodeId node = 0;
        engine::ParameterId parameter = 0;
        if (playback_ == nullptr || ! playback_->hasLiveGraph() || ! std::isfinite (normalized)
            || ! engine::projectAutomationRideTarget (owner, role, paramId, node, parameter))
            return false;

        const double value = std::clamp (normalized, 0.0, 1.0);
        switch (role)
        {
            case engine::AutomationTargetRole::TrackFader:
            case engine::AutomationTargetRole::BusFader:
            case engine::AutomationTargetRole::SendLevel:
                return playback_->postLiveSetGain (node, engine::FaderNode::linearGainForNormalizedEvent (value));
            case engine::AutomationTargetRole::TrackPan:
            case engine::AutomationTargetRole::BusPan:
                return playback_->postLiveSetPan (node, engine::PanNode::panForNormalizedEvent (value));
            case engine::AutomationTargetRole::FxInsertParam:
            {
                const engine::FxInsert* const insert = project_.findFxInsert (owner);
                if (insert == nullptr || ! insert->enabled)
                    return false;
                return playback_->postLiveSetFxParam (node, parameter, value);
            }
            case engine::AutomationTargetRole::InstrumentParam:   // G4.6: the Track's Instrument
                return playback_->postLiveSetFxParam (node, parameter, value);
        }
        return false;
    }

    // N5: one sampled point of a live Touch/Latch control ride — (tick, normalized value).
    using AutomationTouchSample = AutomationRideSample;

    // N5: commit an entire Touch/Latch "ride" — every breakpoint sampled during one continuous
    // control move — as ONE undo step (one pass: see commitAutomationPasses).
    [[nodiscard]] UiActionDispatchResult commitAutomationTouchRide (
        engine::EntityId ownerEntity,
        engine::AutomationTargetRole role,
        std::uint32_t paramId,
        const std::vector<AutomationTouchSample>& samples)
    {
        if (samples.empty() || ! ownerEntity.isValid())
            return { UiActionId::Count, { false, "no ride to commit" }, false };
        return commitAutomationPasses ({ AutomationRidePass { AutomationRideTarget { ownerEntity, role, paramId }, samples } },
                                       false);
    }

    // N5 / G4.6 (ADR-0052): commit closed ride passes as ONE undo step. Each pass resolves its lane ONCE
    // against the working copy (creating it on a first ride) and REPLACES the span it wrote (edge anchors keep
    // the curve outside it), so a second pass over the same bars rewrites them. Samples whose tick runs
    // backwards (a loop wrap) start a new pass inside the same step; a sample that compiles onto the previous
    // one's audio frame updates it (the lane compiler refuses two points on one frame). `returnToTouch` (the
    // end of a Write pass) sets the mode back to Touch inside the same step. The caller (a ride) never adopts
    // mid-ride: one pass must be one undo step, and a per-sample engine rebuild would glitch the very playback
    // being ridden. A commit whose lanes would exceed the engine's per-block event budget is refused whole,
    // with the reason on the status line — never thinned or dropped silently.
    [[nodiscard]] UiActionDispatchResult commitAutomationPasses (const std::vector<AutomationRidePass>& passes,
                                                                 bool returnToTouch)
    {
        constexpr UiActionId id = UiActionId::Count;
        if (! context_.projectLoaded || passes.empty())
            return { id, { false, "no ride to commit" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const bool grouped = nextUndo.beginTransactionGroup();
        const auto fail = [&] (const char* reason) -> UiActionDispatchResult {
            if (grouped)
                (void) nextUndo.endTransactionGroup();
            return { id, { false, reason }, false };
        };

        engine::CompiledTempoMap tempoMap;
        if (! engine::CompiledTempoMap::build (
                engine::TempoMapView { nextProject.tempoMap.data(), nextProject.tempoMap.size() }, nextProject.sampleRate, tempoMap))
            return fail ("automation ride payload invalid");

        for (const AutomationRidePass& pass : passes)
        {
            const AutomationRideTarget& target = pass.target;
            if (! target.owner.isValid() || pass.samples.empty())
                return fail ("automation ride payload invalid");

            engine::EntityId laneId;
            const auto existingLane = std::find_if (
                nextProject.automationLanes.begin(), nextProject.automationLanes.end(),
                [&] (const engine::AutomationLaneData& lane) {
                    return lane.ownerEntity == target.owner && lane.role == target.role && lane.paramId == target.paramId;
                });
            if (existingLane != nextProject.automationLanes.end())
            {
                laneId = existingLane->id;
            }
            else
            {
                laneId = allocateSessionEntityId (0xE2u, nextProject);
                engine::ProjectEditCommand createLane;
                createLane.verb = engine::ProjectEditVerb::AddAutomationLane;
                createLane.automationLaneId = laneId;
                createLane.automationOwnerId = target.owner;
                createLane.automationRole = target.role;
                createLane.automationParamId = target.paramId;
                if (! nextUndo.apply (nextProject, createLane).applied())
                    return fail ("automation lane create failed");
            }

            // The runs: rising ticks, one point per compiled frame.
            std::vector<std::vector<engine::AutomationBreakpoint>> runs;
            std::int64_t previousFrame = -1;
            for (const AutomationRideSample& sample : pass.samples)
            {
                std::int64_t frame = 0;
                if (sample.tick < 0 || ! std::isfinite (sample.value)
                    || ! engine::compiledAutomationFrameForTick (tempoMap, sample.tick, frame))
                    return fail ("automation ride payload invalid");

                const engine::AutomationBreakpoint point { sample.tick, std::clamp (sample.value, 0.0, 1.0),
                                                           engine::AutomationCurveType::Linear };
                if (runs.empty() || sample.tick <= runs.back().back().tick)
                    runs.push_back ({ point });
                else if (frame <= previousFrame)
                    runs.back().back().value = point.value;
                else
                    runs.back().push_back (point);
                previousFrame = frame;
            }

            std::vector<engine::AutomationBreakpoint> points;
            for (const std::vector<engine::AutomationBreakpoint>& run : runs)
            {
                const auto lane = std::find_if (nextProject.automationLanes.begin(), nextProject.automationLanes.end(),
                                                [&] (const engine::AutomationLaneData& candidate) { return candidate.id == laneId; });
                if (lane == nextProject.automationLanes.end()
                    || engine::replaceAutomationSpan (lane->points, run, tempoMap, points) != engine::AutomationSpanEditStatus::Ok)
                    return fail ("automation ride payload invalid");
                if (points != lane->points
                    && ! nextUndo.replaceAutomationLanePoints (nextProject, laneId, std::move (points)).applied())
                    return fail ("automation ride payload invalid");
            }
        }

        if (returnToTouch && nextProject.automationMode != engine::AutomationMode::Touch
            && ! nextUndo.apply (nextProject, engine::ProjectEditCommand::setAutomationMode (engine::AutomationMode::Touch)).applied())
            return fail ("automation mode unchanged");

        if (grouped)
            (void) nextUndo.endTransactionGroup();

        if (! engine::projectAutomationFitsEventBudget (nextProject, playbackMaxBlockSize_))
        {
            reportStatus ("Automation pass not written: too dense for the engine to play (event budget)", true);
            return { id, { false, "automation pass exceeds the event budget" }, false };
        }

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "automation ride did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineAutomationBreakpointEditCount;
        return { id, {}, true };
    }

    // G4.6 / ADR-0052: the Eraser — a drag deletes the points a lane holds in [from, to] (ticks), one undo step.
    [[nodiscard]] UiActionDispatchResult eraseAutomationPoints (engine::EntityId owner,
                                                                engine::AutomationTargetRole role,
                                                                std::uint32_t paramId,
                                                                engine::Tick from,
                                                                engine::Tick to)
    {
        constexpr UiActionId id = UiActionId::Count;
        const engine::AutomationLaneData* const lane = automationLaneForTarget (owner, role, paramId);
        if (! context_.projectLoaded || lane == nullptr || to < from)
            return { id, { false, "no automation to erase" }, false };

        std::vector<engine::AutomationBreakpoint> kept;
        for (const engine::AutomationBreakpoint& point : lane->points)
            if (point.tick < from || point.tick > to)
                kept.push_back (point);
        if (kept.size() == lane->points.size())
            return { id, { false, "no points in the swept span" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.replaceAutomationLanePoints (nextProject, lane->id, std::move (kept)).applied())
            return { id, { false, "automation erase refused" }, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "automation erase did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineAutomationBreakpointEditCount;
        return { id, {}, true };
    }

    // G4.6 / ADR-0052: what a Write pass arms at play — every lane the selected strip owns (its fader, pan,
    // sends and instrument, and its inserts' parameters), each at the value it plays at the playhead.
    [[nodiscard]] std::vector<std::pair<AutomationRideTarget, double>> automationWriteTargetsAtPlayhead() const
    {
        std::vector<std::pair<AutomationRideTarget, double>> targets;
        const engine::EntityId owner = selectedSendOwnerEntityId();
        if (! owner.isValid() || ! project_.sampleRate.isValid())
            return targets;

        const engine::MixerStripState* const strip = engine::detail::findMixerStrip (project_, owner);
        engine::CompiledTempoMap tempoMap;
        if (strip == nullptr || ! compiledTempoMap (tempoMap))
            return targets;

        const auto ownedByStrip = [&] (engine::EntityId laneOwner) {
            if (laneOwner == owner)
                return true;
            for (const engine::FxInsert& insert : strip->fxChain)
                if (insert.id == laneOwner)
                    return true;
            return false;
        };
        const std::int64_t frame = std::max<std::int64_t> (0, context_.playheadFrame);
        std::vector<std::int64_t> frames;
        for (const engine::AutomationLaneData& lane : project_.automationLanes)
        {
            if (! ownedByStrip (lane.ownerEntity) || lane.points.empty()
                || ! engine::detail::compileAutomationPointFrames (tempoMap, lane.points, frames))
                continue;
            engine::AutomationCurveType curve = engine::AutomationCurveType::Linear;
            targets.push_back ({ AutomationRideTarget { lane.ownerEntity, lane.role, lane.paramId },
                                 engine::detail::automationValueAtCompiledFrame (lane.points, frames, frame, curve) });
        }
        return targets;
    }

    // R16: cycle a breakpoint's curve shape Linear→Hold→Bezier→Log→Linear through the undoable
    // SetAutomationBreakpointCurve verb (all four shapes persist since schema v21). Addressed
    // by lane id + exact tick — the canvas's Alt+click gesture resolves both.
    [[nodiscard]] UiActionDispatchResult cycleAutomationBreakpointCurveAtTick (engine::EntityId laneId,
                                                                               engine::Tick tick)
    {
        const UiActionId id = UiActionId::TimelineAutomationAddBreakpoint;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const engine::AutomationLaneData* lane = nullptr;
        for (const engine::AutomationLaneData& candidate : project_.automationLanes)
            if (candidate.id == laneId)
                lane = &candidate;
        if (lane == nullptr)
            return { id, { false, "automation lane missing" }, false };

        const engine::AutomationBreakpoint* point = nullptr;
        for (const engine::AutomationBreakpoint& candidate : lane->points)
            if (candidate.tick == tick)
                point = &candidate;
        if (point == nullptr)
            return { id, { false, "no breakpoint at tick" }, false };

        const auto next = static_cast<engine::AutomationCurveType> (
            (static_cast<std::uint8_t> (point->curveType) + 1u) % 4u);

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::setAutomationBreakpointCurve (
                                  laneId, tick, next)).applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "curve edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineAutomationBreakpointEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult addFirstTrackAutomationBreakpoint (
        engine::Tick tick = kFirstTrackAutomationBreakpointAddTick,
        double value = kFirstTrackAutomationBreakpointAddValue,
        engine::AutomationCurveType curve = engine::AutomationCurveType::Linear)
    {
        const UiActionId id = UiActionId::TimelineAutomationAddBreakpoint;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (! context_.timelineAutomationTrackLaneVisible)
            return { id, { false, "automation lane hidden" }, false };

        const engine::AutomationLaneData* const lane = firstTrackFaderAutomationLane();
        if (lane == nullptr)
            return { id, { false, "first Track fader automation lane missing" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::addAutomationBreakpoint (lane->id, tick, value, curve));

        if (! applied.applied())
            return { id, state, false };

        if (canAdoptEditWithoutPlaybackRebuild (nextProject))
        {
            if (! adoptEditedProjectWithoutPlaybackRebuild (std::move (nextProject), std::move (nextUndo)))
                return { id, { false, "automation breakpoint edit did not persist" }, false };
        }
        else if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
        {
            return { id, { false, "automation breakpoint edit did not persist" }, false };
        }

        context_.activePanel = UiPanel::Timeline;
        ++context_.commandDispatchCount;
        ++context_.timelineAutomationBreakpointEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult deleteLastFirstTrackAutomationBreakpoint()
    {
        const UiActionId id = UiActionId::TimelineAutomationDeleteBreakpoint;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (! context_.timelineAutomationTrackLaneVisible)
            return { id, { false, "automation lane hidden" }, false };

        const engine::AutomationLaneData* const lane = firstTrackFaderAutomationLane();
        if (lane == nullptr)
            return { id, { false, "first Track fader automation lane missing" }, false };

        if (lane->points.empty())
            return { id, { false, "first Track fader automation lane has no breakpoints" }, false };

        const engine::Tick tick = lane->points.back().tick;
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::removeAutomationBreakpoint (lane->id, tick));

        if (! applied.applied())
            return { id, state, false };

        if (canAdoptEditWithoutPlaybackRebuild (nextProject))
        {
            if (! adoptEditedProjectWithoutPlaybackRebuild (std::move (nextProject), std::move (nextUndo)))
                return { id, { false, "automation breakpoint edit did not persist" }, false };
        }
        else if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
        {
            return { id, { false, "automation breakpoint edit did not persist" }, false };
        }

        context_.activePanel = UiPanel::Timeline;
        ++context_.commandDispatchCount;
        ++context_.timelineAutomationBreakpointEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiAppLoadResult loadProjectBundle (
        const std::filesystem::path& bundlePath,
        std::span<const UiDecodedAsset> decodedAssets)
    {
        return loadProjectBundle (bundlePath, decodedAssets, playbackBaseBuildOptions());
    }

    [[nodiscard]] UiAppLoadResult loadProjectBundle (
        const std::filesystem::path& bundlePath,
        std::span<const UiDecodedAsset> decodedAssets,
        engine::OfflineRenderOptions options)
    {
        UiPreparedProjectBundle prepared;
        const auto result = UiPreparedProjectBundle::open (bundlePath, prepared);
        if (! result.ok())
            return result;
        return loadPreparedProjectBundle (std::move (prepared),
                                         { decodedAssets.begin(), decodedAssets.end() }, std::move (options));
    }

    [[nodiscard]] UiAppLoadResult loadPreparedProjectBundle (
        UiPreparedProjectBundle prepared, std::vector<UiDecodedAsset> ownedDecoded)
    {
        return loadPreparedProjectBundle (std::move (prepared), std::move (ownedDecoded), playbackBaseBuildOptions());
    }

    [[nodiscard]] UiAppLoadResult loadPreparedProjectBundle (
        UiPreparedProjectBundle prepared, std::vector<UiDecodedAsset> ownedDecoded,
        engine::OfflineRenderOptions options)
    {
        UiAppLoadResult result;
        if (! prepared.db_.isOpen())
        {
            result.status = UiAppLoadStatus::BundleOpenFailed;
            result.bundleResult = { persistence::BundleStatus::FilesystemError, SQLITE_OK, 0,
                                    "no validated project bundle" };
            return result;
        }
        const auto bundlePath = prepared.db_.bundlePath();
        auto& loadedProject = prepared.project_;
        result.bundleResult = persistence::detail::ok();
        // ADR-0059: decodes handed in from outside are checked here (a published buffer is trusted afterwards); the
        // engine is given the OPENED project's buffers as its owners, so it copies nothing.
        for (const UiDecodedAsset& decoded : ownedDecoded)
            if (! decodedAudioIsValid (decoded) || ! UiDecodedAsset::allFinite (decoded.interleaved()))
            {
                result.status = UiAppLoadStatus::PlaybackBuildFailed;
                return result;
            }
        engine::PlaybackEngine::Result built;
        std::unique_ptr<engine::PlaybackEngine> loadedEngine;
        try
        {
#if defined (YESDAW_LISTENING_BUILD)
            const bool listening = app::containsMusicalAudio (loadedProject);
            std::uint64_t remaining = app::listeningBatchBytes;
            if (listening)
            {
                std::set<decltype (engine::EntityId{}.bytes)> seen;
                for (const auto& item : ownedDecoded)
                {
                    const auto* asset = loadedProject.findAsset (item.assetId);
                    if (!asset || item.frames != asset->frames || item.channels != asset->channels
                        || item.sampleRate != asset->sampleRate || !seen.insert (item.assetId.bytes).second)
                    {
                        result.status = UiAppLoadStatus::PlaybackBuildFailed;
                        result.playbackStatus = engine::OfflineRenderStatus::AssetMetadataMismatch;
                        return result;
                    }
                }
                accountListeningBuffers (remaining);
                result.listeningFailure = app::checkListeningOpen (loadedProject, remaining);
                if (result.listeningFailure)
                {
                    result.status = UiAppLoadStatus::PlaybackBuildFailed;
                    return result;
                }
            }
#endif
            options.assetOwners = makeDecodedOwners (ownedDecoded, loadedProject.sampleRate);
            // ADR-0055: views at the OPENED project's rate (project_ is still the previous project here).
            std::vector<engine::DecodedAssetAudio> decodedViews = makeDecodedViews (
                ownedDecoded, engine::ResampleQuality::LivePlayback, nullptr, loadedProject.sampleRate);

            std::optional<engine::Project> engineStorage;   // ADR-0055: cross-rate windows in view frames
            const auto& projected = engineProjectFor (loadedProject, engineStorage);
#if defined (YESDAW_LISTENING_BUILD)
            if (listening)
            {
                std::vector<engine::AssetOwnership> originals;
                originals.reserve (ownedDecoded.size());
                for (const auto& item : ownedDecoded) originals.push_back ({ item.assetId, item.samples });
                result.listeningFailure = app::prepareListeningOpen (loadedProject, projected, originals,
                                                                     decodedViews, remaining, options);
                if (result.listeningFailure)
                {
                    pruneRateMatchedViews();
                    result.status = UiAppLoadStatus::PlaybackBuildFailed;
                    return result;
                }
            }
#endif
#if defined (YESDAW_LISTENING_BUILD)
            if (listening)
            {
                for (const auto& item : *options.listeningClips)
                    listeningBuffers_.emplace_back (item.samples());
                for (const auto& item : options.assetOwners)
                {
                    const auto* asset = loadedProject.findAsset (item.assetId);
                    if (asset && engine::assetNeedsRateMatchedView (*asset, loadedProject.sampleRate))
                        listeningBuffers_.emplace_back (item.samples);
                }
                for (const auto& item : options.stretchOwners) listeningBuffers_.emplace_back (item.samples);
            }
#endif
            built = engine::PlaybackEngine::create (
                projected,
                std::span<const engine::DecodedAssetAudio> (decodedViews.data(), decodedViews.size()),
                options);

            result.playbackStatus = built.status;
            result.projectError = built.projectError;
            result.mixerError = built.mixerError;

            if (built.ok())
            {
                loadedEngine = std::move (built.engine);
            }
            else if (built.status == engine::OfflineRenderStatus::EmptyTimeline)
            {
                // ADR-0041: a saved project with assets but no renderable Clips (every Clip deleted
                // before the shell was killed, or every Clip removed from a template) still opens with
                // a real transport rendering exact silence — the same fallback adoptEditedProject uses
                // when a live edit empties the timeline, so a user who deletes their last Clip never
                // ends up with a bundle that refuses to reopen.
                loadedEngine = engine::PlaybackEngine::createTransportOnly (loadedProject,
                                                                             playbackMaxBlockSize_);
            }

            if (loadedEngine == nullptr)
            {
                pruneRateMatchedViews();
                result.status = UiAppLoadStatus::PlaybackBuildFailed;
                return result;
            }
        }
        catch (const std::bad_alloc&)
        {
            pruneRateMatchedViews();
            result.status = UiAppLoadStatus::PlaybackBuildFailed;
            result.listeningFailure = "not enough memory to open the song";
            return result;
        }
        catch (const std::length_error&)
        {
            pruneRateMatchedViews();
            result.status = UiAppLoadStatus::PlaybackBuildFailed;
            result.listeningFailure = "the song exceeds a playback buffer limit";
            return result;
        }

        (void) loadedEngine->stop();
        drainTransport (*loadedEngine);

        attachProjectBundle (std::move (prepared.db_), bundlePath, std::move (loadedProject),
                             LastProjectRecord::Write, std::move (ownedDecoded));
        pruneRateMatchedViews();   // ADR-0055: the old project's views go; this one's (just built) stay
        decodedAssetViews_ = makeDecodedViews (decodedAssets_);
        listeningClips_ = options.listeningClips;
        cacheLoadedStretchOwners (built.preparedStretches);
        replacePlayback (std::move (loadedEngine));
        enqueueWaveformBuildsForDecodedAssets();

        resetContextForFreshPlayback();
        applyPersistedLoopRegionToPlayback();
        detectAutosaveRecoveryPrompt();

        result.status = UiAppLoadStatus::Ok;
        return result;
    }

    [[nodiscard]] UiActionDispatchResult dispatch (UiActionId id)
    {
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        switch (id)
        {
            case UiActionId::ProjectNew:
                return { id, { false, "new project not wired" }, false };

            case UiActionId::PianoRollMusicalTypingToggle:   // G3.6: the toggle releases held notes when it turns off
                return toggleMusicalTyping();

            case UiActionId::ProjectOpen:
                return { id, { false, "open path required" }, false };

            case UiActionId::ProjectImportAudio:
                return { id, { false, "audio import path required" }, false };

            case UiActionId::ProjectCancelImport:
                if (cancelAudioImport())
                {
                    ++context_.commandDispatchCount;
                    return { id, state, true };
                }
                return { id, { false, "no audio import pending" }, false };

            case UiActionId::ProjectExportAudio:
                return { id, { false, "audio export path required" }, false };

            case UiActionId::ProjectExportDawproject:
                return { id, { false, "DAWproject export path required" }, false };

            case UiActionId::ProjectImportMidiFixed:
            case UiActionId::ProjectImportMidi:   // G3.7: the shell's chooser / drop supplies the path
                return { id, { false, "MIDI import path required" }, false };

            case UiActionId::SamplerPadLoad:      // G3.9: the panel's pad verbs carry a key (and a file)
            case UiActionId::SamplerPadClear:
            case UiActionId::SamplerPadModeToggle:
                return { id, { false, "sampler pad key required" }, false };

            case UiActionId::ProjectExportMidi:
                return { id, { false, "MIDI export path required" }, false };

            case UiActionId::ProjectSaveAs:
                return { id, { false, "save-as path required" }, false };

            case UiActionId::ProjectSaveACopy:   // ADR-0060: the shell's chooser supplies the path
                return { id, { false, "save-a-copy path required" }, false };

            case UiActionId::ProjectSaveAsTemplate:   // ADR-0060: the shell asks for the name
                return { id, { false, "template name required" }, false };

            case UiActionId::ProjectSave:
            {
                const persistence::BundleResult saved = saveProjectBundle();
                if (! saved.ok())
                    reportStatus ("Save failed: " + saved.message, true);
                return { id, state, saved.ok() };
            }

            case UiActionId::TransportPlay:
            {
                const bool startingPlayback = ! context_.isPlaying;
                const std::int64_t playbackStart = context_.playheadFrame;
                UiActionDispatchResult result =
                    dispatchTransport (id, [this] { return playback_ != nullptr && postPlayStartingListen(); });
                if (result.dispatched && startingPlayback)
                    context_.playbackStartFrame = playbackStart;
                return result;
            }

            case UiActionId::TransportPlayFromLastLocate:
            {
                const std::int64_t targetFrame = context_.lastLocateFrame;
                UiActionDispatchResult result = dispatchTransport (id, [this, targetFrame] {
                    return playback_ != nullptr
                        && postLocateStartingListen (targetFrame)
                        && postPlayStartingListen();
                });
                if (result.dispatched)
                    context_.playbackStartFrame = targetFrame;
                return result;
            }

            case UiActionId::TransportShuttleFaster:
            {
                const bool startingPlayback = ! context_.isPlaying;
                const std::int64_t playbackStart = context_.playheadFrame;
                UiActionDispatchResult result = dispatchTransport (id, [this] {
                    if (playback_ == nullptr)
                        return false;
                    if (! context_.isPlaying)
                        return postPlayStartingListen();

                    const int nextRate = std::min (4, context_.shuttlePlaybackRate * 2);
                    return playback_->setPlaybackRate (nextRate);
                });
                if (result.dispatched && startingPlayback)
                    context_.playbackStartFrame = playbackStart;
                return result;
            }

            case UiActionId::TransportShuttleSlower:
                return dispatchTransport (id, [this] {
                    if (playback_ == nullptr || ! context_.isPlaying)
                        return false;
                    if (context_.shuttlePlaybackRate > 1)
                        return playback_->setPlaybackRate (context_.shuttlePlaybackRate / 2);

                    // Reverse playback is outside the engine contract. At 1x, J reaches the honest
                    // zero-speed boundary; the configured Stop policy owns the resulting position.
                    return stopPlaybackAtConfiguredPosition();
                });

            case UiActionId::TransportStop:
                if (context_.recordCountInActive)
                {
                    cancelRecordingCountIn();
                    ++context_.commandDispatchCount;
                    return { id, { true, "" }, true };
                }
                return dispatchTransport (id, [this] { return stopPlaybackAtConfiguredPosition(); });

            case UiActionId::TransportTogglePlayStop:
            {
                // G0.2: the LIVE engine state decides (not the tick-synced context copy), so a
                // transport that ran off the end since the last tick still toggles honestly. A
                // pending count-in counts as "playing" — Space cancels it, as Stop does.
                const bool playing = context_.recordCountInActive
                                  || (playback_ != nullptr && playback_->isPlaying());
                UiActionDispatchResult result = dispatch (playing ? UiActionId::TransportStop
                                                                  : UiActionId::TransportPlay);
                result.action = id;
                return result;
            }

            case UiActionId::TransportLocateStart:
            case UiActionId::TransportReturnToZero:
                return locatePlaybackAbsolute (id, 0);

            case UiActionId::TransportLocatePreviousGrid:
                return locatePlaybackRelative (id, -context_.snapGridTicks);

            case UiActionId::TransportLocateNextGrid:
                return locatePlaybackRelative (id, context_.snapGridTicks);

            case UiActionId::TransportLocatePreviousBar:
                return locatePlaybackRelative (id, -snapFramesForUnit (UiSnapUnit::Bar));

            case UiActionId::TransportLocateNextBar:
                return locatePlaybackRelative (id, snapFramesForUnit (UiSnapUnit::Bar));

            case UiActionId::TransportStoreLocatePoint1:
            case UiActionId::TransportStoreLocatePoint2:
            case UiActionId::TransportStoreLocatePoint3:
            case UiActionId::TransportStoreLocatePoint4:
            case UiActionId::TransportStoreLocatePoint5:
                return storeLocatePoint (id, state);

            case UiActionId::TransportRecallLocatePoint1:
            case UiActionId::TransportRecallLocatePoint2:
            case UiActionId::TransportRecallLocatePoint3:
            case UiActionId::TransportRecallLocatePoint4:
            case UiActionId::TransportRecallLocatePoint5:
                return recallLocatePoint (id, state);

            case UiActionId::TransportLocatePreviousMarker:
                return locateAdjacentTimelineMarker (id, false);

            case UiActionId::TransportLocateNextMarker:
                return locateAdjacentTimelineMarker (id, true);

            case UiActionId::TimelineRangeToLoop:
                return convertTimelineRangeToLoop (id, state);

            case UiActionId::TimelineRangeSplitEdges:
                return splitAtTimelineRangeEdges (id, state);
            case UiActionId::TimelineRangeCut:
                return editTimelineRange (id, state, true, true);
            case UiActionId::TimelineRangeCopy:
                return editTimelineRange (id, state, true, false);
            case UiActionId::TimelineRangeDelete:
            case UiActionId::TimelineRangeSilence:
                return editTimelineRange (id, state, false, true);
            case UiActionId::TimelineSelectAllFollowing:
                return selectAllFollowing (id, state);

            case UiActionId::TransportToggleLoop:
            {
                const UiActionDispatchResult toggled = dispatchTransport (id, [this] {
                    if (playback_ == nullptr)
                        return false;

                    if (playback_->loopEnabled())
                        return playback_->clearLoop();

                    if (playback_->frames() == 0
                        || playback_->frames() > static_cast<std::uint64_t> (std::numeric_limits<std::int64_t>::max()))
                        return false;

                    return playback_->setLoop (0, static_cast<std::int64_t> (playback_->frames()));
                });
                if (toggled.dispatched && ! persistLoopRegionFromPlayback())
                    return { id, { false, "loop region did not persist" }, false };
                return toggled;
            }

            case UiActionId::DeviceRefreshAudio:
                return refreshAudioDevices();

            case UiActionId::DeviceSelectTestAudio:
                return selectTestAudioDevice();

            case UiActionId::RecordingArmTrack:
                return toggleDefaultTrackRecordingArm();

            case UiActionId::RecordingSetMonitoringPolicy:
                return selectInputMonitoringPolicy();

            case UiActionId::TransportRecord:
            {
                stopAudition();   // ADR-0056: Record stops an audition (the real capture path stops it at its play)
                const UiAppRecordResult recorded = recordDeterministicTestAudioTake();
                return { id, recorded.actionState, recorded.ok() };
            }

            case UiActionId::RecordingAssembleComp:
                return assembleBasicRecordingCompSelection();

            case UiActionId::AutosaveRecoveryRestore:
                return restorePendingAutosaveSnapshot();

            case UiActionId::AutosaveRecoveryDiscard:
                return discardPendingAutosaveSnapshot();

            case UiActionId::EditUndo:
                return dispatchUndo (id, state);

            case UiActionId::EditRedo:
                return dispatchRedo (id, state);

            case UiActionId::ViewTimeline:
            case UiActionId::ViewMixer:
            case UiActionId::MixerReadMeters:
            case UiActionId::MixerReadLoudness:
            case UiActionId::MixerReadSends:
            case UiActionId::MixerReadFxSlots:
            case UiActionId::MixerReadGainReduction:
            case UiActionId::MixerReadBusFxSlots:
            case UiActionId::ProjectExportAudioCancel:   // ADR-0058: Cancel reaches a running export job
                if (activeExport_ != nullptr && ! activeExport_->terminal())
                {
                    activeExport_->cancel();
                    context_.audioExportCancelRequested = true;
                    ++context_.audioExportCancelCount;
                    ++context_.commandDispatchCount;
                    return { id, state, true };
                }
                return registry_.dispatch (id, context_);   // otherwise Esc's Pointer meaning

            case UiActionId::HelpShowTipsAgain:   // ADR-0073 §4: counted and enabled-checked by the registry, then emptied
            {
                const UiActionDispatchResult result = registry_.dispatch (id, context_);
                if (result.dispatched)
                    showTipsAgain();
                return result;
            }

            case UiActionId::HelpShowKeymap:
            case UiActionId::EditShowUndoHistory:   // G2.18
            case UiActionId::ViewInstrument:   // G3.1
            case UiActionId::ViewBrowser:      // G5.2 / ADR-0056
            case UiActionId::TimelineToolSelectPointer:
            case UiActionId::TimelineToolSelectPencil:
            case UiActionId::TimelineToolSelectScissors:
            case UiActionId::TimelineToolSelectHand:
            case UiActionId::TimelineToolSelectZoom:
            case UiActionId::TimelineToolSelectEraser:   // G3.2
            case UiActionId::TimelineToolSelectVelocity:
            case UiActionId::PianoRollControlLaneSelect:   // G3.3 (the shell sets the choice first)
            case UiActionId::PianoRollScaleRootSelect:     // G3.8 (setProjectScale carries the values)
            case UiActionId::PianoRollScaleSelect:
            case UiActionId::QuantizeGridSelect:          // G3.4 (likewise; the toggle flips in the registry)
            case UiActionId::QuantizeStrengthSet:
            case UiActionId::QuantizeSwingSet:
            case UiActionId::QuantizeNoteEndsToggle:
            case UiActionId::QuantizeHumanizeSet:
            case UiActionId::PianoRollStepInputToggle:   // G3.6: the registry flips the mode
            case UiActionId::TimelineZoomFitProject:
            case UiActionId::TimelineZoomFitLoop:
            case UiActionId::TimelineZoomIn:
            case UiActionId::TimelineZoomOut:
            case UiActionId::TimelineZoomToSelection:   // G2.5: the shell zooms; the registry counts
            case UiActionId::TimelineZoomTracksIn:      // G2.16: likewise
            case UiActionId::TimelineZoomTracksOut:
            case UiActionId::TimelineZoomBack:
            case UiActionId::TimelinePlayheadFollowContinuous:
            case UiActionId::TrackSelectPrevious:
            case UiActionId::TrackSelectNext:
            case UiActionId::TimelineTogglePlayheadFollow:
            case UiActionId::MasterMonitorDimToggle:    // ADR-0053: the registry flips the flag; the device
            case UiActionId::MasterMonitorMuteToggle:   // thread ramps to the new target
            {
                const UiActionDispatchResult result = registry_.dispatch (id, context_);
                publishMonitorTarget();
                return result;
            }

            case UiActionId::TransportToggleReturnToStartOnStop:
            case UiActionId::TransportToggleRecordCountIn:
            case UiActionId::ViewToggleSettingsRow:
            case UiActionId::MixerStripsNarrowToggle:   // G4.1: the flag lives in the context (the shell persists it)
            case UiActionId::ViewToggleInspector:
            case UiActionId::TimelineAutomationToggleTrackLane:
            case UiActionId::TimelineToggleMixerDock:
            case UiActionId::ViewMixWindow:   // the layout pass, step 10: the flag lives in the context
            case UiActionId::InspectorShowClipTab:
            case UiActionId::InspectorShowTrackTab:
            case UiActionId::EditModeOverlap:          // G2.6: the mode lives in the context
            case UiActionId::EditModeNoOverlap:
            case UiActionId::EditModeShuffle:
            case UiActionId::TimelineSnapModeGrid:     // G2.7: the mode lives in the context
            case UiActionId::TimelineSnapModeRelative:
            case UiActionId::TimelineSnapModeEvents:
            case UiActionId::TimelineSnapModeOff:
            {
                return registry_.dispatch (id, context_);
            }

            case UiActionId::TimelineSnapDisable:
            case UiActionId::TimelineSnapSetBar:
            case UiActionId::TimelineSnapSetBeat:
            case UiActionId::TimelineSnapSetSixteenth:
            {
                // The registry flips the abstract snap state; the model then overwrites the grid with
                // REAL frame counts derived from the head tempo/meter (a bar is a bar at this BPM).
                UiActionDispatchResult snapResult = registry_.dispatch (id, context_);
                if (snapResult.dispatched)
                {
                    snapUnit_ = id == UiActionId::TimelineSnapDisable ? UiSnapUnit::Off
                              : id == UiActionId::TimelineSnapSetBar ? UiSnapUnit::Bar
                              : id == UiActionId::TimelineSnapSetBeat ? UiSnapUnit::Beat
                              : UiSnapUnit::Sixteenth;
                    refreshSnapGrid();
                }
                return snapResult;
            }

            case UiActionId::MixerToggleFirstFxSlotEnabled:
                return toggleFirstTrackFxSlotEnabled();

            case UiActionId::MixerFxInsertAdd:
            case UiActionId::MixerFxInsertRemove:
            case UiActionId::MixerFxInsertToggle:
            case UiActionId::MixerFxInsertReorder:
            case UiActionId::MixerBusRename:
            case UiActionId::MixerBusRemove:
            case UiActionId::MixerSendSetTap:
            case UiActionId::MixerSendSetDestination:
            case UiActionId::MixerMasterSetFader:
            {
                const UiActionState currentState = registry_.stateFor (id, context_);
                if (! currentState.enabled)
                    return { id, currentState, false };

                return { id, { false, "FX slot payload required" }, false };
            }

            case UiActionId::TransportSetTempo:
            case UiActionId::TransportSetMeter:
            {
                const UiActionState currentState = registry_.stateFor (id, context_);
                if (! currentState.enabled)
                    return { id, currentState, false };

                return { id, { false, "time map payload required" }, false };
            }

            case UiActionId::TimelineClipCopy:
                return copySelectedTimelineClip();

            case UiActionId::TimelineClipCut:
                return cutSelectedTimelineClip();

            case UiActionId::TimelineClipPaste:
                return pasteClipboardClipAtPlayhead();

            case UiActionId::TimelineClipRepeatPaste:
                return repeatPasteClipboardAtPlayhead();

            case UiActionId::TimelineClipDuplicate:
                return duplicateSelectedTimelineClip();

            case UiActionId::TimelineClipSelectAllTrack:
                return selectAllTimelineClipsOnSelectedTrack();

            case UiActionId::TimelineClipSelectAllProject:
                return selectAllTimelineClipsInProject();

            case UiActionId::TimelineClipHeal:
                return healSelectedTimelineClips();

            case UiActionId::TimelineClipCrossfade:
                return crossfadeSelectedTimelineClips();

            case UiActionId::EditNudgeLeft:
            case UiActionId::EditNudgeRight:
            case UiActionId::EditNudgeLeftFine:
            case UiActionId::EditNudgeRightFine:
                return nudgeSelection (id);

            // G1.4: the Nudge value (CONTEXT): a unit of its own, never the snap grid by force.
            case UiActionId::EditNudgeValueGrid:
            case UiActionId::EditNudgeValueBar:
            case UiActionId::EditNudgeValueBeat:
            case UiActionId::EditNudgeValueSixteenth:
            case UiActionId::EditNudgeValueMs1:       // G2.8
            case UiActionId::EditNudgeValueMs10:
            case UiActionId::EditNudgeValueFrame:
            case UiActionId::EditNudgeValueSample:
            {
                const UiActionDispatchResult result = registry_.dispatch (id, context_);
                if (result.dispatched)
                    nudgeUnit_ = id == UiActionId::EditNudgeValueBar       ? UiNudgeUnit::Bar
                               : id == UiActionId::EditNudgeValueBeat      ? UiNudgeUnit::Beat
                               : id == UiActionId::EditNudgeValueSixteenth ? UiNudgeUnit::Sixteenth
                               : id == UiActionId::EditNudgeValueMs1       ? UiNudgeUnit::Ms1
                               : id == UiActionId::EditNudgeValueMs10      ? UiNudgeUnit::Ms10
                               : id == UiActionId::EditNudgeValueFrame     ? UiNudgeUnit::Frame
                               : id == UiActionId::EditNudgeValueSample    ? UiNudgeUnit::Sample
                                                                            : UiNudgeUnit::Grid;
                return result;
            }

            case UiActionId::TimelineClipGainIncrease:
            case UiActionId::TimelineClipGainDecrease:
                return stepSelectedTimelineClipGain (id);

            case UiActionId::TimelineClipApplyDefaultFades:
                return applyDefaultTimelineClipFades();

            case UiActionId::TransportToggleMetronome:
                return toggleMetronome();

            case UiActionId::TimelineMarkerAdd:
                return addTimelineMarkerAtTick (
                    static_cast<engine::Tick> (std::max<std::int64_t> (0, context_.playheadFrame)));

            case UiActionId::TimelineMarkerColourNext:   // G2.14: the shell routes the menu pick with its marker
                return { id, { false, "marker colour needs a marker under the pointer" }, false };

            case UiActionId::TimelineTempoChangeAdd:        return addTempoChangeAtPlayhead();        // G2.15
            case UiActionId::TimelineTempoChangeRemove:     return removeTempoChangeAtPlayhead();
            case UiActionId::TimelineTempoChangeToggleRamp: return toggleTempoRampAtPlayhead();
            case UiActionId::TimelineMeterChangeAdd:        return addMeterChangeAtPlayhead();
            case UiActionId::TimelineMeterChangeRemove:     return removeMeterChangeAtPlayhead();

            case UiActionId::TimelineMarkerRemove:
                return removeTimelineMarkerNearestTick (
                    static_cast<engine::Tick> (std::max<std::int64_t> (0, context_.playheadFrame)));

            case UiActionId::TimelineMidiClipAdd:
                return addMidiClipAtPlayhead();
            case UiActionId::TimelineMidiClipAddFixed:
                return addMidiClipAtPlayhead (engine::TimeBase::SampleLocked);

            case UiActionId::MixerFxInsertParamSet:
                return { id, { false, "FX param payload required" }, false };

            case UiActionId::MixerBusAdd:
                return addBusToMixer();

            case UiActionId::MixerSendAdd:
            case UiActionId::MixerSendRemove:
            case UiActionId::MixerSendSetLevel:
                return { id, { false, "send payload required" }, false };

            case UiActionId::MixerTrackSetOutput:
                return { id, { false, "track output payload required" }, false };

            case UiActionId::MixerSendAddNewBus:
                return addSendToNewBusOnSelectedStrip();

            case UiActionId::MixerTrackRouteToNewBus:
                return routeSelectedStripToNewBus();

            case UiActionId::MixerFxInsertSetSidechain:   // G4.4: setFxInsertSidechainOnSelectedStrip carries the source
                return { id, { false, "sidechain payload required" }, false };

            case UiActionId::MixerTargetSoloExclusive:   // G4.5: the selected Track or Bus
            {
                engine::EntityId ownerId;
                if (! selectedSendOwnerId (ownerId))
                    return { id, { false, "no track or bus strip selected" }, false };
                return soloStripExclusively (ownerId);
            }

            case UiActionId::MixerSoloClear:
                return clearAllSolos();
            case UiActionId::TimelineAutomationFollowsClipsToggle:   // G4.6 / ADR-0052
                return toggleAutomationFollowsClips();

            case UiActionId::MixerTrackSetInput:   // G4.1: setRecordingInputForTrack carries the channel
                return { id, { false, "track input payload required" }, false };

            case UiActionId::TrackSetInstrument:   // G3.1: setInstrumentOnSelectedTrack carries the kind
            case UiActionId::TrackInstrumentParamSet:   // setInstrumentParamOnSelectedTrack carries the value
                return { id, { false, "instrument payload required" }, false };

            case UiActionId::MixerSetFirstSendLevel:
                return setFirstTrackFirstSendLevel();

            case UiActionId::TimelineAutomationAddBreakpoint:
                return addFirstTrackAutomationBreakpoint();

            case UiActionId::TimelineAutomationDeleteBreakpoint:
                return deleteLastFirstTrackAutomationBreakpoint();

            case UiActionId::TimelineClipDelete:
                return deleteSelectedTimelineClip();

            case UiActionId::TrackAdd:
                return addAudioTrack();

            case UiActionId::TrackRename:
            case UiActionId::TrackRemove:
            case UiActionId::TrackReorder:
            case UiActionId::TrackDuplicate:
            case UiActionId::TrackMoveUp:
            case UiActionId::TrackMoveDown:
            case UiActionId::TrackToggleMute:
            case UiActionId::TrackToggleSolo:
            case UiActionId::TrackToggleArm:
            {
                const UiActionState currentState = registry_.stateFor (id, context_);
                if (! currentState.enabled)
                    return { id, currentState, false };

                return { id, { false, "track edit payload required" }, false };
            }

            case UiActionId::EditRenameSelection:
            {
                const UiActionState currentState = registry_.stateFor (id, context_);
                if (! currentState.enabled)
                    return { id, currentState, false };

                return { id, { false, "rename payload required" }, false };
            }

            case UiActionId::PianoRollNoteAdd:
            {
                const UiActionState currentState = registry_.stateFor (id, context_);
                if (! currentState.enabled)
                    return { id, currentState, false };

                return { id, { false, "note payload required" }, false };
            }

            case UiActionId::PianoRollNoteCut:
            case UiActionId::PianoRollNoteCopy:
                return copySelectedPianoRollNotes (id);
            case UiActionId::PianoRollNotePaste:
                return pastePianoRollNotes();
            case UiActionId::PianoRollNoteDelete:
                return deleteSelectedPianoRollNotes();

            case UiActionId::PianoRollNoteOctaveUp:
                return transposeSelectedPianoRollNotes (12);

            case UiActionId::PianoRollNoteOctaveDown:
                return transposeSelectedPianoRollNotes (-12);

            case UiActionId::PianoRollNoteQuantizeSelection:
                return quantizeSelectedPianoRollNotesToCurrentGrid();

            case UiActionId::PianoRollNoteSelectAll:
                return { id, registry_.stateFor (id, context_), selectAllPianoRollNotes() };

            case UiActionId::PianoRollNoteSelectPrevious:   // G3.2
                return selectAdjacentPianoRollNote (-1);

            case UiActionId::PianoRollNoteSelectNext:
                return selectAdjacentPianoRollNote (1);

            case UiActionId::ViewPianoRoll:
            {
                UiActionDispatchResult result = registry_.dispatch (id, context_);
                if (result.dispatched && ! context_.midiClipSelected)
                    (void) selectFirstMidiClip();
                return result;
            }

            case UiActionId::TimelineClipStretchToLoop:   // G2.9b
                return stretchSelectedTimelineClipToLoop();

            case UiActionId::TimelineClipCancelStretch:
                return cancelStretchPreparation();

            case UiActionId::TimelineClipToggleMute:   // G2.12
                return toggleSelectedTimelineClipMute();

            case UiActionId::TimelineClipColourNext:
                return cycleSelectedTimelineClipColour();

            case UiActionId::TimelineClipReverse:   // G2.13
                return toggleSelectedTimelineClipReverse();

            case UiActionId::TimelineClipNormalize:
                return normalizeSelectedTimelineClip();

            case UiActionId::TimelineClipStripSilence:
                return stripSilenceSelectedTimelineClip();

            case UiActionId::TimelineClipMove:
            case UiActionId::TimelineClipTrim:
            case UiActionId::TimelineClipSplit:
            case UiActionId::TimelineClipSetGain:
            case UiActionId::TimelineClipSetFades:
            case UiActionId::TimelineClipTimeStretch:
            {
                const UiActionState currentState = registry_.stateFor (id, context_);
                if (! currentState.enabled)
                    return { id, currentState, false };

                return { id, { false, "timeline edit payload required" }, false };
            }

            case UiActionId::MixerTargetToggleSoloSafe:
                return toggleSelectedMixerSoloSafe();

            case UiActionId::MixerTargetSetFader:
            case UiActionId::MixerTargetSetPan:
            case UiActionId::MixerTargetToggleMute:
            case UiActionId::MixerTargetToggleSolo:
            {
                const UiActionState currentState = registry_.stateFor (id, context_);
                if (! currentState.enabled)
                    return { id, currentState, false };

                return { id, { false, "mixer control payload required" }, false };
            }

            case UiActionId::PianoRollNoteSelect:
            case UiActionId::PianoRollNoteMove:
            case UiActionId::PianoRollNoteSetLength:
            case UiActionId::PianoRollNoteTranspose:
            case UiActionId::PianoRollNoteQuantize:
            case UiActionId::PianoRollNoteSetVelocity:
            case UiActionId::PianoRollNoteDuplicate:
            case UiActionId::PianoRollReadExpressionLanes:
            case UiActionId::PianoRollControlPointAdd:      // G3.3: the lane's verbs carry a payload (the shell's gestures)
            case UiActionId::PianoRollControlPointMove:
            case UiActionId::PianoRollControlPointDelete:
            case UiActionId::PianoRollControlLanePaint:
            case UiActionId::MidiClipTransposeSet:          // G3.5: the inspector rows carry the value
            case UiActionId::MidiClipVelocityOffsetSet:
            case UiActionId::MidiClipLoopSelect:
            case UiActionId::MidiClipMuteToggle:
            {
                const UiActionState currentState = registry_.stateFor (id, context_);
                if (! currentState.enabled)
                    return { id, currentState, false };

                return { id, { false, "piano roll payload required" }, false };
            }

            case UiActionId::Count:
                break;
        }

        return { id, { false, "unknown action" }, false };
    }

private:
    struct NoteClipboard
    {
        std::vector<engine::Note> notes;
        engine::EntityId primary;
        engine::TimeBase timeBase = engine::TimeBase::TempoLocked;
        engine::Tick clipStart = 0;
        std::shared_ptr<const engine::MusicalClickMap> clock;
    };

    [[nodiscard]] static std::vector<engine::Note> notesForIds (const engine::MidiClip& clip,
                                                                std::span<const engine::EntityId> ids)
    {
        std::vector<engine::Note> notes;
        notes.reserve (ids.size());
        for (const auto id : ids)
        {
            const auto* note = findNote (clip, id);
            if (note == nullptr) return {};
            notes.push_back (*note);
        }
        return notes;
    }

    [[nodiscard]] UiActionDispatchResult copySelectedPianoRollNotes (UiActionId id)
    {
        const auto state = registry_.stateFor (id, context_);
        if (! state.enabled) return { id, state, false };
        const auto* clip = findMidiClip (selectedMidiClipId_);
        if (clip == nullptr) return { id, { false, "Select a MIDI clip first" }, false };
        const auto ids = selectedMidiNoteIds_.empty()
            ? std::span<const engine::EntityId> { &selectedMidiNoteId_, 1 } : selectedMidiNoteIds();
        NoteClipboard copied { notesForIds (*clip, ids), selectedMidiNoteId_, clip->timeBase, clip->timelineStart,
                               playback_ != nullptr ? playback_->metronomeClock() : nullptr };
        if (copied.notes.empty()) return { id, { false, "Select notes to copy or cut" }, false };
        if (id == UiActionId::PianoRollNoteCut)
        {
            const auto result = deleteSelectedPianoRollNotes();
            if (! result.dispatched) return { id, { false, "Could not cut the selected notes" }, false };
        }
        else
            ++context_.commandDispatchCount;
        noteClipboard_ = std::move (copied);
        context_.clipboardHasNotes = true;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult pastePianoRollNotes()
    {
        const auto id = UiActionId::PianoRollNotePaste;
        const auto state = registry_.stateFor (id, context_);
        if (! state.enabled) return { id, state, false };
        const auto* clip = findMidiClip (selectedMidiClipId_);
        if (clip == nullptr) return { id, { false, "Select a MIDI clip first" }, false };
        const auto playhead = playheadTickForClip (*clip);
        if (! playhead || *playhead < clip->timelineStart)
            return { id, { false, "Place the playhead inside the MIDI clip" }, false };
        const auto start = *playhead - clip->timelineStart;
        if (noteClipboard_.timeBase == clip->timeBase)
            return insertPianoRollNotes (id, *clip, noteClipboard_.notes, noteClipboard_.primary, start);

        // Project both ends against the tempo map at copy time when transferring notes
        // between musical ticks and fixed frames. Anchor the resulting phrase at the playhead.
        const auto convert = [&] (engine::Tick relative, engine::Tick& converted) {
            if (! noteClipboard_.clock || noteClipboard_.clipStart < 0
                || relative > INT64_MAX - noteClipboard_.clipStart) return false;
            const auto absolute = noteClipboard_.clipStart + relative;
            auto point = TimelineFramePoint::exact (absolute);
            if (noteClipboard_.timeBase == engine::TimeBase::TempoLocked)
            {
                point.integerOrigin = 0;
                point.offset = noteClipboard_.clock->framePosition (absolute);
            }
            return timelineNativeFrameTarget (noteClipboard_.clock, clip->timeBase, point, converted)
                == TimelineCoordinateStatus::Ok;
        };
        auto converted = noteClipboard_.notes;
        for (auto& note : converted)
        {
            engine::Tick onset = 0, end = 0;
            if (! convert (note.startTick, onset) || ! convert (note.startTick + note.lengthTicks, end)
                || end < onset)
                return { id, { false, "Could not convert the timing of the copied notes" }, false };
            note.startTick = onset;
            note.lengthTicks = end - onset;
        }
        return insertPianoRollNotes (id, *clip, converted, noteClipboard_.primary, start);
    }

    // An explicit destination is used by single-note copy-drag. Duplicate repeats the phrase.
    [[nodiscard]] UiActionDispatchResult duplicatePianoRollNotes (engine::EntityId clipId,
                                                                  std::span<const engine::EntityId> noteIds,
                                                                  std::optional<engine::Tick> destination)
    {
        const auto id = UiActionId::PianoRollNoteDuplicate;
        const auto state = registry_.stateFor (id, context_);
        if (! state.enabled) return { id, state, false };
        const auto* clip = findMidiClip (clipId);
        if (clip == nullptr) return { id, { false, "no selected notes" }, false };
        return insertPianoRollNotes (id, *clip, notesForIds (*clip, noteIds), selectedMidiNoteId_, destination);
    }

    [[nodiscard]] UiActionDispatchResult insertPianoRollNotes (UiActionId id, const engine::MidiClip& clip,
        std::span<const engine::Note> sources, engine::EntityId sourcePrimary,
        std::optional<engine::Tick> destination)
    {
        const auto state = registry_.stateFor (id, context_);
        if (sources.empty()) return { id, { false, "no selected notes" }, false };
        const auto clipId = clip.id;
        engine::Tick first = sources.front().startTick;
        engine::Tick end = first;
        for (const auto& note : sources)
        {
            first = std::min (first, note.startTick);
            end = std::max (end, note.startTick + note.lengthTicks);
        }
        const auto start = destination.value_or (end);
        if (start < 0 || start > clip.timelineLength - (end - first))
            return { id, { false, id == UiActionId::PianoRollNoteDuplicate ? "The duplicate would extend past the clip"
                : "The pasted notes would extend past the clip" }, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        std::vector<engine::EntityId> copies;
        copies.reserve (sources.size());
        engine::EntityId primary;
        for (const auto& note : sources)
        {
            const auto copyId = allocateSessionEntityId (0xC7u, nextProject);
            auto command = engine::ProjectEditCommand::addNote (
                clipId, copyId, start + (note.startTick - first), note.lengthTicks, note.key,
                note.normalizedVelocity);
            command.notePitch = note.pitchNote;
            command.notePort = note.portIndex;
            command.noteChannel = note.channel;
            if (! nextUndo.apply (nextProject, command).applied())
                return { id, { false, "Could not insert the selected notes" }, false };
            copies.push_back (copyId);
            if (note.id == sourcePrimary)
                primary = copyId;
        }
        if (! nextUndo.endTransactionGroup() || ! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "The note edit could not be saved" }, false };

        selectedMidiClipId_ = clipId;
        selectedMidiNoteId_ = primary.isValid() ? primary : copies.front();
        selectedMidiNoteIds_ = std::move (copies);
        syncProjectEditContext();
        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    enum class MixerTargetKind : std::uint8_t
    {
        Track,
        Bus,
        // R11: the master strip — an FX-only target (no scalar strip controls; the master
        // fader keeps its own E19 verb).
        Master
    };

    struct MixerTargetSelection
    {
        MixerTargetKind kind = MixerTargetKind::Track;
        std::size_t index = 0;
    };

    [[nodiscard]] UiActionDispatchResult applySelectedTimelineClipGain (UiActionId id, float newGain)
    {
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied =
            nextUndo.apply (nextProject, engine::ProjectEditCommand::setClipGain (selectedTimelineClipId_, newGain));

        if (! applied.applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult applySelectedTimelineClipFades (UiActionId id,
                                                                         engine::Tick fadeIn,
                                                                         engine::Tick fadeOut)
    {
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::setClipFades (selectedTimelineClipId_, fadeIn, fadeOut));

        if (! applied.applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] const engine::Clip* findClip (engine::EntityId clipId) const noexcept
    {
        if (! clipId.isValid())
            return nullptr;

        for (const engine::Clip& clip : project_.clips)
            if (clip.id == clipId)
                return &clip;

        return nullptr;
    }

    [[nodiscard]] const engine::MidiClip* findMidiClip (engine::EntityId midiClipId) const noexcept
    {
        if (! midiClipId.isValid())
            return nullptr;

        for (const engine::MidiClip& midiClip : project_.midiClips)
            if (midiClip.id == midiClipId)
                return &midiClip;

        return nullptr;
    }

    // E8: a timeline selection entry can be an audio Clip or a MIDI clip — one view law for
    // existence, window, and owning track keeps every group gesture kind-aware.
    struct UiTimelineEntityView
    {
        bool valid = false;
        bool isMidi = false;
        engine::Tick timelineStart = 0;
        engine::Tick timelineLength = 0;
        engine::EntityId trackId;
        engine::TimeBase timeBase = engine::TimeBase::SampleLocked;
    };

    [[nodiscard]] UiTimelineEntityView timelineEntityView (engine::EntityId entityId) const noexcept
    {
        if (const engine::Clip* const clip = findClip (entityId))
            return { true, false, clip->timelineStart, clip->timelineLength, clip->trackId, clip->timeBase };
        if (const engine::MidiClip* const midiClip = findMidiClip (entityId))
            return { true, true, midiClip->timelineStart, midiClip->timelineLength, midiClip->trackId, midiClip->timeBase };
        return {};
    }

    [[nodiscard]] bool timelineEntityExists (engine::EntityId entityId) const noexcept
    {
        return timelineEntityView (entityId).valid;
    }

    [[nodiscard]] const engine::RecordingTake* findRecordingTake (engine::EntityId takeId) const noexcept
    {
        return project_.findRecordingTake (takeId);
    }

    [[nodiscard]] static const engine::Note* findNote (const engine::MidiClip& midiClip,
                                                       engine::EntityId noteId) noexcept
    {
        if (! noteId.isValid())
            return nullptr;

        for (const engine::Note& note : midiClip.notes)
            if (note.id == noteId)
                return &note;

        return nullptr;
    }

    void clearMixerTargetSelection() noexcept
    {
        selectedMixerTarget_ = {};
        context_.mixerTargetSelected = false;
        if (context_.activePanel == UiPanel::Mixer)
            context_.activePanel = UiPanel::Timeline;
    }

    [[nodiscard]] const engine::Track* findTrack (engine::EntityId trackId) const noexcept
    {
        if (! trackId.isValid())
            return nullptr;

        for (const engine::Track& track : project_.tracks)
            if (track.id == trackId)
                return &track;

        return nullptr;
    }

    [[nodiscard]] static const engine::AutomationLaneData* firstTrackFirstSendAutomationLane (
        const engine::Project& project) noexcept
    {
        if (project.tracks.empty())
            return nullptr;

        const engine::EntityId trackId = project.tracks.front().id;
        for (const engine::AutomationLaneData& lane : project.automationLanes)
        {
            if (lane.ownerEntity == trackId
                && lane.role == engine::AutomationTargetRole::SendLevel
                && lane.paramId == 0u)
            {
                return &lane;
            }
        }

        return nullptr;
    }

    // Drops the WHOLE arm set (M11) — the disarm-one path is toggleRecordingArmForTrack.
    void clearRecordingTrackInput() noexcept
    {
        armedTrackInputs_.clear();
        context_.recordingTrackArmed = false;
        context_.recordingInputSelected = false;
        context_.selectedRecordingTrackIndex = -1;
        context_.selectedRecordingInputChannel = -1;
        context_.selectedRecordingInputStereoPair = false;
        context_.isRecording = false;
        // E30/E31: no armed pick — the live input meters read silent and monitoring stops.
        // M13: the compensated path goes with it (a chain with no armed input is a lie).
        // G0.3: retired, not destroyed — the device thread may still be inside it.
        audioMonitorChain_.store (nullptr, std::memory_order_release);
        if (monitorChain_ != nullptr)
            retiredMonitorChains_.push_back ({ std::move (monitorChain_),
                                               deviceBlocksStarted_.load (std::memory_order_acquire) });
        reclaimRetiredAudioObjects();
        monitorChainBuilt_ = false;
        armedPickCount_.store (0u, std::memory_order_release);
        for (std::size_t index = 0; index < kMaxArmedRecordingTracks; ++index)
            armedPicksPacked_[index].store (0u, std::memory_order_release);
        // ADR-0067 §5: no control-thread stamp of 0 on the peak sources — silence comes from
        // "no block ran" (the audio thread's publish loop skips un-armed slots), not from a
        // second writer. The UI tick's cache fills with 0 for i >= armedCount.
        monitorDirectInput_.store (false, std::memory_order_release);
    }

    [[nodiscard]] const UiRecordingTrackInputSelection& primaryArmedInput() const noexcept
    {
        static const UiRecordingTrackInputSelection unarmed {};
        return armedTrackInputs_.empty() ? unarmed : armedTrackInputs_.front();
    }

    // M13: the LatencyCompensated monitor path — the armed Track's strip DSP applied to the
    // monitored input. Always stereo: PanNode widens/balances to 2 channels, exactly as the
    // strip does in the graph.
    static constexpr int kMonitorChainChannels = 2;
    struct MonitorChain
    {
        std::vector<std::unique_ptr<engine::Node>> nodes;   // the strip's order, head first
        std::array<std::vector<float>, kMonitorChainChannels> channelBuffers;
        std::array<float*, kMonitorChainChannels> channelPointers {};
        int baseChannel = 0;
        int pickWidth = 1;
        int maxBlockSize = 0;
        double sampleRateHz = 0.0;
        std::int64_t latencySamples = 0;
    };

    // M13: what the live compensated monitor path depends on. Everything here changes the DSP, so
    // the chain is rebuilt only when this changes — a strip edit, an arm change, a re-pick, a
    // policy change or a device change, never on every context sync.
    struct MonitorChainSignature
    {
        UiRecordingMonitoringPolicy policy = UiRecordingMonitoringPolicy::Unselected;
        engine::EntityId trackId;
        std::uint16_t inputChannel = 0;
        bool stereoPair = false;
        int maxBlockSize = 0;
        double sampleRateHz = 0.0;
        engine::MixerStripState strip;

        friend bool operator== (const MonitorChainSignature&, const MonitorChainSignature&) = default;
    };

    [[nodiscard]] MonitorChainSignature currentMonitorChainSignature() const
    {
        MonitorChainSignature signature;
        signature.policy = context_.selectedRecordingMonitoringPolicy;
        if (armedTrackInputs_.empty() || ! recordingDevice_.selected)
            return signature;

        const UiRecordingTrackInputSelection& primary = armedTrackInputs_.front();
        const engine::Track* const track = findTrack (primary.trackId);
        if (track == nullptr)
            return signature;

        signature.trackId = primary.trackId;
        signature.inputChannel = primary.inputChannel;
        signature.stereoPair = primary.stereoPair;
        signature.maxBlockSize = playbackMaxBlockSize_;
        signature.sampleRateHz = recordingDevice_.sampleRate.hz;
        signature.strip = track->strip;
        return signature;
    }

    // CONTROL THREAD: (re)build the compensated monitor chain. Node construction, parameter
    // application and prepare() all happen here — the audio thread only ever processes a fully
    // prepared chain. Published under the SAME audio-suspend seam a playback swap uses.
    void rebuildMonitorChain()
    {
        MonitorChainSignature signature = currentMonitorChainSignature();
        if (monitorChainBuilt_ && signature == monitorChainSignature_)
            return;

        monitorChainSignature_ = signature;
        monitorChainBuilt_ = true;

        std::unique_ptr<MonitorChain> next;
        if (signature.policy == UiRecordingMonitoringPolicy::LatencyCompensated
            && signature.trackId.isValid()
            && signature.sampleRateHz > 0.0
            && signature.maxBlockSize > 0)
        {
            next = buildMonitorChain (signature);
        }

        // G0.3: one atomic publish of the complete new chain; the old one is retired for the
        // janitor rather than destroyed under a running callback.
        std::unique_ptr<MonitorChain> retired = std::move (monitorChain_);
        monitorChain_ = std::move (next);
        audioMonitorChain_.store (monitorChain_.get(), std::memory_order_release);
        if (retired != nullptr)
            retiredMonitorChains_.push_back ({ std::move (retired),
                                               deviceBlocksStarted_.load (std::memory_order_acquire) });
        reclaimRetiredAudioObjects();
    }

    [[nodiscard]] std::unique_ptr<MonitorChain> buildMonitorChain (const MonitorChainSignature& signature)
    {
        auto chain = std::make_unique<MonitorChain>();
        chain->baseChannel = static_cast<int> (signature.inputChannel);
        chain->pickWidth = signature.stereoPair ? 2 : 1;
        chain->maxBlockSize = signature.maxBlockSize;
        chain->sampleRateHz = signature.sampleRateHz;

        // The strip's own order (MixerGraphProjection): with inserts it is Pan -> FX... -> Fader;
        // without them it is Fader -> Pan. A mono pick widens equal-power, a stereo pair balances
        // — the same ADR-0042 law the Track's own source width picks.
        const engine::PanNode::Mode panMode = chain->pickWidth == 2
            ? engine::PanNode::Mode::Balance
            : engine::PanNode::Mode::Widen;
        engine::NodeId nodeId = 1u;
        if (! signature.strip.fxChain.empty())
        {
            auto pan = std::make_unique<engine::PanNode> (nodeId++, panMode);
            pan->setPan (signature.strip.pan);
            chain->nodes.push_back (std::move (pan));

            for (const engine::FxInsert& insert : signature.strip.fxChain)
            {
                std::unique_ptr<engine::Node> fx =
                    engine::detail::makeProjectFxInsertNode (insert, nodeId++);
                if (fx == nullptr)
                    return nullptr;
                chain->nodes.push_back (std::move (fx));
            }

            auto fader = std::make_unique<engine::FaderNode> (nodeId++, kMonitorChainChannels);
            fader->setTargetGain (signature.strip.linearGain);
            chain->nodes.push_back (std::move (fader));
        }
        else
        {
            auto fader = std::make_unique<engine::FaderNode> (nodeId++, chain->pickWidth);
            fader->setTargetGain (signature.strip.linearGain);
            chain->nodes.push_back (std::move (fader));

            auto pan = std::make_unique<engine::PanNode> (nodeId++, panMode);
            pan->setPan (signature.strip.pan);
            chain->nodes.push_back (std::move (pan));
        }

        chain->latencySamples = 0;
        for (const std::unique_ptr<engine::Node>& node : chain->nodes)
        {
            // Gains and pans are snapped by prepare(), so the monitor path never opens with a
            // 5 ms ramp up from the previous chain's value.
            node->prepare (chain->sampleRateHz, chain->maxBlockSize);
            chain->latencySamples += node->properties().latencySamples;
        }

        for (int channel = 0; channel < kMonitorChainChannels; ++channel)
        {
            chain->channelBuffers[static_cast<std::size_t> (channel)]
                .assign (static_cast<std::size_t> (chain->maxBlockSize), 0.0f);
            chain->channelPointers[static_cast<std::size_t> (channel)] =
                chain->channelBuffers[static_cast<std::size_t> (channel)].data();
        }
        return chain;
    }

    static void applyDeterministicTestDeviceProfile (UiRecordingDeviceSelection& device) noexcept
    {
        device.stableDeviceId = 1u;
        device.sampleRate = engine::SampleRate { 48000.0 };
        device.inputChannels = 2u;
        device.maxBlockSize = 128u;
        device.latencyCalibrated = true;
        device.inputLatencyFrames = 40;
        device.outputLatencyFrames = 60;
    }

    [[nodiscard]] static engine::RecordingMonitoringPolicy engineMonitoringPolicyForUi (
        UiRecordingMonitoringPolicy policy) noexcept
    {
        switch (policy)
        {
            case UiRecordingMonitoringPolicy::DirectInput:
                return engine::RecordingMonitoringPolicy::DirectInput;
            case UiRecordingMonitoringPolicy::LatencyCompensated:
                return engine::RecordingMonitoringPolicy::LatencyCompensated;
            case UiRecordingMonitoringPolicy::Off:
            case UiRecordingMonitoringPolicy::Unselected:
                return engine::RecordingMonitoringPolicy::Off;
        }

        return engine::RecordingMonitoringPolicy::Off;
    }

    void syncRecordingContext() noexcept
    {
        context_.recordingDeviceSelected = recordingDevice_.selected;
        context_.recordingDeviceGeneration = recordingDevice_.generation;
        context_.selectedRecordingDeviceId = recordingDevice_.stableDeviceId;
        context_.recordingTrackAvailable = context_.projectLoaded && ! project_.tracks.empty();

        // M11: every armed entry is re-validated against the CURRENT project and device; an
        // entry whose Track vanished or whose pick fell out of range is dropped from the set
        // (never silently retargeted, and never left pointing at a dead Track).
        if (! context_.recordingTrackAvailable || ! recordingDevice_.selected)
        {
            clearRecordingTrackInput();
            return;
        }

        std::vector<UiRecordingTrackInputSelection> valid;
        for (const UiRecordingTrackInputSelection& armed : armedTrackInputs_)
        {
            const std::uint32_t armedPickWidth = armed.stereoPair ? 2u : 1u;
            const engine::Track* track = findTrack (armed.trackId);
            if (! armed.armed
                || track == nullptr
                || armed.inputChannel + armedPickWidth > recordingDevice_.inputChannels
                || valid.size() >= kMaxArmedRecordingTracks)
                continue;

            UiRecordingTrackInputSelection entry = armed;
            // Track rows move (reorder/remove): the index follows the Track's identity.
            for (std::size_t index = 0; index < project_.tracks.size(); ++index)
                if (project_.tracks[index].id == armed.trackId)
                    entry.trackIndex = index;
            valid.push_back (entry);
        }

        armedTrackInputs_ = std::move (valid);
        if (armedTrackInputs_.empty())
        {
            clearRecordingTrackInput();
            return;
        }

        const UiRecordingTrackInputSelection& primary = armedTrackInputs_.front();
        context_.recordingTrackArmed = true;
        context_.recordingInputSelected = true;
        context_.selectedRecordingTrackIndex = static_cast<int> (primary.trackIndex);
        context_.selectedRecordingInputChannel = static_cast<int> (primary.inputChannel);
        context_.selectedRecordingInputStereoPair = primary.stereoPair;
        // E30: publish each armed pick for the audio thread's live input meters. The picks are
        // written BEFORE the count, so the audio thread never reads a stale slot.
        for (std::size_t index = 0; index < armedTrackInputs_.size(); ++index)
            armedPicksPacked_[index].store (
                (static_cast<std::uint32_t> (armedTrackInputs_[index].inputChannel) + 1u)
                    | (armedTrackInputs_[index].stereoPair ? 0x10000u : 0u),
                std::memory_order_release);
        for (std::size_t index = armedTrackInputs_.size(); index < kMaxArmedRecordingTracks; ++index)
            armedPicksPacked_[index].store (0u, std::memory_order_release);
        // ADR-0067 §5: un-armed slots run no blocks, so no second writer stamps 0 on their peak
        // sources — silence falls out of "no block ran" (and the UI tick's cache ignores them).
        armedPickCount_.store (armedTrackInputs_.size(), std::memory_order_release);
        // E31: DirectInput is the ONLY policy that routes the RAW input to the output.
        monitorDirectInput_.store (
            context_.selectedRecordingMonitoringPolicy == UiRecordingMonitoringPolicy::DirectInput,
            std::memory_order_release);
        // M13: LatencyCompensated routes it through the armed Track's strip instead.
        rebuildMonitorChain();
    }

    // G0.8: the dock's first-Track verbs need their target to exist; the registry names why not.
    void syncFirstTrackSlotContext() noexcept
    {
        const bool hasTrack = context_.projectLoaded && ! project_.tracks.empty();
        context_.firstTrackSendAvailable = hasTrack && ! project_.tracks.front().sends.empty();
        context_.firstTrackFxSlotAvailable = hasTrack && ! project_.tracks.front().strip.fxChain.empty();
    }

    void syncRecordingCompContext() noexcept
    {
        syncFirstTrackSlotContext();
        context_.recordingCompTakesAvailable = project_.recordingTakes.size() >= 2u;
        context_.recordingCompSelected = ! project_.recordingCompSegments.empty();
        context_.recordingCompSegmentCount = static_cast<int> (project_.recordingCompSegments.size());

        recordingCompSelection_ = {};
        recordingCompSelection_.selected = context_.recordingCompSelected;
        recordingCompSelection_.segmentCount = project_.recordingCompSegments.size();

        if (project_.recordingCompSegments.size() >= 2u)
        {
            const engine::ProjectRecordingCompSegment& first = project_.recordingCompSegments[0];
            const engine::ProjectRecordingCompSegment& second = project_.recordingCompSegments[1];
            recordingCompSelection_.firstTakeId = first.takeId;
            recordingCompSelection_.secondTakeId = second.takeId;
            recordingCompSelection_.firstTimelineStart = first.timelineStart;
            recordingCompSelection_.firstTimelineLength = first.timelineLength;
            recordingCompSelection_.secondTimelineStart = second.timelineStart;
            recordingCompSelection_.secondTimelineLength = second.timelineLength;

            const engine::Tick firstEnd = first.timelineStart + first.timelineLength;
            if (second.timelineStart > firstEnd)
            {
                recordingCompSelection_.gapStart = firstEnd;
                recordingCompSelection_.gapLength = second.timelineStart - firstEnd;
            }
        }
    }

    // ADR-0068 §3 / §4: a bundle's autosave is retired when its work is in a bundle (a Save, a Save As) or was named
    // abandoned (Don't Save). Never while a recovery question is up: that autosave holds work the bundle lacks, and
    // only Restore or Discard decides it. A failure fails nothing (the Save stands): it is reported, and the stamp
    // rule (§5) retires the snapshot at the next open.
    // True when the autosave was retired. Never while a question is pending or held (§5: nothing but an answer retires
    // it); a failure reports and raises the sticky flag (§3) - the Save itself still stands.
    bool retireAutosaveOf (const std::filesystem::path& bundle)
    {
        if (context_.autosaveRecoveryPending || autosaveHeldUnreadable_ || bundle.empty())
            return false;
        if (const persistence::AutosaveResult result = persistence::discardAutosaveSnapshot (bundle); ! result.ok())
        {
            reportStatus ("Autosave cleanup failed: " + result.message, true);
            autosaveNotDurable_ = true;
            return false;
        }
        return true;
    }

    void clearAutosaveRecoveryPrompt() noexcept
    {
        autosaveRecovery_ = {};
        autosaveRecoveryProject_ = {};
        context_.autosaveRecoveryPending = false;
    }

    void setAutosaveRecoveryPrompt (const engine::Project& autosaved, std::int64_t snapshotStamp)
    {
        autosaveRecovery_ = {
            true,
            bundlePath_,
            autosaved.tracks.size(),
            autosaved.assets.size(),
            autosaved.clips.size(),
            autosaved.recordingTakes.size(),
            autosaved.midiClips.size(),
            autosaved.recordingCompSegments.size(),
            snapshotStamp
        };
        autosaveRecoveryProject_ = autosaved;   // ADR-0069 §3: a refused Restore names its asset from it
        context_.autosaveRecoveryPending = true;
        ++context_.autosaveRecoveryPromptCount;
    }

    // ADR-0068 §5: an open asks about an autosave only when it holds something the bundle lacks (its write stamp is past
    // the bundle's: lost writes), or when its question was raised and never answered (the marker names it, whatever the
    // order of the stamps). Any other valid autosave is retired silently. A marker naming no autosave is cleared, so a
    // later autosave that happens to reach the same stamp is never mistaken for an unanswered one.
    void detectAutosaveRecoveryPrompt()
    {
        clearAutosaveRecoveryPrompt();
        autosaveHeldUnreadable_ = false;
        if (bundlePath_.empty() || ! bundleDb_.isOpen())
            return;

        std::optional<std::int64_t> unresolved;
        const bool markerRead = bundleDb_.unresolvedSnapshotStamp (unresolved).ok();

        engine::Project autosaved;
        std::int64_t snapshotStamp = 0;
        const persistence::AutosaveResult result = persistence::readAutosaveSnapshot (bundlePath_, autosaved, &snapshotStamp);
        if (! result.ok())
        {
            // Only an absent autosave clears the marker. One that fails to read keeps it: the failure may pass (a file
            // held open elsewhere), and a cleared marker would let the next open retire that autosave silently once the
            // bundle's stamp passed it. A marker still set when a new autosave is written is stale (writes wait while a
            // question is up), so the autosave write clears it (ADR-0068 cp1).
            if (result.status == persistence::AutosaveStatus::NoAutosave && unresolved)
                (void) bundleDb_.setUnresolvedSnapshotStamp (std::nullopt);
            // ADR-0068 §5 with writes on: a snapshot whose question was raised (or whose marker cannot be read) and that
            // cannot be read now is still the user's unanswered lost work - no write and no retirement replaces it this
            // session; a later open that can read it asks again.
            if (result.status != persistence::AutosaveStatus::NoAutosave && (unresolved || ! markerRead))
            {
                autosaveHeldUnreadable_ = true;
                reportStatus ("An earlier autosave could not be read (" + (result.message.empty() ? result.bundle.message : result.message)
                                  + ") - autosave waits until a later open can read it",
                              true);
            }
            return;   // an unreadable snapshot: no question, and nothing retired
        }

        std::int64_t bundleStamp = 0;
        const bool comparable = markerRead && bundleDb_.projectWriteStamp (bundleStamp).ok();
        const bool unanswered = unresolved && *unresolved == snapshotStamp;
        if (comparable && ! unanswered && snapshotStamp <= bundleStamp)
        {
            if (unresolved)
                (void) bundleDb_.setUnresolvedSnapshotStamp (std::nullopt);
            (void) persistence::discardAutosaveSnapshot (bundlePath_);   // the bundle holds all it holds
            return;
        }
        // Stamps that cannot be read ask rather than delete.
        if (! unanswered)
            (void) bundleDb_.setUnresolvedSnapshotStamp (snapshotStamp);
        setAutosaveRecoveryPrompt (autosaved, snapshotStamp);
    }

    [[nodiscard]] UiActionDispatchResult restorePendingAutosaveSnapshot()
    {
        const UiActionId id = UiActionId::AutosaveRecoveryRestore;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (! bundleDb_.isOpen() || bundlePath_.empty())
            return { id, { false, "no Project bundle is open" }, false };

        const std::filesystem::path bundlePath = bundlePath_;
        const int previousCommandCount = context_.commandDispatchCount;
        const int previousPromptCount = context_.autosaveRecoveryPromptCount;
        const int previousRestoreCount = context_.autosaveRecoveryRestoreCount;
        const int previousDiscardCount = context_.autosaveRecoveryDiscardCount;

        engine::Project restored;
        const persistence::AutosaveResult restoredResult = persistence::restoreAutosaveSnapshot (bundleDb_, restored);
        if (! restoredResult.ok())
        {
            // ADR-0069 §3 / ADR-0035: the project is unchanged and the question stays; the status line says why, naming
            // the asset as the missing-audio question does (ADR-0062: its first clip's name, else "Asset <hex>").
            const std::string why = restoredResult.message.empty() ? restoredResult.bundle.message : restoredResult.message;
            std::string text = "Autosave not restored: ";
            if (restoredResult.asset)
            {
                using Problem = persistence::AutosaveAssetProblem;
                text += describeMissingAsset (autosaveRecoveryProject_, *restoredResult.asset,
                                              restoredResult.assetProblem == Problem::Damaged).name;
                text += restoredResult.assetProblem == Problem::Damaged   ? " is damaged in the autosave"
                      : restoredResult.assetProblem == Problem::NotPutBack ? " could not be put back into the project"
                                                                           : " is missing from the autosave";
                text += " (" + why + ")";
            }
            else
                text += why;
            reportStatus (text, true);
            return { id, { false, "autosave restore refused" }, false };   // the detail is on the status line
        }

        const persistence::AutosaveResult discardedResult = persistence::discardAutosaveSnapshot (bundlePath);
        if (! discardedResult.ok())
            return { id, { false, "autosave cleanup failed" }, false };

        persistence::ProjectBundleDb opened = std::move (bundleDb_);
        attachProjectBundle (std::move (opened), bundlePath, std::move (restored));
        context_.commandDispatchCount = previousCommandCount + 1;
        context_.autosaveRecoveryPromptCount = previousPromptCount;
        context_.autosaveRecoveryRestoreCount = previousRestoreCount + 1;
        context_.autosaveRecoveryDiscardCount = previousDiscardCount;
        clearAutosaveRecoveryPrompt();
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult discardPendingAutosaveSnapshot()
    {
        const UiActionId id = UiActionId::AutosaveRecoveryDiscard;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        if (bundlePath_.empty() || ! bundleDb_.isOpen())
            return { id, { false, "no Project bundle is open" }, false };

        // ADR-0068 §5: the marker clears before the snapshot goes - a failure between leaves the snapshot to the stamp
        // comparison, never a marker naming nothing.
        if (! bundleDb_.setUnresolvedSnapshotStamp (std::nullopt).ok())
            return { id, { false, "autosave discard failed" }, false };
        const persistence::AutosaveResult result = persistence::discardAutosaveSnapshot (bundlePath_);
        if (! result.ok())
            return { id, { false, "autosave discard failed" }, false };

        clearAutosaveRecoveryPrompt();
        ++context_.commandDispatchCount;
        ++context_.autosaveRecoveryDiscardCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult refreshAudioDevices()
    {
        const UiActionId id = UiActionId::DeviceRefreshAudio;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        ++recordingDevice_.generation;
        if (recordingDevice_.selected)
        {
            applyDeterministicTestDeviceProfile (recordingDevice_);
        }

        ++context_.commandDispatchCount;
        ++context_.deviceRefreshCount;
        syncRecordingContext();
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult selectTestAudioDevice()
    {
        const UiActionId id = UiActionId::DeviceSelectTestAudio;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        recordingDevice_.selected = true;
        if (recordingDevice_.generation == 0u)
            recordingDevice_.generation = 1u;
        applyDeterministicTestDeviceProfile (recordingDevice_);

        ++context_.commandDispatchCount;
        ++context_.deviceSelectCount;
        syncRecordingContext();
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult toggleDefaultTrackRecordingArm()
    {
        syncRecordingContext();

        const UiActionId id = UiActionId::RecordingArmTrack;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        // The default-track arm stays a whole-set toggle: it arms the first Track when NOTHING
        // is armed, and clears the entire arm set otherwise.
        if (armedTrackInputs_.empty())
        {
            if (project_.tracks.empty() || ! recordingDevice_.selected || recordingDevice_.inputChannels == 0u)
                return { id, { false, "no armed recording Track/input" }, false };

            UiRecordingTrackInputSelection armed;
            armed.armed = true;
            armed.trackId = project_.tracks.front().id;
            armed.trackIndex = 0;
            // E29: arm adopts the picked input, clamped back in range if the device changed.
            const std::uint16_t pickWidth = pickedInputStereoPair_ ? 2u : 1u;
            if (static_cast<std::uint32_t> (pickedInputChannel_) + pickWidth
                <= recordingDevice_.inputChannels)
            {
                armed.inputChannel = pickedInputChannel_;
                armed.stereoPair = pickedInputStereoPair_;
            }
            armedTrackInputs_.push_back (armed);
        }
        else
        {
            clearRecordingTrackInput();
        }

        ++context_.commandDispatchCount;
        ++context_.recordingArmCount;
        syncRecordingContext();
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult selectInputMonitoringPolicy()
    {
        syncRecordingContext();

        const UiActionId id = UiActionId::RecordingSetMonitoringPolicy;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        context_.selectedRecordingMonitoringPolicy =
            nextRecordingMonitoringPolicy (context_.selectedRecordingMonitoringPolicy);
        context_.recordingMonitoringSelected =
            context_.selectedRecordingMonitoringPolicy != UiRecordingMonitoringPolicy::Unselected;
        ++context_.commandDispatchCount;
        ++context_.recordingMonitoringCount;
        syncRecordingContext();
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult assembleBasicRecordingCompSelection()
    {
        syncProjectEditContext();

        const UiActionId id = UiActionId::RecordingAssembleComp;
        const UiActionState state = registry_.stateFor (id, context_);
        if (! state.enabled)
            return { id, state, false };

        const engine::RecordingTake* firstTake = nullptr;
        const engine::RecordingTake* secondTake = nullptr;
        for (const engine::RecordingTake& take : project_.recordingTakes)
        {
            if (primaryArmedInput().armed && take.trackId != primaryArmedInput().trackId)
                continue;

            if (firstTake == nullptr)
                firstTake = &take;
            else
            {
                secondTake = &take;
                break;
            }
        }

        if (firstTake == nullptr || secondTake == nullptr)
        {
            firstTake = nullptr;
            secondTake = nullptr;
            for (const engine::RecordingTake& take : project_.recordingTakes)
            {
                if (firstTake == nullptr)
                    firstTake = &take;
                else
                {
                    secondTake = &take;
                    break;
                }
            }
        }

        if (firstTake == nullptr || secondTake == nullptr)
            return { id, { false, "not enough recording Takes" }, false };

        const std::uint64_t shortestTakeFrames = std::min (firstTake->frameCount, secondTake->frameCount);
        if (shortestTakeFrames < 4u || shortestTakeFrames > static_cast<std::uint64_t> (std::numeric_limits<engine::Tick>::max()))
            return { id, { false, "recording Takes are too short" }, false };

        const auto segmentLength = static_cast<engine::Tick> (std::min<std::uint64_t> (96u, shortestTakeFrames / 2u));
        const auto gapLength = static_cast<engine::Tick> (std::max<std::uint64_t> (1u, std::min<std::uint64_t> (64u, shortestTakeFrames / 4u)));
        if (segmentLength <= 0 || gapLength <= 0 || segmentLength > std::numeric_limits<engine::Tick>::max() - gapLength)
            return { id, { false, "recording Comp window is invalid" }, false };

        engine::Project nextProject = project_;
        const engine::EntityId firstSegmentId = allocateSessionEntityId (0xE1u, nextProject);
        const engine::EntityId secondSegmentId = allocateSessionEntityId (0xE2u, nextProject);
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (
            nextProject,
            engine::ProjectEditCommand::setRecordingCompSelection (
                firstSegmentId,
                firstTake->id,
                0,
                segmentLength,
                0,
                secondSegmentId,
                secondTake->id,
                segmentLength + gapLength,
                segmentLength,
                0));

        if (! applied.applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "recording Comp selection did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.recordingCompCommandCount;
        syncRecordingCompContext();
        return { id, state, true };
    }

    [[nodiscard]] engine::MixerStripState* selectedMixerStrip (engine::Project& project) const noexcept
    {
        if (! context_.mixerTargetSelected)
            return nullptr;

        if (selectedMixerTarget_.kind == MixerTargetKind::Master)   // R11
            return &project.masterStrip;

        if (selectedMixerTarget_.kind == MixerTargetKind::Track)
        {
            if (selectedMixerTarget_.index >= project.tracks.size())
                return nullptr;

            return &project.tracks[selectedMixerTarget_.index].strip;
        }

        if (selectedMixerTarget_.index >= project.buses.size())
            return nullptr;

        return &project.buses[selectedMixerTarget_.index].strip;
    }

    // E16/E21: every scalar strip edit rides an UNDOABLE verb — SetBusMixScalars for a selected
    // bus, SetTrackMixScalars for a selected track. Ctrl+Z reverts THIS edit, never an earlier
    // unrelated one.
    template <typename Fn>
    [[nodiscard]] UiActionDispatchResult editSelectedScalarStrip (UiActionId id,
                                                                  UiActionState state,
                                                                  Fn&& fn)
    {
        if (! context_.mixerTargetSelected)
            return { id, { false, "selected mixer target missing" }, false };

        // R11: master is an FX-only target — it has no pan/mute/solo, and its gain is the
        // dedicated E19 master-fader verb. Scalar edits refuse honestly.
        if (selectedMixerTarget_.kind == MixerTargetKind::Master)
            return { id, { false, "the master strip has no scalar strip controls" }, false };

        engine::ProjectEditCommand command;
        engine::EntityId ownerId;
        engine::MixerStripState edited;
        const bool ownerIsBus = selectedMixerTarget_.kind == MixerTargetKind::Bus;
        if (ownerIsBus)
        {
            if (selectedMixerTarget_.index >= project_.buses.size())
                return { id, { false, "selected mixer target missing" }, false };

            const engine::Bus& bus = project_.buses[selectedMixerTarget_.index];
            ownerId = bus.id;
            edited = bus.strip;
            fn (edited);
            command = engine::ProjectEditCommand::setBusMixScalars (
                bus.id, edited.linearGain, edited.pan,
                edited.muted, edited.soloed, edited.soloSafe);
        }
        else
        {
            if (selectedMixerTarget_.index >= project_.tracks.size())
                return { id, { false, "selected mixer target missing" }, false };

            const engine::Track& track = project_.tracks[selectedMixerTarget_.index];
            ownerId = track.id;
            edited = track.strip;
            fn (edited);
            command = engine::ProjectEditCommand::setTrackMixScalars (
                track.id, edited.linearGain, edited.pan,
                edited.muted, edited.soloed, edited.soloSafe);
        }

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject, command).applied())
            return { id, { false, "invalid mixer strip" }, false };

        // R12: scalar strip values ride the live lane; automation-owned strips fall back.
        if (! adoptStripScalarEdit (ownerId, ownerIsBus, edited,
                                    std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "mixer edit did not persist" }, false };

        context_.mixerTargetSelected = true;
        showMixerTab();
        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // The strip edit addressed by Track id and panel-preserving: neither the active panel nor
    // the mixer target selection changes (B28).
    template <typename Fn>
    [[nodiscard]] UiActionDispatchResult editTrackStripPanelPreserving (UiActionId id,
                                                                        engine::EntityId trackId,
                                                                        Fn&& fn)
    {
        // G4.5: the strip is NAMED by id (a painted cell's click), so no selection gate applies — only a
        // loaded project. (The bus twin once used the selected-target verb's gate and refused a bus cell's
        // click whenever no strip was selected.)
        const UiActionState state { context_.projectLoaded, context_.projectLoaded ? "" : "no project loaded" };
        if (! state.enabled)
            return { id, state, false };

        const engine::Track* sourceTrack = nullptr;
        for (const engine::Track& track : project_.tracks)
            if (track.id == trackId)
                sourceTrack = &track;
        if (sourceTrack == nullptr)
            return { id, { false, "selected track missing" }, false };

        // E21: the edit rides the UNDOABLE SetTrackMixScalars verb — Ctrl+Z after a rail edit
        // reverts THIS edit, never some earlier one. Panel and mixer target stay untouched.
        engine::MixerStripState edited = sourceTrack->strip;
        fn (edited);

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::setTrackMixScalars (
                                  trackId, edited.linearGain, edited.pan,
                                  edited.muted, edited.soloed, edited.soloSafe)).applied())
            return { id, { false, "invalid strip edit" }, false };

        // R12: rail strip edits ride the same live scalar lane as the mixer's.
        if (! adoptStripScalarEdit (trackId, false, edited,
                                    std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "strip edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    // N1: the Bus twin of editTrackStripPanelPreserving — same undoable verb shape, same
    // selection- and panel-preserving law, targeted by Bus id.
    template <typename Fn>
    [[nodiscard]] UiActionDispatchResult editBusStripPanelPreserving (UiActionId id,
                                                                      engine::EntityId busId,
                                                                      Fn&& fn)
    {
        const UiActionState state { context_.projectLoaded, context_.projectLoaded ? "" : "no project loaded" };   // G4.5: named by id
        if (! state.enabled)
            return { id, state, false };

        const engine::Bus* sourceBus = nullptr;
        for (const engine::Bus& bus : project_.buses)
            if (bus.id == busId)
                sourceBus = &bus;
        if (sourceBus == nullptr)
            return { id, { false, "selected bus missing" }, false };

        engine::MixerStripState edited = sourceBus->strip;
        fn (edited);

        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.apply (nextProject,
                              engine::ProjectEditCommand::setBusMixScalars (
                                  busId, edited.linearGain, edited.pan,
                                  edited.muted, edited.soloed, edited.soloSafe)).applied())
            return { id, { false, "invalid strip edit" }, false };

        // R12: bus rail edits ride the same live scalar lane as the mixer's.
        if (! adoptStripScalarEdit (busId, true, edited,
                                    std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "strip edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    [[nodiscard]] static std::optional<std::uint64_t> sourceLengthForSplit (
        const engine::Clip& clip,
        engine::Tick leftTimelineLength) noexcept
    {
        if (clip.timelineLength <= 0
            || leftTimelineLength <= 0
            || leftTimelineLength >= clip.timelineLength
            || clip.srcLen <= 1u)
        {
            return std::nullopt;
        }

        const long double scaled =
            (static_cast<long double> (leftTimelineLength) * static_cast<long double> (clip.srcLen))
            / static_cast<long double> (clip.timelineLength);
        if (scaled <= 0.0L || scaled >= static_cast<long double> (clip.srcLen))
            return std::nullopt;

        const auto sourceLength = static_cast<std::uint64_t> (scaled + 0.5L);
        if (sourceLength == 0u || sourceLength >= clip.srcLen)
            return std::nullopt;

        return sourceLength;
    }

    [[nodiscard]] static std::optional<std::uint64_t> sourceLengthForShortenedRightEdge (
        const engine::Clip& clip,
        engine::Tick nextTimelineLength) noexcept
    {
        return sourceLengthForSplit (clip, nextTimelineLength);
    }

    void syncProjectEditContext() noexcept
    {
        if (pendingAudioImport_ && ! audioImportDependenciesMatch (*pendingAudioImport_))
            retireAudioImport (UiAudioImportDisposition::Stale, audioImportDependencyRefusal (*pendingAudioImport_));
        // Every successful edit adoption passes here, before another undo/redo can restore the
        // old geometry. Invalidating now prevents a move-and-undo from reviving stale intent.
        if (pendingStretch_ && ! stretchDependenciesMatch (*pendingStretch_))
        {
            invalidateStretchPreparation();
            reportStatus ("Stretch refused: target or source changed", true);
        }
        static_assert (engine::Project::kLocatePointCount == kTransportLocatePointCount);
        context_.projectLoaded = project_.hasValidAssetClipIndirection();
        context_.pianoRollScaleRoot = project_.scale.isValid() ? project_.scale.rootKey : 0;   // G3.8
        context_.pianoRollScaleChoice = project_.scale.isValid() ? project_.scale.scale : 0;
        context_.canUndo = undo_.canUndo();
        context_.canRedo = undo_.canRedo();
        context_.automationFollowsClips = project_.automationFollowsClips;   // G4.6 / ADR-0052
        context_.anySoloActive =   // G4.5: the header's SOLO lights, Clear All Solos enables
            std::any_of (project_.tracks.begin(), project_.tracks.end(), [] (const engine::Track& t) { return t.strip.soloed; })
            || std::any_of (project_.buses.begin(), project_.buses.end(), [] (const engine::Bus& b) { return b.strip.soloed; });
        for (std::size_t index = 0; index < project_.locatePoints.size(); ++index)
            context_.locatePoints[index] = project_.locatePoints[index];
        std::erase_if (selectedTimelineClipIds_, [this] (engine::EntityId clipId) {
            return ! timelineEntityExists (clipId);
        });
        if (selectedTimelineClipIds_.empty())
            selectedTimelineClipId_ = {};
        else if (! isTimelineClipSelected (selectedTimelineClipId_))
            selectedTimelineClipId_ = selectedTimelineClipIds_.back();
        context_.timelineClipSelected = ! selectedTimelineClipIds_.empty();
        {
            const engine::Clip* const selectedClip = context_.projectLoaded ? findClip (selectedTimelineClipId_) : nullptr;   // G2.12
            const engine::MidiClip* const selectedMidi = context_.projectLoaded && selectedClip == nullptr ? findMidiClip (selectedTimelineClipId_) : nullptr;   // G3.5
            context_.timelineClipMuted = (selectedClip != nullptr && selectedClip->muted) || (selectedMidi != nullptr && selectedMidi->muted);
            context_.timelineClipReversed = selectedClip != nullptr && selectedClip->reversed;   // G2.13
        }
        {
            const engine::TempoChange* const change = tempoChangeInForceAtPlayhead();   // G2.15
            context_.tempoChangeAtPlayheadRamps = change != nullptr && change->curveToNext == engine::TempoCurve::LinearRamp;
        }

        const engine::MidiClip* const midiClip = context_.projectLoaded ? findMidiClip (selectedMidiClipId_) : nullptr;
        if (midiClip == nullptr)
            selectedMidiNoteId_ = {};

        // Multi-note selection (B34) follows the same pruning law as timeline clips: dead notes
        // fall out, and losing the primary drops the whole selection.
        std::erase_if (selectedMidiNoteIds_, [midiClip] (engine::EntityId noteId) {
            return midiClip == nullptr || findNote (*midiClip, noteId) == nullptr;
        });
        if (! selectedMidiNoteId_.isValid()
            || midiClip == nullptr
            || findNote (*midiClip, selectedMidiNoteId_) == nullptr)
            selectedMidiNoteIds_.clear();

        context_.midiClipSelected = midiClip != nullptr;
        context_.midiNoteSelected = midiClip != nullptr
            && selectedMidiNoteId_.isValid()
            && findNote (*midiClip, selectedMidiNoteId_) != nullptr;
        syncRecordingContext();
        syncRecordingCompContext();
        refreshSnapGrid();
    }

    [[nodiscard]] UiActionDispatchResult editSelectedMidiNote (UiActionId id,
                                                               UiActionState state,
                                                               const engine::ProjectEditCommand& command)
    {
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectEditApplyResult applied = nextUndo.apply (nextProject, command);

        if (! applied.applied())
            return { id, state, false };

        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "piano roll edit did not persist" }, false };

        showPianoRollTab();
        ++context_.commandDispatchCount;
        ++context_.midiEditCount;
        return { id, state, true };
    }

    // ---------------------------------------------------------------------------------------
    // G0.5: the live placement lane (ADR-0046 §6, plan §5.3 lane 2). An edit that changes ONLY
    // audio Clip placement (move / trim / split / join / delete / add-from-existing-asset / gain /
    // fades, and their undo/redo) publishes each changed Track's ClipSchedule to the RUNNING
    // engine through the ordered command queue instead of rebuilding it. Everything else — tracks,
    // buses, inserts, sends, routing, automation, MIDI, tempo/meter, assets, a Track whose strip
    // width (mono/stereo) changes — keeps the full rebuild. The transport is never touched.

    [[nodiscard]] static bool sameNotes (const std::vector<engine::Note>& a, const std::vector<engine::Note>& b) noexcept
    {
        if (a.size() != b.size())
            return false;
        for (std::size_t i = 0; i < a.size(); ++i)
        {
            const engine::Note& x = a[i];
            const engine::Note& y = b[i];
            if (! (x.id == y.id) || x.startTick != y.startTick || x.lengthTicks != y.lengthTicks
                || x.key != y.key || x.pitchNote != y.pitchNote || x.normalizedVelocity != y.normalizedVelocity
                || x.portIndex != y.portIndex || x.channel != y.channel)
                return false;
        }
        return true;
    }

    [[nodiscard]] static bool sameMidiClips (const std::vector<engine::MidiClip>& a,
                                             const std::vector<engine::MidiClip>& b) noexcept
    {
        if (a.size() != b.size())
            return false;
        for (std::size_t i = 0; i < a.size(); ++i)
        {
            const engine::MidiClip& x = a[i];
            const engine::MidiClip& y = b[i];
            if (! (x.id == y.id) || ! (x.trackId == y.trackId) || x.timelineStart != y.timelineStart
                || x.timelineLength != y.timelineLength || x.timeBase != y.timeBase || ! sameNotes (x.notes, y.notes)
                || ! (x.controlEvents == y.controlEvents)   // G3.3: a controller edit re-flattens the Clip
                || x.muted != y.muted || x.transposeSemitones != y.transposeSemitones   // G3.5: so does a setting
                || x.velocityOffset != y.velocityOffset || x.loopLengthTicks != y.loopLengthTicks)
                return false;
        }
        return true;
    }

    // ADR-0042: a Track's strip width derives from its Clips' assets; a move that changes it is topology.
    [[nodiscard]] static int trackStripWidth (const engine::Project& project, engine::EntityId trackId) noexcept
    {
        int width = 1;
        for (const engine::Clip& clip : project.clips)
        {
            if (! (clip.trackId == trackId))
                continue;
            const engine::Asset* const asset = project.findAsset (clip.assetId);
            if (asset != nullptr && asset->channels == 2u)
                width = 2;
        }
        return width;
    }

    [[nodiscard]] bool canAdoptPlacementEditLive (const engine::Project& next) const noexcept
    {
        const engine::Project& cur = project_;
        if (playback_ == nullptr || ! playback_->hasLiveGraph() || ! context_.projectLoaded)
            return false;
        if (cur.sampleRate.hz != next.sampleRate.hz
            || ! (cur.assets == next.assets)
            || ! (cur.tracks == next.tracks)
            || ! (cur.buses == next.buses)
            || ! (cur.tempoMap == next.tempoMap)
            || ! (cur.meterMap == next.meterMap)
            || ! (cur.automationLanes == next.automationLanes)
            || ! sameMidiClips (cur.midiClips, next.midiClips)
            || cur.recordingTakes.size() != next.recordingTakes.size()
            || cur.recordingCompSegments.size() != next.recordingCompSegments.size())
            return false;
        for (const engine::Track& track : next.tracks)
            if (trackStripWidth (cur, track.id) != trackStripWidth (next, track.id))
                return false;
        // Something placement-related must actually differ, else there is nothing to publish
        // (markers, locate points and names take the ordinary path untouched).
        return ! (cur.clips == next.clips);
    }

    [[nodiscard]] static bool trackClipsDiffer (const engine::Project& a, const engine::Project& b,
                                                engine::EntityId trackId) noexcept
    {
        std::size_t ia = 0;
        std::size_t ib = 0;
        for (;;)
        {
            while (ia < a.clips.size() && ! (a.clips[ia].trackId == trackId)) ++ia;
            while (ib < b.clips.size() && ! (b.clips[ib].trackId == trackId)) ++ib;
            const bool endA = ia >= a.clips.size();
            const bool endB = ib >= b.clips.size();
            if (endA || endB)
                return endA != endB;
            if (! (a.clips[ia] == b.clips[ib]))
                return true;
            ++ia;
            ++ib;
        }
    }

    [[nodiscard]] bool adoptPlacementEditLive (engine::Project nextProject, engine::ProjectUndoStack nextUndo)
    {
        // Build every changed Track's schedule FIRST (same law as a rebuild); any failure means
        // the ordinary rebuild path, before anything is adopted.
        std::vector<engine::DecodedAssetAudio> decodedViews = makeDecodedViews (decodedAssets_);
        const std::vector<engine::AssetOwnership> owners = makeDecodedOwners (decodedAssets_);
        std::optional<engine::Project> engineStorage;   // ADR-0055
        const engine::Project& engineProject = engineProjectFor (nextProject, engineStorage);
        const auto ready = readyListeningClips (nextProject);
        const std::vector<engine::StretchedOwnership> stretches = listeningClips_ ? readyFixedStretches (engineProject) : refreshStretchOwners (engineProject, owners);   // G2.9
        std::vector<std::pair<engine::NodeId, std::unique_ptr<const engine::ClipSchedule>>> schedules;
        for (const engine::Track& track : nextProject.tracks)
        {
            if (! trackClipsDiffer (project_, nextProject, track.id))
                continue;
            engine::OfflineRenderStatus status = engine::OfflineRenderStatus::Ok;
            std::unique_ptr<engine::ClipSchedule> schedule = engine::buildTrackClipSchedule (
                engineProject, track.id,
                std::span<const engine::DecodedAssetAudio> (decodedViews.data(), decodedViews.size()),
                status,
                std::span<const engine::AssetOwnership> (owners.data(), owners.size()),
                std::span<const engine::StretchedOwnership> (stretches.data(), stretches.size()), nullptr, ready.get());
            if (schedule == nullptr || status != engine::OfflineRenderStatus::Ok)
                return false;
            schedules.emplace_back (
                engine::projectMixerNodeIdForTrack (track.id, engine::ProjectMixerNodeRole::ClipSchedule),
                std::move (schedule));
        }

        if (bundleDb_.isOpen())
        {
            persistence::BundleResult written = bundleDb_.writeProjectSnapshot (nextProject);
            if (! written.ok())
                return false;
        }

        project_ = std::move (nextProject);
        undo_ = std::move (nextUndo);
        decodedAssetViews_ = std::move (decodedViews);
        ++editSerial_;
        syncProjectEditContext();

        bool delivered = true;
        for (auto& entry : schedules)
            delivered = playback_->postLiveClipSchedule (entry.first, std::move (entry.second)) && delivered;
        ++livePlacementEdits_;

        // A full (bounded) command queue is the one honest failure: the project is adopted, so
        // converge the audio by a real rebuild rather than playing a stale placement.
        if (! delivered)
            rebuildPlaybackForCurrentProject();
        return true;
    }

    // ADR-0079: an eligible note-only edit keeps the running instrument and FX. A null result
    // means the existing rebuild path is required; false means compilation/save failed unchanged.
    [[nodiscard]] std::optional<bool> adoptMidiNoteEditLive (engine::Project& next,
                                                           engine::ProjectUndoStack& nextUndo)
    {
        const engine::Project& cur = project_;
        if (playback_ == nullptr || ! playback_->hasLiveGraph() || ! context_.projectLoaded
            || cur.id != next.id || cur.sampleRate != next.sampleRate
            || cur.assets != next.assets || cur.tracks != next.tracks || cur.buses != next.buses
            || cur.clips != next.clips || cur.tempoMap != next.tempoMap || cur.meterMap != next.meterMap
            || cur.markers != next.markers || cur.locatePoints != next.locatePoints
            || cur.recordingTakes != next.recordingTakes || cur.recordingCompSegments != next.recordingCompSegments
            || cur.automationLanes != next.automationLanes || cur.masterLinearGain != next.masterLinearGain
            || cur.masterStrip != next.masterStrip || cur.automationMode != next.automationMode
            || cur.automationFollowsClips != next.automationFollowsClips || cur.punchRegion != next.punchRegion
            || cur.loopRegion != next.loopRegion || cur.scale != next.scale
            || cur.midiClips.size() != next.midiClips.size())
            return std::nullopt;

        std::optional<std::size_t> changed;
        for (std::size_t index = 0; index < cur.midiClips.size(); ++index)
        {
            if (cur.midiClips[index] == next.midiClips[index])
                continue;
            if (changed.has_value())
                return std::nullopt;
            engine::MidiClip sameMetadata = cur.midiClips[index];
            sameMetadata.notes = next.midiClips[index].notes;
            if (sameMetadata != next.midiClips[index])
                return std::nullopt;
            changed = index;
        }
        if (! changed.has_value())
            return std::nullopt;

        const engine::MidiClip& clip = next.midiClips[*changed];
        const auto currentBounds = engine::midiTrackBounds (cur, clip.trackId);
        const auto nextBounds = engine::midiTrackBounds (next, clip.trackId);
        auto bound = std::find_if (liveMidiNoteBounds_.begin(), liveMidiNoteBounds_.end(),
                                  [&] (const auto& item) { return item.first == clip.trackId; });
        const std::size_t prior = bound != liveMidiNoteBounds_.end() ? bound->second : 0;
        const std::size_t retained = std::max ({ prior, currentBounds.noteOns, nextBounds.noteOns });
        if (! currentBounds.fits (retained) || ! nextBounds.fits (retained))
            return std::nullopt;

        auto built = engine::buildMidiSchedule (
            clip, engine::TempoMapView { next.tempoMap.data(), next.tempoMap.size() }, next.sampleRate);
        if (! built.ok())
            return false;
        if (bundleDb_.isOpen() && ! bundleDb_.writeProjectSnapshot (next).ok())
            return false;

        // A NoteOn high-water mark includes commands not yet installed while stopped. Never
        // lower it from the latest Project alone; a queued predecessor can still be sounding.
        const engine::EntityId trackId = clip.trackId;
        const engine::NodeId sourceId = engine::projectMixerNodeIdForClip (
            clip.id, engine::ProjectMixerNodeRole::MidiSource);
        if (bound != liveMidiNoteBounds_.end())
            bound->second = retained;
        else
            liveMidiNoteBounds_.emplace_back (trackId, retained);
        project_ = std::move (next);
        undo_ = std::move (nextUndo);
        ++editSerial_;
        syncProjectEditContext();
        if (! playback_->postLiveMidiSchedule (sourceId, std::move (built.schedule))
            && ! rebuildPlaybackForCurrentProject())
            reportStatus ("Playback error: the saved MIDI edit could not be applied", true);
        return true;
    }

    [[nodiscard]] bool adoptEditedProject (engine::Project nextProject,
                                           engine::ProjectUndoStack nextUndo)
    {
        if (const auto adopted = adoptMidiNoteEditLive (nextProject, nextUndo); adopted.has_value())
            return *adopted;
        // G0.5: placement-only edits ride the live lane; a refused build falls through to the rebuild.
        if (canAdoptPlacementEditLive (nextProject))
        {
            engine::Project liveProject = nextProject;
            engine::ProjectUndoStack liveUndo = nextUndo;
            if (adoptPlacementEditLive (std::move (liveProject), std::move (liveUndo)))
                return true;
        }

        std::vector<engine::DecodedAssetAudio> decodedViews = makeDecodedViews (decodedAssets_);
        std::optional<engine::Project> engineStorage;   // ADR-0055: cross-rate windows in view frames
        engine::PlaybackEngine::Result built = engine::PlaybackEngine::create (
            engineProjectFor (nextProject, engineStorage),
            std::span<const engine::DecodedAssetAudio> (decodedViews.data(), decodedViews.size()),
            playbackBuildOptions (&nextProject));

        std::unique_ptr<engine::PlaybackEngine> nextEngine;
        if (built.ok())
        {
            nextEngine = std::move (built.engine);
        }
        else if (built.status == engine::OfflineRenderStatus::EmptyTimeline)
        {
            // ADR-0041: an edit that empties the timeline (deleting the last Clip) still leaves the
            // Project with a real transport rendering exact silence.
            nextEngine = engine::PlaybackEngine::createTransportOnly (nextProject,
                                                                      playbackMaxBlockSize_);
        }

        if (nextEngine == nullptr)
            return false;

        if (bundleDb_.isOpen())
        {
            persistence::BundleResult written = bundleDb_.writeProjectSnapshot (nextProject);
            if (! written.ok())
                return false;
        }

        const TransportAdoptionSnapshot liveTransport = captureTransportForAdoption();

        (void) nextEngine->stop();
        drainTransport (*nextEngine);

        project_ = std::move (nextProject);
        undo_ = std::move (nextUndo);
        decodedAssetViews_ = makeDecodedViews (decodedAssets_);
        replacePlayback (std::move (nextEngine), true);
        ++editSerial_;
        syncProjectEditContext();
        resetContextForFreshPlayback (true);
        restoreTransportAfterAdoption (liveTransport);
        // M13: a strip edit changes the monitor path's DSP too.
        rebuildMonitorChain();
        return true;
    }

    [[nodiscard]] bool canAdoptEditWithoutPlaybackRebuild (const engine::Project& nextProject) const noexcept
    {
        // MIDI clips are renderable content too (ADR-0043): an edit touching a project that has or
        // gains MIDI must rebuild playback, or penciled notes would stay silent.
        return decodedAssets_.empty()
            && project_.clips.empty()
            && nextProject.clips.empty()
            && project_.midiClips.empty()
            && nextProject.midiClips.empty();
    }

    [[nodiscard]] bool adoptEditedProjectWithoutPlaybackRebuild (
        engine::Project nextProject,
        engine::ProjectUndoStack nextUndo)
    {
        if (bundleDb_.isOpen())
        {
            persistence::BundleResult written = bundleDb_.writeProjectSnapshot (nextProject);
            if (! written.ok())
                return false;
        }

        const TransportAdoptionSnapshot liveTransport = captureTransportForAdoption();

        project_ = std::move (nextProject);
        undo_ = std::move (nextUndo);
        std::unique_ptr<engine::PlaybackEngine> transport =
            engine::PlaybackEngine::createTransportOnly (project_, playbackMaxBlockSize_);
        if (transport != nullptr)
        {
            (void) transport->stop();
            drainTransport (*transport);
        }
        replacePlayback (std::move (transport), true);
        ++editSerial_;
        syncProjectEditContext();
        resetContextForFreshPlayback (true);
        restoreTransportAfterAdoption (liveTransport);
        // M13: a strip edit changes the monitor path's DSP too.
        rebuildMonitorChain();
        return true;
    }

    // ---------------------------------------------------------------------------------------
    // R12: the live scalar lane — a scalar strip edit (gain/pan/mute/solo/solo-safe, send
    // level, FX param) adopts onto the RUNNING engine through the ADR-0006 command queue and
    // the ADR-0014 atomic mute mask instead of rebuilding the world. Structural edits keep the
    // full adoptEditedProject rebuild.

    // What a scalar-only edit delivers to the running graph. Values are read from the EDITED
    // state, so live == persisted == what the next rebuild would bake.
    struct LiveScalarDelta
    {
        struct GainPost { engine::NodeId node = 0; float linearGain = 1.0f; };
        struct PanPost  { engine::NodeId node = 0; float pan = 0.0f; };
        struct FxPost   { engine::NodeId node = 0; engine::ParameterId paramId = 0; double normalized = 0.0; };
        std::optional<GainPost> gain;
        std::optional<PanPost>  pan;
        std::optional<FxPost>   fxParam;
        bool refreshMuteMask = false;
    };

    [[nodiscard]] bool canTakeScalarEditLive() const noexcept
    {
        // Live only while the transport ROLLS — that is where a rebuild is audible (R2's seam)
        // and where the 5 ms declick ramp is the honest apply. While STOPPED the callback never
        // runs the graph, so a posted command would sit queued and then ramp at the next play,
        // breaking the bit-exact edit→render law the master-fader/strip gates pin; the rebuild
        // path keeps a stopped edit snapped and inaudible, exactly as before R12.
        return playback_ != nullptr && playback_->hasLiveGraph() && playback_->isPlaying();
    }

    // A project automation lane bound to the edited target means the COMPILED graph owns that
    // parameter during playback (the audio thread refuses a live set on it, hasCompiledAutomation-
    // Target) — fall back to the rebuild path so behavior stays exactly today's.
    [[nodiscard]] bool automationLaneExistsFor (engine::EntityId owner,
                                               engine::AutomationTargetRole role) const noexcept
    {
        // R15: Off compiles NO lanes, so no compiled target can refuse a live set — the stored
        // lanes are invisible to the running graph and to this pre-check alike.
        if (project_.automationMode == engine::AutomationMode::Off)
            return false;

        for (const engine::AutomationLaneData& lane : project_.automationLanes)
            if (lane.ownerEntity == owner && lane.role == role)
                return true;
        return false;
    }

    [[nodiscard]] bool automationLaneExistsFor (engine::EntityId owner,
                                               engine::AutomationTargetRole role,
                                               std::uint32_t paramId) const noexcept
    {
        if (project_.automationMode == engine::AutomationMode::Off)   // R15: see above
            return false;

        for (const engine::AutomationLaneData& lane : project_.automationLanes)
            if (lane.ownerEntity == owner && lane.role == role && lane.paramId == paramId)
                return true;
        return false;
    }

    // Adopt a SCALAR-ONLY edit onto the running engine. Persistence, undo, edit serial and
    // context sync are exactly the adoptEditedProject law; the engine is NOT replaced — the
    // values ride the live lane, so transport, meters and audio stay frame-contiguous.
    [[nodiscard]] bool adoptScalarEditLive (engine::Project nextProject,
                                            engine::ProjectUndoStack nextUndo,
                                            const LiveScalarDelta& delta)
    {
        if (bundleDb_.isOpen())
        {
            persistence::BundleResult written = bundleDb_.writeProjectSnapshot (nextProject);
            if (! written.ok())
                return false;
        }

        project_ = std::move (nextProject);
        undo_ = std::move (nextUndo);
        ++editSerial_;
        syncProjectEditContext();

        bool delivered = true;
        if (delta.gain)
            delivered = playback_->postLiveSetGain (delta.gain->node, delta.gain->linearGain) && delivered;
        if (delta.pan)
            delivered = playback_->postLiveSetPan (delta.pan->node, delta.pan->pan) && delivered;
        if (delta.fxParam)
            delivered = playback_->postLiveSetFxParam (delta.fxParam->node,
                                                       delta.fxParam->paramId,
                                                       delta.fxParam->normalized) && delivered;
        if (delta.refreshMuteMask)
            delivered = playback_->applyLiveStripMuteMask (project_) && delivered;

        // A full (bounded) command queue is the one honest failure here: the project state is
        // already adopted, so converge the audio by a real rebuild rather than dropping a value.
        if (! delivered)
            rebuildPlaybackForCurrentProject();

        // M13: a strip edit changes the monitor path's DSP too (signature-gated: a no-op when
        // the monitored strip did not change).
        rebuildMonitorChain();
        return true;
    }

    // The engine half of adoptEditedProject over the ALREADY-adopted project_ — the live lane's
    // convergence fallback when a post could not be delivered.
    bool rebuildPlaybackForCurrentProject()
    {
        std::vector<engine::DecodedAssetAudio> decodedViews = makeDecodedViews (decodedAssets_);
        std::optional<engine::Project> engineStorage;   // ADR-0055: cross-rate windows in view frames
        engine::PlaybackEngine::Result built = engine::PlaybackEngine::create (
            engineProjectFor (project_, engineStorage),
            std::span<const engine::DecodedAssetAudio> (decodedViews.data(), decodedViews.size()),
            playbackBuildOptions());

        std::unique_ptr<engine::PlaybackEngine> nextEngine;
        if (built.ok())
            nextEngine = std::move (built.engine);
        else if (built.status == engine::OfflineRenderStatus::EmptyTimeline)
            nextEngine = engine::PlaybackEngine::createTransportOnly (project_,
                                                                      playbackMaxBlockSize_);
        if (nextEngine == nullptr)
            return false;

        const TransportAdoptionSnapshot liveTransport = captureTransportForAdoption();
        (void) nextEngine->stop();
        drainTransport (*nextEngine);
        replacePlayback (std::move (nextEngine), true);
        resetContextForFreshPlayback (true);
        restoreTransportAfterAdoption (liveTransport);
        return true;
    }

    // One seam for every strip-scalar dispatcher (gain/pan/mute/solo/solo-safe on a Track or
    // Bus): live when the running engine has a graph and neither the strip's fader nor its pan
    // is automation-owned; the full rebuild path otherwise.
    // G4.5: set every Track's and Bus's solo to `wanted (id)` in one transaction group — only the strips
    // that change get an edit — then adopt it live (one global mute-mask refresh) or by rebuild.
    template <typename Wanted>
    [[nodiscard]] UiActionDispatchResult applySoloSet (UiActionId id, UiActionState state, Wanted&& wanted)
    {
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        bool changed = false;
        for (const engine::Track& track : project_.tracks)
        {
            const bool solo = wanted (track.id);
            if (solo == track.strip.soloed)
                continue;
            changed = true;
            if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setTrackMixScalars (
                                      track.id, track.strip.linearGain, track.strip.pan,
                                      track.strip.muted, solo, track.strip.soloSafe)).applied())
                return { id, { false, "invalid strip edit" }, false };
        }
        for (const engine::Bus& bus : project_.buses)
        {
            const bool solo = wanted (bus.id);
            if (solo == bus.strip.soloed)
                continue;
            changed = true;
            if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::setBusMixScalars (
                                      bus.id, bus.strip.linearGain, bus.strip.pan,
                                      bus.strip.muted, solo, bus.strip.soloSafe)).applied())
                return { id, { false, "invalid strip edit" }, false };
        }
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };
        if (! changed)
            return { id, { false, "no solo to change" }, false };

        bool adopted = false;
        if (canTakeScalarEditLive())
        {
            LiveScalarDelta delta;
            delta.refreshMuteMask = true;   // solo is one global mask decision
            adopted = adoptScalarEditLive (std::move (nextProject), std::move (nextUndo), delta);
        }
        else
        {
            adopted = adoptEditedProject (std::move (nextProject), std::move (nextUndo));
        }
        if (! adopted)
            return { id, { false, "solo edit did not persist" }, false };

        ++context_.commandDispatchCount;
        ++context_.mixerEditCount;
        return { id, state, true };
    }

    [[nodiscard]] bool adoptStripScalarEdit (engine::EntityId ownerId,
                                             bool ownerIsBus,
                                             const engine::MixerStripState& edited,
                                             engine::Project nextProject,
                                             engine::ProjectUndoStack nextUndo)
    {
        const engine::AutomationTargetRole faderRole = ownerIsBus
            ? engine::AutomationTargetRole::BusFader
            : engine::AutomationTargetRole::TrackFader;
        const engine::AutomationTargetRole panRole = ownerIsBus
            ? engine::AutomationTargetRole::BusPan
            : engine::AutomationTargetRole::TrackPan;

        if (canTakeScalarEditLive()
            && ! automationLaneExistsFor (ownerId, faderRole)
            && ! automationLaneExistsFor (ownerId, panRole))
        {
            LiveScalarDelta delta;
            delta.gain = LiveScalarDelta::GainPost {
                ownerIsBus ? engine::projectMixerNodeIdForEntity (ownerId, engine::ProjectMixerNodeRole::Fader)
                           : engine::projectMixerNodeIdForTrack (ownerId, engine::ProjectMixerNodeRole::Fader),
                edited.linearGain };
            delta.pan = LiveScalarDelta::PanPost {
                ownerIsBus ? engine::projectMixerNodeIdForEntity (ownerId, engine::ProjectMixerNodeRole::Pan)
                           : engine::projectMixerNodeIdForTrack (ownerId, engine::ProjectMixerNodeRole::Pan),
                edited.pan };
            delta.refreshMuteMask = true;   // mute/solo/solo-safe are one global mask decision
            return adoptScalarEditLive (std::move (nextProject), std::move (nextUndo), delta);
        }

        return adoptEditedProject (std::move (nextProject), std::move (nextUndo));
    }

    [[nodiscard]] UiActionDispatchResult dispatchUndo (UiActionId id, UiActionState state)
    {
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectUndoStatus undoStatus = nextUndo.undo (nextProject);
        if (undoStatus != engine::ProjectUndoStatus::Applied)
            return { id, state, false };

        if (canAdoptEditWithoutPlaybackRebuild (nextProject))
        {
            if (! adoptEditedProjectWithoutPlaybackRebuild (std::move (nextProject), std::move (nextUndo)))
                return { id, { false, "undo did not persist" }, false };
        }
        else if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
        {
            return { id, { false, "undo did not persist" }, false };
        }

        pruneTimelineClipSelection();   // G2.5: an undone edit may have removed a selected clip
        retireSuccessStatus();          // UI pass unit 26
        ++context_.commandDispatchCount;
        ++context_.undoCount;
        return { id, state, true };
    }

    // G2.5: after undo / redo the object selection must not name clips the project no longer
    // has — a stale id would make the chords act on nothing and hide the Time selection route.
    void pruneTimelineClipSelection()
    {
        std::vector<engine::EntityId> kept;
        for (const engine::EntityId clipId : selectedTimelineClipIds_)
            if (timelineEntityView (clipId).valid)
                kept.push_back (clipId);
        if (kept.size() == selectedTimelineClipIds_.size())
            return;
        if (kept.empty())
        {
            clearTimelineClipSelection();
            return;
        }
        (void) selectTimelineClips (std::span<const engine::EntityId> (kept.data(), kept.size()));
    }

    [[nodiscard]] UiActionDispatchResult dispatchRedo (UiActionId id, UiActionState state)
    {
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const engine::ProjectUndoStatus undoStatus = nextUndo.redo (nextProject);
        if (undoStatus != engine::ProjectUndoStatus::Applied)
            return { id, state, false };

        if (canAdoptEditWithoutPlaybackRebuild (nextProject))
        {
            if (! adoptEditedProjectWithoutPlaybackRebuild (std::move (nextProject), std::move (nextUndo)))
                return { id, { false, "redo did not persist" }, false };
        }
        else if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
        {
            return { id, { false, "redo did not persist" }, false };
        }

        pruneTimelineClipSelection();   // G2.5
        retireSuccessStatus();          // UI pass unit 26
        ++context_.commandDispatchCount;
        ++context_.redoCount;
        return { id, state, true };
    }

    // ADR-0055: a clip's rate ratio r = projectRate / assetRate (1 when its Asset is at the project rate or missing).
    [[nodiscard]] double clipRateRatio (const engine::Clip& clip) const noexcept
    {
        const engine::Asset* const asset = project_.findAsset (clip.assetId);
        return asset == nullptr ? 1.0 : engine::rateRatio (asset->sampleRate.hz, project_.sampleRate.hz);
    }

    struct PendingStretch
    {
        app::StretchPreparationRequest request;
        engine::Clip geometry;
        std::vector<engine::TempoChange> tempoMap;
        std::vector<engine::MeterChange> meterMap;
    };

    [[nodiscard]] engine::ViewWindow stretchViewWindow (const engine::Clip& clip) const noexcept
    {
        const auto* asset = project_.findAsset (clip.assetId);
        if (asset == nullptr)
            return {};
        const auto frames = engine::resampledFrameCount (asset->frames, asset->sampleRate.hz, project_.sampleRate.hz);
        return engine::mapWindowToView (clip.srcOffset, clip.srcLen, clipRateRatio (clip), frames);
    }

    void invalidateStretchPreparation() noexcept
    {
        ++stretchRequestVersion_;
        pendingStretch_.reset();
        context_.stretchPreparationPending = false;
        stretchLane_.cancel();
    }

    [[nodiscard]] bool stretchDependenciesMatch (const PendingStretch& pending) const noexcept
    {
        const auto& key = pending.request.key;
        const auto* clip = findClip (key.clipId);
        const auto* asset = project_.findAsset (key.assetId);
        if (key.requestVersion != stretchRequestVersion_ || key.attachGeneration != attachGeneration_
            || project_.id != key.projectId || project_.sampleRate.hz != key.viewRateHz
            || clip == nullptr || asset == nullptr || ! project_.findTrack (key.trackId)
            || clip->trackId != key.trackId || clip->assetId != key.assetId
            || clip->srcOffset != key.srcOffset || clip->srcLen != key.srcLen
            || clip->timelineStart != pending.geometry.timelineStart
            || clip->timelineLength != pending.geometry.timelineLength
            || clip->stretchFactor != pending.geometry.stretchFactor || clip->timeBase != pending.geometry.timeBase
            || asset->contentHash != key.contentHash || asset->sampleRate.hz != key.sourceRateHz
            || asset->channels != key.channels || asset->frames != key.source->frames)
            return false;
        if (clip->timeBase != engine::TimeBase::SampleLocked
            && (project_.tempoMap != pending.tempoMap || project_.meterMap != pending.meterMap))
            return false;
        return std::any_of (decodedAssets_.begin(), decodedAssets_.end(), [&] (const UiDecodedAsset& decoded) {
            return decoded.assetId == key.assetId && decoded.samples == key.source
                && decoded.sampleRate.hz == key.sourceRateHz && decoded.channels == key.channels;
        });
    }

    void installPreparedStretch (const app::StretchPreparationResult& prepared)
    {
        const auto& key = prepared.key;
        if (key.sourceRateHz != key.viewRateHz)
        {
            const std::lock_guard<std::mutex> lock (rateMatchedViewsMutex_);
            const bool ready = std::any_of (rateMatchedViews_.begin(), rateMatchedViews_.end(), [&] (const auto& cached) {
                return cached.assetId == key.assetId && cached.source == key.source
                    && cached.assetRateHz == key.sourceRateHz && cached.projectRateHz == key.viewRateHz
                    && cached.frames == key.source->frames && cached.channels == key.channels;
            });
            if (! ready)
            {
                std::erase_if (rateMatchedViews_, [&] (const auto& cached) { return cached.assetId == key.assetId; });
                rateMatchedViews_.push_back ({ key.assetId, key.sourceRateHz, key.viewRateHz,
                    key.source->frames, key.channels, key.source, prepared.viewSamples });
            }
        }
        if (key.stretchFactor != 1.0)
            cachePreparedStretch (key, { key.clipId, key.assetId,
                prepared.window.srcOffset, prepared.window.srcLen, static_cast<float> (key.stretchFactor), prepared.samples });
    }

    // Fresh attachment changes the generation; retain the graph's exact immutable buffers
    // under keys made from the newly attached Project and its decoded source owners.
    void cacheLoadedStretchOwners (std::span<const engine::StretchedOwnership> prepared)
    {
        for (const auto& ownership : prepared)
        {
            const auto* clip = findClip (ownership.clipId);
            const auto* asset = project_.findAsset (ownership.assetId);
            const auto* decoded = findDecodedAsset (ownership.assetId);
            if (clip == nullptr || asset == nullptr || decoded == nullptr || decoded->samples == nullptr
                || ownership.samples == nullptr || clip->assetId != asset->id
                || clip->stretchFactor != ownership.stretchFactor
                || ownership.samples->channels != static_cast<int> (decoded->channels))
                continue;
            const auto window = stretchViewWindow (*clip);
            if (ownership.srcOffset != window.srcOffset || ownership.srcLen != window.srcLen)
                continue;
            app::StretchPreparationKey key { 0, 0, attachGeneration_, project_.id,
                clip->trackId, clip->id, clip->assetId, asset->contentHash, decoded->samples,
                decoded->sampleRate.hz, project_.sampleRate.hz, decoded->channels,
                clip->srcOffset, clip->srcLen, static_cast<double> (clip->stretchFactor) };
            cachePreparedStretch (std::move (key), ownership);
        }
    }

    // This checks the actual compiler inputs without invoking either resampling or Signalsmith.
    [[nodiscard]] bool stretchPlaybackInputsReady (const engine::Project& next) const
    {
        for (const auto& decoded : decodedAssets_)
            if (decoded.sampleRate != next.sampleRate && readyLiveRateMatchedView (decoded, next.sampleRate) == nullptr)
                return false;
        std::optional<engine::Project> storage;
        const auto& viewProject = engineProjectFor (next, storage);
        for (const auto& clip : viewProject.clips)
            if (! clip.muted && clip.stretchFactor != 1.0f && findCachedStretch (viewProject, clip) == nullptr)
                return false;
        return true;
    }

    [[nodiscard]] static bool decodedAudioIsValid (const UiDecodedAsset& decoded) noexcept
    {
        if (! decoded.sampleRate.isValid() || decoded.frames == 0 || decoded.channels == 0)
            return false;

        if (decoded.frames > static_cast<std::uint64_t> (std::numeric_limits<engine::Tick>::max()))
            return false;

        if (decoded.frames > std::numeric_limits<std::uint64_t>::max() / decoded.channels)
            return false;

        const std::uint64_t expectedSamples = decoded.frames * decoded.channels;
        return expectedSamples <= static_cast<std::uint64_t> (std::numeric_limits<std::size_t>::max())
            && decoded.samples != nullptr
            && decoded.samples->interleaved.size() == static_cast<std::size_t> (expectedSamples);
    }

    [[nodiscard]] UiDecodedAsset makeDeterministicRecordedAudio() const
    {
        constexpr std::uint64_t kFrames = 256;

        std::vector<float> samples;
        samples.reserve (static_cast<std::size_t> (kFrames));
        for (std::uint64_t frame = 0; frame < kFrames; ++frame)
        {
            const int phase = static_cast<int> (frame % 16u);
            samples.push_back ((static_cast<float> (phase) - 7.5f) / 16.0f);
        }
        return UiDecodedAsset::fromInterleaved ({}, recordingDevice_.sampleRate.isValid() ? recordingDevice_.sampleRate
                                                                                         : engine::SampleRate { 48000.0 },
                                                1, std::move (samples));
    }

    // ADR-0055: a cross-rate decode is handed to engines as its rate-matched view — the live tier (built once and
    // kept beside the decode) for every playback engine, the offline tier (built for that render and kept alive in
    // `offlineViews`) for a render. A same-rate decode is handed over as it is.
    [[nodiscard]] std::vector<engine::DecodedAssetAudio> makeDecodedViews (
        const std::vector<UiDecodedAsset>& decodedAssets,
        engine::ResampleQuality quality = engine::ResampleQuality::LivePlayback,
        std::vector<std::shared_ptr<const engine::AssetSamples>>* offlineViews = nullptr,
        std::optional<engine::SampleRate> forProjectRate = std::nullopt) const
    {
        // The rate of the project the engine is built for — the current one, or the one being opened.
        const engine::SampleRate projectRate = forProjectRate.value_or (project_.sampleRate);
        std::vector<engine::DecodedAssetAudio> views;
        views.reserve (decodedAssets.size());

        for (const UiDecodedAsset& asset : decodedAssets)
        {
            std::shared_ptr<const engine::AssetSamples> view;
            if (asset.sampleRate.hz != projectRate.hz && projectRate.isValid())
            {
                if (quality == engine::ResampleQuality::OfflineRender && offlineViews != nullptr)
                {
                    view = engine::buildRateMatchedSamples (asset.interleaved(), asset.channels, asset.sampleRate.hz,
                                                            projectRate.hz, engine::ResampleQuality::OfflineRender);
                    offlineViews->push_back (view);
                }
                else
                {
                    view = liveRateMatchedView (asset, projectRate);
                }
            }
            if (view != nullptr)
            {
                views.push_back (engine::DecodedAssetAudio {
                    asset.assetId,
                    projectRate,
                    view->frames,
                    asset.channels,
                    std::span<const float> (view->interleaved.data(), view->interleaved.size())
                });
                continue;
            }
            views.push_back (engine::DecodedAssetAudio {
                asset.assetId,
                asset.sampleRate,
                asset.frames,
                asset.channels,
                asset.interleaved()
            });
        }

        return views;
    }

    // ADR-0055: a cross-rate decode's live-tier rate-matched view (null for a same-rate one) — built once per Asset
    // and project rate and kept, so every engine rebuild after an edit reuses it. An Asset's content never changes
    // under its id (ADR-0011), so the id and the rates are the key.
    [[nodiscard]] std::shared_ptr<const engine::AssetSamples> liveRateMatchedView (
        const UiDecodedAsset& asset, std::optional<engine::SampleRate> forProjectRate = std::nullopt) const
    {
        const engine::SampleRate projectRate = forProjectRate.value_or (project_.sampleRate);
        const double projectRateHz = projectRate.hz;
        if (! projectRate.isValid() || asset.sampleRate.hz == projectRateHz || asset.channels == 0u)
            return nullptr;
        const std::lock_guard<std::mutex> lock (rateMatchedViewsMutex_);   // a future worker may build views too
        for (const OwnedRateMatchedView& cached : rateMatchedViews_)
            if (cached.matches (asset, projectRateHz))
                return cached.view;
        std::shared_ptr<const engine::AssetSamples> view = engine::buildRateMatchedSamples (
            asset.interleaved(), asset.channels, asset.sampleRate.hz, projectRateHz, engine::ResampleQuality::LivePlayback);
        std::erase_if (rateMatchedViews_, [&asset] (const OwnedRateMatchedView& cached) { return cached.assetId == asset.assetId; });
        rateMatchedViews_.push_back ({ asset.assetId, asset.sampleRate.hz, projectRateHz, asset.frames, asset.channels, asset.samples, view });
        return view;
    }

    [[nodiscard]] std::shared_ptr<const engine::AssetSamples> readyLiveRateMatchedView (
        const UiDecodedAsset& asset, engine::SampleRate rate) const
    {
        if (asset.sampleRate == rate)
            return asset.samples;
        const std::lock_guard<std::mutex> lock (rateMatchedViewsMutex_);
        for (const auto& cached : rateMatchedViews_)
            if (cached.matches (asset, rate.hz))
                return cached.view;
        return nullptr;
    }

    // ADR-0055: drop the views of Assets no longer decoded (the project's Assets changed, or another opened).
    void pruneRateMatchedViews() const
    {
        const std::lock_guard<std::mutex> lock (rateMatchedViewsMutex_);
        std::erase_if (rateMatchedViews_, [this] (const OwnedRateMatchedView& cached) {
            return std::none_of (decodedAssets_.begin(), decodedAssets_.end(),
                [&cached] (const UiDecodedAsset& asset) {
                    return asset.assetId == cached.assetId && asset.samples == cached.source
                        && asset.sampleRate.hz == cached.assetRateHz && asset.frames == cached.frames
                        && asset.channels == cached.channels;
                });
        });
    }

    // ADR-0055: the project an engine or a render is built from — every cross-rate window in its view's frames.
    // A project with no cross-rate Asset is used as it is (no copy).
    [[nodiscard]] static const engine::Project& engineProjectFor (const engine::Project& project,
                                                                  std::optional<engine::Project>& storage)
    {
        if (! engine::projectHasCrossRateAssets (project))
            return project;
        storage = engine::projectInViewFrames (project);
        return *storage;
    }

    // G0.5: shared OWNED storage per decoded asset so a live ClipSchedule can keep an asset's
    // samples alive by reference. One copy per asset, made here (control thread) and re-made only
    // when the decoded data itself changed (identity: pointer + frames + channels); the copy is
    // scanned for non-finite samples once, which is what the old per-window copy did per rebuild.
    // Keyed by asset id (OfflineRenderOptions::assetOwners), so a views list built from a
    // different decoded vector (import / record commit) can never pair the wrong storage.
    std::vector<engine::AssetOwnership> makeDecodedOwners (const std::vector<UiDecodedAsset>& decodedAssets,
                                                           std::optional<engine::SampleRate> forProjectRate = std::nullopt) const
    {
        std::vector<engine::AssetOwnership> owners;
        owners.reserve (decodedAssets.size());
        for (const UiDecodedAsset& asset : decodedAssets)
        {
            if (std::shared_ptr<const engine::AssetSamples> view = liveRateMatchedView (asset, forProjectRate))   // ADR-0055
            {
                owners.push_back ({ asset.assetId, std::move (view) });
                continue;
            }
            // ADR-0059: the Asset's own buffer (checked finite when it was made) is the engine's owner — no copy.
            if (asset.samples != nullptr)
                owners.push_back ({ asset.assetId, asset.samples });
        }
        return owners;
    }

    static void drainTransport (engine::PlaybackEngine& playback) noexcept
    {
        playback.processBlock (nullptr, 0, 0);
    }

    [[nodiscard]] static engine::EntityId allocateDefaultProjectId()
    {
        engine::UlidEntropy entropy {};
        entropy[0] = 0x59u; // "YESDAW" seed prefix, enough entropy for one allocation per new Project.
        entropy[1] = 0x45u;
        entropy[2] = 0x53u;
        entropy[3] = 0x44u;
        entropy[4] = 0x41u;
        entropy[5] = 0x57u;

        const auto now = std::chrono::system_clock::now().time_since_epoch();
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds> (now).count();
        const auto timestamp = millis > 0 ? static_cast<std::uint64_t> (millis) : std::uint64_t { 0 };

        engine::EntityIdAllocator allocator (entropy);
        engine::EntityId id = allocator.allocate (timestamp);
        if (id.isValid())
            return id;

        return engine::EntityId::fromBigEndianParts (0x5945534441570000ull, 1ull);
    }

    // Delegates to the engine's authoritative scan. A private near-copy used to live here and had
    // drifted stale — it never scanned FX-insert or automation-lane ids, so two same-millisecond FX
    // adds could collide and the second was silently rejected as DuplicateEntityId.
    [[nodiscard]] static bool projectContainsEntityId (const engine::Project& project,
                                                       engine::EntityId id) noexcept
    {
        return engine::detail::projectContainsEntityId (project, id);
    }

    [[nodiscard]] engine::EntityId allocateSessionEntityId (std::uint8_t seedByte) const
    {
        return allocateSessionEntityId (seedByte, project_);
    }

    [[nodiscard]] engine::EntityId allocateSessionEntityId (std::uint8_t seedByte,
                                                            const engine::Project& project) const
    {
        engine::UlidEntropy entropy {};
        entropy[0] = 0x59u;
        entropy[1] = 0x44u;
        entropy[2] = 0x49u;
        entropy[3] = seedByte;
        entropy[4] = static_cast<std::uint8_t> (project.assets.size() & 0xffu);
        entropy[5] = static_cast<std::uint8_t> (project.clips.size() & 0xffu);
        // Every allocation in this model differs, even two in one millisecond against an unchanged project (the
        // files of one drop are all allocated before the drop lands).
        const std::uint32_t serial = ++sessionEntityIdSerial_;
        entropy[6] = static_cast<std::uint8_t> ((serial >> 24u) & 0xffu);   // big-endian: same-millisecond ids sort
        entropy[7] = static_cast<std::uint8_t> ((serial >> 16u) & 0xffu);   // in the order they were made
        entropy[8] = static_cast<std::uint8_t> ((serial >> 8u) & 0xffu);
        entropy[9] = static_cast<std::uint8_t> (serial & 0xffu);

        const auto now = std::chrono::system_clock::now().time_since_epoch();
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds> (now).count();
        const auto timestamp = millis > 0 ? static_cast<std::uint64_t> (millis) : std::uint64_t { 0 };

        engine::EntityIdAllocator allocator (entropy);
        for (std::uint64_t attempt = 0; attempt < 256; ++attempt)
        {
            engine::EntityId id = allocator.allocate (timestamp + attempt);
            if (id.isValid() && ! projectContainsEntityId (project, id))
                return id;
        }

        return engine::EntityId::fromBigEndianParts (0x5944490000000000ull | static_cast<std::uint64_t> (seedByte),
                                                     static_cast<std::uint64_t> (project.assets.size() + project.clips.size() + 1u));
    }

    [[nodiscard]] std::uint32_t nextRecordingTakeOrdinal (engine::EntityId trackId) const noexcept
    {
        std::uint32_t ordinal = 0;
        for (const engine::RecordingTake& take : project_.recordingTakes)
        {
            if (take.trackId != trackId || take.takeOrdinal < ordinal)
                continue;

            if (take.takeOrdinal == std::numeric_limits<std::uint32_t>::max())
                return take.takeOrdinal;

            ordinal = take.takeOrdinal + 1u;
        }

        return ordinal;
    }

    [[nodiscard]] static engine::Track makeDefaultAudioTrack (engine::EntityId id = engine::kDefaultAudioTrackId)
    {
        engine::Track track;
        track.id = id;
        track.strip.name = "Audio 1";
        return track;
    }

    [[nodiscard]] engine::Track& ensureDefaultAudioTrack (engine::Project& project) const
    {
        for (engine::Track& track : project.tracks)
            if (track.id == engine::kDefaultAudioTrackId || track.strip.name == "Audio 1")
                return track;

        engine::EntityId id = engine::kDefaultAudioTrackId;
        if (projectContainsEntityId (project, id))
            id = allocateSessionEntityId (0x54u, project);

        project.tracks.push_back (makeDefaultAudioTrack (id));
        return project.tracks.back();
    }

    [[nodiscard]] static engine::Tick timelineEnd (const engine::Project& project) noexcept
    {
        // One definition, shared with the canonical recorded-audio commit service (U4).
        return app::projectTimelineEnd (project);
    }

    [[nodiscard]] static const engine::AutomationLaneData* firstTrackFaderAutomationLane (
        const engine::Project& project) noexcept
    {
        if (project.tracks.empty())
            return nullptr;

        const engine::EntityId trackId = project.tracks.front().id;
        for (const engine::AutomationLaneData& lane : project.automationLanes)
        {
            if (lane.ownerEntity == trackId
                && lane.role == engine::AutomationTargetRole::TrackFader
                && lane.paramId == engine::FaderNode::kGainParameterId)
            {
                return &lane;
            }
        }

        return nullptr;
    }

    // The layout pass, step 1: a clip is named after the file it came from ("Kick" for Kick.wav) instead of "Audio Clip",
    // cut to ClipName's limit on a whole UTF-8 character; a file with no usable name keeps the default.
    [[nodiscard]] static engine::ClipName clipNameForFile (const std::filesystem::path& file)
    {
        std::string stem = yesdaw::io::utf8Text (file.stem());
        if (stem.size() > engine::ClipName::kMaxLength)
        {
            std::size_t cut = engine::ClipName::kMaxLength;
            while (cut > 0u && (static_cast<unsigned char> (stem[cut]) & 0xC0u) == 0x80u)
                --cut;
            stem.resize (cut);
        }
        engine::ClipName name;
        (void) name.assign (stem);
        return name;
    }

    // A project Asset placed again (from the Browser's project list) takes the name of a clip already playing it, so a
    // second "Kick" reads "Kick" too; an Asset no clip plays keeps the default.
    [[nodiscard]] engine::ClipName clipNameForProjectAsset (const engine::Project& project, const engine::EntityId& assetId) const
    {
        for (const engine::Clip& clip : project.clips)
            if (clip.assetId == assetId)
                return clip.name;
        return {};
    }

    // ADR-0054 / ADR-0056: one clip to land — an Asset (new, with its decode; or the project's own, without) and the
    // file it came from (for Recent; empty for a project Asset).
    struct ClipLanding
    {
        engine::Asset asset;
        std::optional<UiDecodedAsset> decoded;
        std::filesystem::path sourcePath;
    };

    struct AudioImportEditSelection
    {
        std::uint64_t editSerial = 0;
        engine::EntityId primaryClip, midiClip, primaryNote, mixerOwner;
        std::vector<engine::EntityId> clips, notes;
        UiPanel panel = UiPanel::Timeline;
        UiEditorDockTab tab = UiEditorDockTab::Mixer;
        bool dockVisible = false;
        bool operator== (const AudioImportEditSelection&) const = default;
    };

    [[nodiscard]] AudioImportEditSelection audioImportEditSelection() const
    {
        AudioImportEditSelection selection;
        selection.editSerial = editSerial_;
        selection.primaryClip = selectedTimelineClipId_;
        selection.midiClip = selectedMidiClipId_;
        selection.primaryNote = selectedMidiNoteId_;
        selection.clips = selectedTimelineClipIds_;
        selection.notes = selectedMidiNoteIds_;
        (void) selectedMixerOwnerId (selection.mixerOwner);
        selection.panel = context_.activePanel;
        selection.tab = context_.editorDockTab;
        selection.dockVisible = context_.mixerDockVisible;
        return selection;
    }

    struct PendingAudioImport
    {
        app::AudioImportKey key;
        double viewRateHz = 0.0;
        std::optional<std::int16_t> padKey;
        std::optional<engine::SamplerPad> pad;
        std::vector<std::string> targetNames;
        AudioImportEditSelection selection;
    };

    [[nodiscard]] bool audioImportCanUseStatus (bool samplerPad) const noexcept
    {
        return ! statusLineIsError_ && (statusLineText_.empty()
            || statusLineText_ == (samplerPad ? "Preparing Sampler pad" : "Preparing audio import")
            || (! audioImportProgressShown_.empty() && statusLineText_ == audioImportProgressShown_));
    }

    void reportAudioImportProgress (const char* stage)
    {
        const std::string progress = std::string ("Preparing audio: ") + stage + " ("
            + std::to_string (audioImportJob_->completedFiles()) + "/"
            + std::to_string (audioImportJob_->totalFiles()) + " files)";
        if (progress != statusLineText_ && audioImportCanUseStatus (pendingAudioImport_->padKey.has_value()))
        {
            audioImportProgressShown_ = progress;
            reportStatus (progress, false);
        }
    }

    [[nodiscard]] UiAudioImportStart startOwnedAudioImport (
        std::vector<std::filesystem::path> paths, std::vector<engine::EntityId> targets,
        engine::Tick position, bool appendTracks, app::AudioImportDecoder decoder,
        std::optional<std::int16_t> padKey)
    {
        if (audioImportBusy())
            return { false, 0, "audio import is busy, including retiring preparation" };
        if (! bundleDb_.isOpen())
            return { false, 0, "no project is open" };
        if (paths.empty() || decoder == nullptr)
            return { false, 0, "audio import requires files and a decoder" };
        if (targets.empty() && ! appendTracks)
            return { false, 0, "audio import has no captured target Track" };
        for (const auto target : targets)
            if (project_.findTrack (target) == nullptr)
                return { false, 0, "audio import captured target Track is missing" };
        app::AudioImportRequest request;
        request.key = { nextAudioImportRequestId_++, ++audioImportRequestVersion_, attachGeneration_,
                        project_.id, std::max<engine::Tick> (0, position), std::move (targets), appendTracks };
        request.destinationBundle = bundlePath_;
        request.stageId = allocateSessionEntityId (0xA8u);
        request.viewRateHz = project_.sampleRate.hz;
        request.decoder = decoder;
        for (auto& path : paths)
            request.files.push_back ({ std::move (path), allocateSessionEntityId (0xA9u) });
        PendingAudioImport pending { request.key, request.viewRateHz, padKey, std::nullopt, {}, audioImportEditSelection() };
        for (const auto target : request.key.targetTrackIds)
            pending.targetNames.push_back (project_.findTrack (target)->strip.name);
        if (padKey)
            if (const auto* pad = project_.findTrack (request.key.targetTrackIds.front())->findSamplerPad (*padKey))
                pending.pad = *pad;
        const auto requestId = request.key.requestId;
        auto job = std::make_unique<app::AudioImportJob> (std::move (request));
        if (! job->start())
            return { false, 0, "audio import worker could not start" };
        pendingAudioImport_ = std::move (pending);
        context_.audioImportPending = true;
        audioImportProgressShown_.clear();
        audioImportCompletion_.reset();
        audioImportJob_ = std::move (job);
        reportStatus (padKey ? "Preparing Sampler pad" : "Preparing audio import", false);
        return { true, requestId, {} };
    }

    [[nodiscard]] bool audioImportDependenciesMatch (const PendingAudioImport& pending) const noexcept
    {
        const auto& key = pending.key;
        if (key.requestVersion != audioImportRequestVersion_ || key.attachGeneration != attachGeneration_
            || key.projectId != project_.id || pending.viewRateHz != project_.sampleRate.hz)
            return false;
        for (const auto trackId : key.targetTrackIds)
            if (! project_.findTrack (trackId))
                return false;
        if (pending.padKey)
        {
            const auto* pad = project_.findTrack (key.targetTrackIds.front())->findSamplerPad (*pending.padKey);
            if (pending.pad.has_value() != (pad != nullptr) || (pad && *pad != *pending.pad))
                return false;
        }
        return true;
    }

    [[nodiscard]] std::string audioImportDependencyRefusal (const PendingAudioImport& pending) const
    {
        for (std::size_t index = 0; index < pending.key.targetTrackIds.size(); ++index)
            if (! project_.findTrack (pending.key.targetTrackIds[index]))
                return "Audio import refused: captured Track \"" + pending.targetNames[index] + "\" is missing";
        if (pending.padKey)
            return "Audio import refused: captured pad " + std::to_string (*pending.padKey)
                + " on Track \"" + pending.targetNames.front() + "\" changed";
        return "Audio import refused: captured Project or sample rate changed";
    }

    void retireAudioImport (UiAudioImportDisposition disposition, const std::string& reason)
    {
        ++audioImportRequestVersion_;
        if (pendingAudioImport_)
        {
            UiAudioImportCompletion completion;
            completion.key = pendingAudioImport_->key;
            completion.samplerPad = pendingAudioImport_->padKey.has_value();
            completion.disposition = disposition;
            completion.placement.refusals.push_back (reason);
            audioImportCompletion_ = std::move (completion);
            pendingAudioImport_.reset();
            context_.audioImportPending = false;
            reportStatus (reason, disposition == UiAudioImportDisposition::Stale);
        }
        if (audioImportJob_)
            audioImportJob_->requestCancel();
    }

    [[nodiscard]] bool adoptPreparedAudioImport (app::AudioImportResult& prepared,
                                                const PendingAudioImport& pending,
                                                UiAudioImportCompletion& completion)
    {
        // Finish the shared durable admission before touching model, undo or decoded owners.
        std::vector<persistence::PreparedAssetImport> inputs;
        inputs.reserve (prepared.prepared.size());
        for (auto& input : prepared.prepared)
            inputs.push_back (std::move (input.preparedAsset));
        std::vector<persistence::PreparedAssetAdoption> adopted;
        if (const auto result = bundleDb_.adoptPreparedAssets (inputs, adopted); ! result.ok())
        {
            completion.disposition = UiAudioImportDisposition::Failed;
            completion.placement.refusals.push_back ("Asset admission failed: " + result.message);
            return false;
        }
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        const auto previousDecoded = decodedAssets_;
        for (std::size_t index = 0; index < prepared.prepared.size(); ++index)
        {
            auto& input = prepared.prepared[index];
            if (! adopted[index].asset)
                continue;
            const auto& asset = *adopted[index].asset;
            if (! nextProject.findAsset (asset.id))
                nextProject.assets.push_back (asset);
            // A canonical duplicate already has an immutable owner (and stretch keys tied to it).
            // Never replace that owner with the worker's equivalent but differently identified decode.
            if (const auto* existing = findDecodedAsset (asset.id))
            {
                if (existing->sampleRate != asset.sampleRate || existing->frames != asset.frames
                    || existing->channels != asset.channels)
                {
                    adopted[index].asset.reset();
                    adopted[index].result = persistence::detail::semanticInvalid ("existing decoded Asset metadata does not match");
                }
                continue;
            }
            UiDecodedAsset decoded { asset.id, asset.sampleRate, asset.frames, asset.channels, input.source };
            upsertDecodedAsset (decodedAssets_, std::move (decoded));
            if (asset.sampleRate != project_.sampleRate)
            {
                const std::lock_guard<std::mutex> lock (rateMatchedViewsMutex_);
                rateMatchedViews_.push_back ({ asset.id, asset.sampleRate.hz, project_.sampleRate.hz,
                                               asset.frames, asset.channels, input.source, input.view });
            }
        }
        bool applied = nextUndo.beginTransactionGroup();
        std::vector<engine::EntityId> clips;
        std::vector<std::filesystem::path> files;
        std::size_t tracksCreated = 0;
        std::size_t slot = 0;
        for (const auto& item : prepared.items)
        {
            const auto refuse = [&] (const std::string& reason) {
                completion.placement.refusals.push_back (io::utf8Text (item.sourcePath.filename()) + ": " + reason);
            };
            if (! item.preparedIndex)
            {
                refuse (item.reason);
                continue;
            }
            const auto& outcome = adopted[*item.preparedIndex];
            if (! outcome.asset)
            {
                refuse (outcome.result.message);
                continue;
            }
            const auto& asset = *outcome.asset;
            engine::EntityId trackId;
            if (slot < pending.key.targetTrackIds.size())
                trackId = pending.key.targetTrackIds[slot];
            else if (pending.key.appendTracks)
            {
                trackId = allocateSessionEntityId (0xB1u, nextProject);
                applied = applied && nextUndo.apply (nextProject, engine::ProjectEditCommand::addTrack (
                    trackId, "Audio " + std::to_string (nextProject.tracks.size() + 1))).applied();
                ++tracksCreated;
            }
            else
            {
                refuse ("no captured target Track slot remains");
                continue;
            }
            if (pending.padKey)
            {
                engine::SamplerPad pad;
                pad.key = *pending.padKey;
                pad.rootKey = pad.key;
                pad.assetId = asset.id;
                pad.setName (io::utf8Text (item.sourcePath.stem()));
                applied = applied && nextUndo.apply (nextProject, engine::ProjectEditCommand::setSamplerPad (trackId, pad)).applied();
            }
            else
            {
                engine::Clip clip;
                clip.id = allocateSessionEntityId (0xC1u, nextProject);
                clip.trackId = trackId;
                clip.assetId = asset.id;
                clip.timelineStart = pending.key.intendedPosition;
                clip.timelineLength = engine::timelineLengthForSource (asset.frames,
                    engine::rateRatio (asset.sampleRate.hz, project_.sampleRate.hz));
                clip.srcLen = asset.frames;
                clip.timeBase = engine::TimeBase::SampleLocked;
                clip.name = clipNameForFile (item.sourcePath);
                applied = applied && nextUndo.apply (nextProject, engine::ProjectEditCommand::addClip (clip)).applied();
                clips.push_back (clip.id);
            }
            if (! applied)
                break;
            completion.landedTrackIds.push_back (trackId);
            files.push_back (item.sourcePath);
            ++slot;
        }
        if (slot == 0 && applied)
        {
            decodedAssets_ = previousDecoded;
            pruneRateMatchedViews();
            completion.disposition = UiAudioImportDisposition::Completed;
            return false;
        }
        applied = applied && slot > 0 && nextUndo.endTransactionGroup() && nextProject.hasValidAssetClipIndirection();
        if (! applied || ! stretchPlaybackInputsReady (nextProject)
            || ! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
        {
            decodedAssets_ = previousDecoded;
            pruneRateMatchedViews();
            completion.landedTrackIds.clear();
            completion.placement.refusals.push_back ("required prepared audio unavailable, or the edit could not be saved or rebuilt");
            return false;
        }
        completion.disposition = UiAudioImportDisposition::Completed;
        completion.placement.landed = slot;
        completion.placement.tracksCreated = tracksCreated;
        if (! pending.padKey)
        {
            if (completion.selectionMayChange)
            {
                selectedTimelineClipIds_ = clips;
                selectedTimelineClipId_ = clips.back();
                context_.timelineClipSelected = true;
                pendingAudioPlacement_ = {};
                pendingMidiPlacement_ = {};
                completion.selectedImportedClips = true;
            }
            context_.importCount += static_cast<int> (slot);
            for (auto it = files.rbegin(); it != files.rend(); ++it)
                rememberRecentAudioFile (*it);
        }
        else
            ++context_.mixerEditCount;
        ++context_.commandDispatchCount;
        enqueueWaveformBuildsForDecodedAssets();
        return true;
    }

    // The drop law shared by importAudioFilesAt and placeAssetsAt: consecutive tracks from `firstLane` at
    // `timelineStart`, the tracks past the last one created, the tracks and clips as ONE undo step (an Asset row
    // stays outside it, as every import's does); nothing lands, nothing changes.
    void landClipsOnConsecutiveTracks (std::vector<ClipLanding> landings, std::size_t firstLane,
                                       engine::Tick timelineStart, UiAudioDropResult& result)
    {
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        std::vector<UiDecodedAsset> previousDecoded = decodedAssets_;
        std::vector<engine::EntityId> clipIds;
        std::vector<std::filesystem::path> landedFiles;
        std::size_t tracksCreated = 0;
        bool applied = nextUndo.beginTransactionGroup();
        std::size_t lane = firstLane;
        for (ClipLanding& landing : landings)
        {
            if (! applied)
                break;
            if (nextProject.findAsset (landing.asset.id) == nullptr)
                nextProject.assets.push_back (landing.asset);
            while (applied && lane >= nextProject.tracks.size())
            {
                const engine::EntityId trackId = allocateSessionEntityId (0xB1u, nextProject);
                const std::string trackName = "Audio " + std::to_string (nextProject.tracks.size() + 1u);
                applied = nextUndo.apply (nextProject, engine::ProjectEditCommand::addTrack (trackId, trackName)).applied();
                tracksCreated += applied ? 1u : 0u;
            }
            if (! applied)
                break;

            engine::Clip clip;
            clip.id = allocateSessionEntityId (0xC1u, nextProject);
            clip.assetId = landing.asset.id;
            clip.trackId = nextProject.tracks[lane].id;
            clip.timelineStart = std::max<engine::Tick> (0, timelineStart);
            clip.timelineLength = engine::timelineLengthForSource (   // ADR-0055: the source at the project rate
                landing.asset.frames, engine::rateRatio (landing.asset.sampleRate.hz, project_.sampleRate.hz));
            clip.srcOffset = 0;
            clip.srcLen = landing.asset.frames;
            clip.gain = 1.0f;
            clip.fadeIn = 0;
            clip.fadeOut = 0;
            clip.timeBase = engine::TimeBase::SampleLocked;
            clip.name = landing.sourcePath.empty() ? clipNameForProjectAsset (nextProject, landing.asset.id)
                                                   : clipNameForFile (landing.sourcePath);
            applied = nextUndo.apply (nextProject, engine::ProjectEditCommand::addClip (clip)).applied();
            if (! applied)
                break;
            clipIds.push_back (clip.id);
            if (landing.decoded.has_value())
            {
                landing.decoded->assetId = landing.asset.id;
                upsertDecodedAsset (decodedAssets_, std::move (*landing.decoded));
            }
            if (! landing.sourcePath.empty())
                landedFiles.push_back (landing.sourcePath);
            ++lane;
        }
        applied = applied && ! clipIds.empty() && nextUndo.endTransactionGroup() && nextProject.hasValidAssetClipIndirection();
        if (! applied || ! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
        {
            decodedAssets_ = std::move (previousDecoded);
            result.refusals.push_back ("the drop could not be saved or rebuilt");
            return;
        }

        context_.projectLoaded = true;
        selectedTimelineClipIds_ = clipIds;
        selectedTimelineClipId_ = clipIds.back();
        context_.timelineClipSelected = true;
        pendingAudioPlacement_ = {};
        pendingMidiPlacement_ = {};
        enqueueWaveformBuildsForDecodedAssets();
        context_.importCount += static_cast<int> (clipIds.size());
        ++context_.commandDispatchCount;
        result.landed = clipIds.size();
        result.tracksCreated = tracksCreated;
        result.nextLane = lane;
        for (auto it = landedFiles.rbegin(); it != landedFiles.rend(); ++it)   // the first dropped file ends newest
            rememberRecentAudioFile (*it);
    }

    // ADR-0056: a session record's lines (UTF-8; over-long lines ignored).
    [[nodiscard]] std::vector<std::string> readSessionRecordLines (const char* fileName) const
    {
        std::vector<std::string> lines;
        if (sessionStateDirectory_.empty())
            return lines;
        std::ifstream input (sessionStateDirectory_ / fileName, std::ios::binary);
        std::string line;
        while (std::getline (input, line))
        {
            if (! line.empty() && line.back() == '\r')
                line.pop_back();
            if (! line.empty() && line.size() <= kSessionRecordLineLimit)
                lines.push_back (line);
        }
        return lines;
    }

    // Written whole to a temporary sibling, then renamed into place (a crash never leaves half a record).
    void writeSessionRecordLines (const char* fileName, const std::vector<std::string>& lines) const
    {
        if (sessionStateDirectory_.empty())
            return;
        std::string text;
        for (const std::string& line : lines)
            text += line + "\n";
        (void) writeFileAtomically (sessionStateDirectory_ / fileName, text);
    }

    [[nodiscard]] static std::filesystem::path pathFromUtf8Line (const std::string& line)
    {
        const auto* bytes = reinterpret_cast<const char8_t*> (line.data());
        return std::filesystem::path (std::u8string (bytes, bytes + line.size()));
    }

    static void upsertDecodedAsset (std::vector<UiDecodedAsset>& decodedAssets,
                                    UiDecodedAsset decoded)
    {
        for (UiDecodedAsset& existing : decodedAssets)
        {
            if (existing.assetId == decoded.assetId)
            {
                existing = std::move (decoded);
                return;
            }
        }

        decodedAssets.push_back (std::move (decoded));
    }

    void enqueueWaveformBuildsForDecodedAssets()
    {
        for (const UiDecodedAsset& decoded : decodedAssets_)
        {
            if (! decodedAudioIsValid (decoded))
                continue;

            const engine::Asset* const asset = project_.findAsset (decoded.assetId);
            if (asset == nullptr)
                continue;

            waveformService_.requestBuild (*asset, decoded.samples, decoded.frames, decoded.channels);   // ADR-0059
        }
    }

    void writeLastProjectRecord()
    {
        if (sessionStateDirectory_.empty() || bundlePath_.empty())
            return;

        std::error_code directoryError;
        std::filesystem::create_directories (sessionStateDirectory_, directoryError);
        // ADR-0061: both records are written whole and renamed into place (their formats unchanged).
        if (! writeFileAtomically (sessionStateDirectory_ / kLastProjectRecordFileName, io::utf8Text (bundlePath_)))
            return;

        // MRU update (B39): the current bundle moves to the top; the list keeps at most five.
        std::vector<std::filesystem::path> recents = recentProjectBundles();
        std::erase (recents, bundlePath_);
        recents.insert (recents.begin(), bundlePath_);
        if (recents.size() > kRecentProjectsLimit)
            recents.resize (kRecentProjectsLimit);

        std::string recentText;
        for (const std::filesystem::path& recent : recents)
            recentText += io::utf8Text (recent) + "\n";
        (void) writeFileAtomically (sessionStateDirectory_ / kRecentProjectsRecordFileName, recentText);
    }

    void attachProjectBundle (
        persistence::ProjectBundleDb opened,
        const std::filesystem::path& bundlePath,
        engine::Project project,
        LastProjectRecord lastProjectRecord = LastProjectRecord::Write,
        std::vector<UiDecodedAsset> openedDecoded = {})
    {
        listeningClips_.reset();
        invalidateStretchPreparation();
        stretchedSamplesCache_.clear();
        retireAudioImport (UiAudioImportDisposition::Stale, "Audio import refused: Project was replaced");
        stopAudition();   // ADR-0056: an audition belongs to the project (and rate) it started in
        if (activeExport_ != nullptr)   // ADR-0058: a running export belongs to the project it started in
        {
            activeExport_->cancel();
            retiringExports_.push_back (std::move (activeExport_));
            context_.audioExportInProgress = false;
            context_.audioExportCancelRequested = false;
            context_.audioExportProgressPercent = -1;
        }
        bundleDb_ = std::move (opened);
        bundlePath_ = bundlePath;
        if (lastProjectRecord == LastProjectRecord::Write)
            writeLastProjectRecord();
        project_ = std::move (project);
        editSerial_ = 0;
        lastSavedEditSerial_ = 0;   // a freshly attached bundle starts clean (B37)
        lastAutosavedEditSerial_ = 0;   // ADR-0068 §1 (autosaveNotDurable_ stays until a write succeeds)
        ++attachGeneration_;
        tempoGestureTick_.reset();   // a drag's target belongs to the project it started in
        autosaveHeldUnreadable_ = false;   // the hold is the opened bundle's (an open's detect raises it again)
        waveformService_.start (bundlePath_);
        selectedTimelineClipIds_.clear();
        selectedTimelineClipId_ = {};
        selectedMidiClipId_ = {};
        selectedMidiNoteId_ = {};
        selectedMixerTarget_ = {};
        undo_ = {};
        decodedAssets_ = std::move (openedDecoded);
        pruneRateMatchedViews();
        decodedAssetViews_.clear();
        std::unique_ptr<engine::PlaybackEngine> transport =
            engine::PlaybackEngine::createTransportOnly (project_, playbackMaxBlockSize_);
        if (transport != nullptr)
        {
            (void) transport->stop();
            drainTransport (*transport);
        }
        replacePlayback (std::move (transport));

        noteClipboard_ = {};
        context_ = {};
        context_.clipboardHasClip = clipClipboard_.clips.empty() && ! clipClipboard_.midiClips.empty();
        context_.projectLoaded = true;
        context_.activePanel = UiPanel::Timeline;
        applyContextPreferences();   // ADR-0061: the user's dock, inspector, snap, metronome and export choices
        timelineRangeStartFrame_ = -1;
        timelineRangeEndFrame_ = -1;
        recordingDevice_ = {};
        // G0.4: a project change drops per-project recording state, never the real device —
        // the remembered hardware profile is adopted again (its own new generation).
        if (adoptedRealDevice_.has_value())
            (void) adoptRealRecordingDevice (*adoptedRealDevice_);
        clearRecordingTrackInput();
        lastRecordedAudioTake_ = {};
        lastRecordedAudioTakes_.clear();
        lastRecordedMidiTake_ = {};
        pendingAudioPlacement_ = {};
        pendingMidiPlacement_ = {};
        recordingCompSelection_ = {};
        autosaveRecovery_ = {};
        autosaveRecoveryProject_ = {};
        syncProjectEditContext();
    }

    template <typename Fn>
    UiActionDispatchResult dispatchTransport (UiActionId id, Fn&& fn)
    {
        if (! fn())
            return { id, { true, "" }, false };

        drainTransport (*playback_);
        syncContextFromPlayback();
        ++context_.commandDispatchCount;
        return { id, { true, "" }, true };
    }

    // R3: the loop region is Project state (schema v18, the locate-points law — persisted,
    // not undoable, no engine rebuild: the live engine already carries the loop). Called after
    // every successful loop transport change; a no-op when the stored region already matches.
    [[nodiscard]] bool persistLoopRegionFromPlayback()
    {
        engine::LoopRegion next;
        if (playback_ != nullptr && playback_->loopEnabled())
        {
            next.enabled = true;
            next.startFrame = static_cast<engine::Tick> (playback_->loopStartFrame());
            next.endFrame = static_cast<engine::Tick> (playback_->loopEndFrame());
        }

        if (next == project_.loopRegion)
            return true;

        engine::Project nextProject = project_;
        nextProject.loopRegion = next;
        if (bundleDb_.isOpen())
        {
            const persistence::BundleResult written = bundleDb_.writeProjectSnapshot (nextProject);
            if (! written.ok())
                return false;
        }

        project_ = std::move (nextProject);
        return true;
    }

    // R3: on open, the persisted loop region arms the fresh engine — the transport stays
    // stopped at zero (the open reset), with the loop exactly as saved. The reader already
    // refused a degenerate stored region, so a setLoop refusal here only drops it honestly.
    void applyPersistedLoopRegionToPlayback() noexcept
    {
        if (playback_ == nullptr || ! project_.loopRegion.enabled)
            return;

        if (! playback_->setLoop (project_.loopRegion.startFrame, project_.loopRegion.endFrame))
            return;

        drainTransport (*playback_);
        syncContextFromPlayback();
    }

    [[nodiscard]] bool stopPlaybackAtConfiguredPosition()
    {
        if (playback_ == nullptr || ! playback_->stop())
            return false;
        detachRecordingCountIn();

        return ! context_.returnToStartOnStopEnabled
            || playback_->locate (context_.playbackStartFrame);
    }

    UiActionDispatchResult locatePlaybackRelative (UiActionId id, std::int64_t deltaFrames)
    {
        const std::int64_t currentFrame = std::max<std::int64_t> (0, context_.playheadFrame);
        std::int64_t targetFrame = 0;
        if (deltaFrames < 0)
        {
            const std::int64_t magnitude = -deltaFrames;
            targetFrame = currentFrame > magnitude ? currentFrame - magnitude : 0;
        }
        else
        {
            if (currentFrame > std::numeric_limits<std::int64_t>::max() - deltaFrames)
                return { id, { true, "" }, false };
            targetFrame = currentFrame + deltaFrames;
        }

        return locatePlaybackAbsolute (id, targetFrame);
    }

    UiActionDispatchResult storeLocatePoint (UiActionId id, UiActionState state)
    {
        const int index = storeLocatePointIndex (id);
        if (index < 0)
            return { id, { false, "unknown locate point" }, false };

        engine::Project nextProject = project_;
        nextProject.locatePoints[static_cast<std::size_t> (index)] =
            static_cast<engine::Tick> (std::max<std::int64_t> (0, context_.playheadFrame));

        if (bundleDb_.isOpen())
        {
            const persistence::BundleResult written = bundleDb_.writeProjectSnapshot (nextProject);
            if (! written.ok())
                return { id, { false, "locate point did not persist" }, false };
        }

        project_ = std::move (nextProject);
        context_.locatePoints[static_cast<std::size_t> (index)] = project_.locatePoints[static_cast<std::size_t> (index)];
        context_.activePanel = UiPanel::Timeline;
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    // No Overlap retains temporal fragments of the ORIGINAL neighbour. Source boundaries are
    // complementary in Asset frames; reversed playback consumes the high end first.
    [[nodiscard]] std::optional<engine::Clip> noOverlapFragment (const engine::Clip& original,
                                                                  engine::Tick cut, bool keepHead) const
    {
        if (original.timelineLength <= 0 || cut <= 0 || cut >= original.timelineLength
            || original.srcLen == 0u
            || original.srcOffset > std::numeric_limits<std::uint64_t>::max() - original.srcLen)
            return std::nullopt;
        const auto sourceEnd = original.srcOffset + original.srcLen;
        std::uint64_t consumed = 0;
        engine::Tick mappedCut = cut;
        const double r = clipRateRatio (original);
        bool natural = false;
        if (r != 1.0 && original.timeBase == engine::TimeBase::SampleLocked && original.stretchFactor == 1.0f)
        {
            // viewFrameFor uses llround: check its absolute domain before calling it.
            const double mappedEnd = static_cast<double> (sourceEnd) * r;
            if (! std::isfinite (r) || r <= 0.0 || ! std::isfinite (mappedEnd)
                || mappedEnd >= static_cast<double> (std::numeric_limits<engine::Tick>::max()))
                return std::nullopt;
            const auto viewStart = engine::viewFrameFor (original.srcOffset, r);
            const auto viewEnd = engine::viewFrameFor (sourceEnd, r);
            natural = original.timelineLength == engine::timelineLengthForSource (original.srcLen, r)
                || original.timelineLength == static_cast<engine::Tick> (viewEnd - viewStart);
            if (natural)
            {
                const auto temporalBoundary = [&] (std::uint64_t prefix) {
                    return original.reversed
                        ? viewEnd - engine::viewFrameFor (sourceEnd - prefix, r)
                        : engine::viewFrameFor (original.srcOffset + prefix, r) - viewStart;
                };
                // Head ends at the greatest attainable frame <= the placed start; tail begins
                // at the least attainable frame >= the placed end. Never round into placement.
                std::uint64_t low = 0;
                std::uint64_t high = original.srcLen;
                const auto requested = static_cast<std::uint64_t> (cut);
                while (low < high)
                {
                    const auto distance = high - low;
                    const auto middle = low + distance / 2u + (keepHead ? distance % 2u : 0u);
                    const auto mapped = temporalBoundary (middle);
                    if (keepHead ? mapped <= requested : mapped < requested)
                        low = middle + (keepHead ? 0u : 1u);
                    else
                        high = middle - (keepHead ? 1u : 0u);
                }
                consumed = low;
                const auto mapped = temporalBoundary (consumed);
                if (keepHead ? mapped > requested : mapped < requested)
                    return std::nullopt;
                mappedCut = static_cast<engine::Tick> (mapped);
            }
        }
        if (! natural)
        {
            const long double scaled = static_cast<long double> (cut) * static_cast<long double> (original.srcLen)
                / static_cast<long double> (original.timelineLength);
            const long double rounded = std::floor (scaled + 0.5L);
            if (rounded < 0.0L || rounded >= static_cast<long double> (std::numeric_limits<std::uint64_t>::max()))
                return std::nullopt;
            consumed = static_cast<std::uint64_t> (rounded);
            if (consumed > original.srcLen)
                return std::nullopt;
        }
        engine::Clip fragment = original;
        fragment.timelineLength = keepHead ? mappedCut : original.timelineLength - mappedCut;
        fragment.srcLen = keepHead ? consumed : original.srcLen - consumed;
        fragment.srcOffset = original.reversed
            ? (keepHead ? sourceEnd - consumed : original.srcOffset)
            : (keepHead ? original.srcOffset : original.srcOffset + consumed);
        if (fragment.timelineLength <= 0 || fragment.srcLen == 0u
            || (! keepHead && ! engine::detail::addTickChecked (original.timelineStart, mappedCut, fragment.timelineStart)))
            return std::nullopt;
        return fragment;
    }

    // G2.6: the Edit mode's laws, applied inside the placing / removing verb's own transaction so
    // the whole thing is ONE undo step. Only audio clips on the same track take part.
    //  - No overlap: a placed clip trims what it covers (fully covered neighbours go; a
    //    neighbour that spans it is split around it).
    //  - Shuffle: a placement pushes every later clip on the track right by the placed length;
    //    a removal pulls every later clip left by the removed length (closes up).
    [[nodiscard]] bool applyEditModeAfterPlacement (engine::Project& project, engine::ProjectUndoStack& undo,
                                                    engine::EntityId placedId,
                                                    std::vector<engine::EntityId>* copiedGroup = nullptr)
    {
        const auto placedIt = std::find_if (project.clips.begin(), project.clips.end(),
                                            [placedId] (const engine::Clip& c) { return c.id == placedId; });
        if (placedIt == project.clips.end() || context_.editMode == UiEditMode::Overlap)
            return true;
        const engine::Clip placed = *placedIt;
        const engine::Tick start = placed.timelineStart;
        std::vector<engine::EntityId> neighbours;
        for (const engine::Clip& clip : project.clips)
            if (clip.id != placedId && clip.trackId == placed.trackId && clip.timelineLength > 0)
                neighbours.push_back (clip.id);
        if (context_.editMode == UiEditMode::Shuffle)
        {
            for (const engine::EntityId clipId : neighbours)
            {
                const auto it = std::find_if (project.clips.begin(), project.clips.end(),
                                              [clipId] (const engine::Clip& c) { return c.id == clipId; });
                if (it != project.clips.end() && it->timelineStart >= start)
                    if (! undo.apply (project, engine::ProjectEditCommand::moveClip (clipId, it->timelineStart + placed.timelineLength)).applied())
                        return false;
            }
            return true;
        }
        // No overlap. A linked Take requires its complete original Clip window and placement,
        // including when the Clip would be fully covered. Refuse before issuing any commands.
        engine::Tick end = 0;
        if (! engine::detail::addTickChecked (start, placed.timelineLength, end))
            return false;
        for (const engine::Clip& clip : project.clips)
        {
            if (clip.id == placedId || clip.trackId != placed.trackId || clip.timelineLength <= 0)
                continue;
            engine::Tick clipEnd = 0;
            if (! engine::detail::addTickChecked (clip.timelineStart, clip.timelineLength, clipEnd))
                return false;
            if (clipEnd > start && clip.timelineStart < end
                && std::any_of (project.recordingTakes.begin(), project.recordingTakes.end(),
                                [&clip] (const engine::RecordingTake& take) { return take.clipId == clip.id; }))
                return false;
        }
        for (const engine::EntityId clipId : neighbours)
        {
            const auto it = std::find_if (project.clips.begin(), project.clips.end(),
                                          [clipId] (const engine::Clip& c) { return c.id == clipId; });
            if (it == project.clips.end())
                continue;
            const engine::Clip n = *it;
            const engine::Tick nStart = n.timelineStart;
            const engine::Tick nEnd = n.timelineStart + n.timelineLength;
            if (nEnd <= start || nStart >= end)
                continue;   // no overlap
            if (nStart >= start && nEnd <= end)
            {
                if (! undo.apply (project, engine::ProjectEditCommand::deleteClip (clipId)).applied())
                    return false;
                if (copiedGroup != nullptr) std::erase (*copiedGroup, clipId);
                continue;
            }
            if (nStart < start && nEnd > end)
            {
                // Spans the placed clip: keep the head, add the tail as a new clip.
                const auto head = noOverlapFragment (n, start - nStart, true);
                auto tail = noOverlapFragment (n, end - nStart, false);
                if (! head || ! tail)
                    return false;
                tail->id = allocateSessionEntityId (0xC6u, project);
                tail->fadeIn = 0;
                if (! undo.apply (project, engine::ProjectEditCommand::trimClip (
                        clipId, head->timelineStart, head->timelineLength, head->srcOffset, head->srcLen)).applied()
                    || ! undo.apply (project, engine::ProjectEditCommand::addClip (*tail)).applied())
                    return false;
                if (copiedGroup != nullptr && std::find (copiedGroup->begin(), copiedGroup->end(), clipId) != copiedGroup->end())
                    copiedGroup->push_back (tail->id);
                continue;
            }
            if (nStart < start)
            {
                // Overlaps at its tail: keep the head.
                const auto head = noOverlapFragment (n, start - nStart, true);
                if (! head)
                    return false;
                if (! undo.apply (project, engine::ProjectEditCommand::trimClip (
                        clipId, head->timelineStart, head->timelineLength, head->srcOffset, head->srcLen)).applied())
                    return false;
                continue;
            }
            // Overlaps at its head: keep the tail.
            const auto tail = noOverlapFragment (n, end - nStart, false);
            if (! tail)
                return false;
            if (! undo.apply (project, engine::ProjectEditCommand::trimClip (
                    clipId, tail->timelineStart, tail->timelineLength, tail->srcOffset, tail->srcLen)).applied())
                return false;
        }
        return true;
    }

    // Shuffle only: after `removed` (start, length, track) is gone, later clips on the track close up.
    [[nodiscard]] bool applyEditModeAfterRemoval (engine::Project& project, engine::ProjectUndoStack& undo,
                                                  engine::EntityId trackId, engine::Tick removedStart, engine::Tick removedLength)
    {
        if (context_.editMode != UiEditMode::Shuffle || removedLength <= 0)
            return true;
        std::vector<engine::EntityId> later;
        for (const engine::Clip& clip : project.clips)
            if (clip.trackId == trackId && clip.timelineStart >= removedStart)
                later.push_back (clip.id);
        for (const engine::EntityId clipId : later)
        {
            const auto it = std::find_if (project.clips.begin(), project.clips.end(),
                                          [clipId] (const engine::Clip& c) { return c.id == clipId; });
            if (it == project.clips.end())
                continue;
            const engine::Tick target = std::max<engine::Tick> (0, it->timelineStart - removedLength);
            if (! undo.apply (project, engine::ProjectEditCommand::moveClip (clipId, target)).applied())
                return false;
        }
        return true;
    }

    // G2.5: the Time selection as an edit object. One law splits every audio clip crossing the
    // range's edges (on all tracks); the range verbs build on it: Copy gathers the fragments
    // inside the range into a track-keeping clipboard without touching the project, Cut / Delete
    // / Silence split at the edges and remove the inside (one undo step). MIDI clips are left
    // alone (recorded: the piano-roll item owns MIDI range edits).
    [[nodiscard]] std::vector<engine::EntityId> clipsInsideRange (const engine::Project& project,
                                                                  engine::Tick start, engine::Tick end) const
    {
        std::vector<engine::EntityId> inside;
        for (const engine::Clip& clip : project.clips)
            if (clip.timelineStart >= start && clip.timelineStart + clip.timelineLength <= end
                && clip.timelineLength > 0)
                inside.push_back (clip.id);
        return inside;
    }

    // Splits every audio clip that strictly contains `tick`; returns false on a refused edit.
    [[nodiscard]] bool splitAllClipsAt (engine::Project& project, engine::ProjectUndoStack& undo, engine::Tick tick)
    {
        std::vector<engine::EntityId> crossing;
        for (const engine::Clip& clip : project.clips)
            if (tick > clip.timelineStart && tick < clip.timelineStart + clip.timelineLength)
                crossing.push_back (clip.id);
        for (const engine::EntityId clipId : crossing)
        {
            const auto it = std::find_if (project.clips.begin(), project.clips.end(),
                                          [clipId] (const engine::Clip& c) { return c.id == clipId; });
            if (it == project.clips.end())
                return false;
            const engine::Tick leftTimelineLength = tick - it->timelineStart;
            const std::optional<std::uint64_t> leftSourceLength = sourceLengthForSplit (*it, leftTimelineLength);
            if (! leftSourceLength)
                return false;
            const engine::EntityId rightClipId = allocateSessionEntityId (0xC5u, project);
            const engine::ProjectEditApplyResult applied = undo.apply (
                project, engine::ProjectEditCommand::splitClip (clipId, rightClipId, leftTimelineLength, *leftSourceLength));
            if (! applied.applied())
                return false;
        }
        return true;
    }

    [[nodiscard]] UiActionDispatchResult splitAtTimelineRangeEdges (UiActionId id, UiActionState state)
    {
        if (timelineRangeStartFrame_ < 0 || timelineRangeEndFrame_ <= timelineRangeStartFrame_)
            return { id, { false, "no Time selection" }, false };
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        if (! splitAllClipsAt (nextProject, nextUndo, static_cast<engine::Tick> (timelineRangeStartFrame_))
            || ! splitAllClipsAt (nextProject, nextUndo, static_cast<engine::Tick> (timelineRangeEndFrame_)))
            return { id, { false, "split refused inside the selection" }, false };
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    [[nodiscard]] UiActionDispatchResult editTimelineRange (UiActionId id, UiActionState state, bool toClipboard, bool remove)
    {
        if (timelineRangeStartFrame_ < 0 || timelineRangeEndFrame_ <= timelineRangeStartFrame_)
            return { id, { false, "no Time selection" }, false };
        const auto start = static_cast<engine::Tick> (timelineRangeStartFrame_);
        const auto end = static_cast<engine::Tick> (timelineRangeEndFrame_);
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup())
            return { id, state, false };
        if (! splitAllClipsAt (nextProject, nextUndo, start) || ! splitAllClipsAt (nextProject, nextUndo, end))
            return { id, { false, "split refused inside the selection" }, false };
        const std::vector<engine::EntityId> inside = clipsInsideRange (nextProject, start, end);
        UiClipClipboard clipboard;
        if (toClipboard)
        {
            clipboard.keepTracks = true;
            for (const engine::EntityId clipId : inside)
                if (const auto it = std::find_if (nextProject.clips.begin(), nextProject.clips.end(),
                                                  [clipId] (const engine::Clip& c) { return c.id == clipId; });
                    it != nextProject.clips.end())
                {
                    UiClipClipboardEntry entry;
                    const auto status = clipboardEntryForClip (*it, TimelineFramePoint::exact (start), entry);
                    if (status != TimelineCoordinateStatus::Ok) return timelineCoordinateRefusal (status, id);
                    clipboard.clips.push_back (std::move (entry));
                }
            if (clipboard.clips.empty())
                return { id, { false, "nothing inside the selection" }, false };
        }
        if (! remove)
        {
            if (toClipboard) { clipClipboard_ = std::move (clipboard); context_.clipboardHasClip = true; }
            ++context_.commandDispatchCount;   // Copy: the project is untouched (the splits were a scratch copy)
            return { id, state, true };
        }
        for (const engine::EntityId clipId : inside)
        {
            const auto it = std::find_if (nextProject.clips.begin(), nextProject.clips.end(),
                                          [clipId] (const engine::Clip& c) { return c.id == clipId; });
            if (it == nextProject.clips.end())
                continue;
            const engine::EntityId trackId = it->trackId;
            const engine::Tick removedStart = it->timelineStart;
            const engine::Tick removedLength = it->timelineLength;
            const engine::ProjectEditApplyResult applied = nextUndo.apply (nextProject, engine::ProjectEditCommand::deleteClip (clipId));
            if (! applied.applied())
                return { id, { false, "delete refused inside the selection" }, false };
            // G2.6: Delete closes up in Shuffle; Silence keeps the time (the two verbs part here).
            if (id == UiActionId::TimelineRangeDelete || id == UiActionId::TimelineRangeCut)
                if (! applyEditModeAfterRemoval (nextProject, nextUndo, trackId, removedStart, removedLength))
                    return { id, { false, "edit mode refused the delete" }, false };
        }
        if (! nextUndo.endTransactionGroup())
            return { id, state, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };
        if (toClipboard) { clipClipboard_ = std::move (clipboard); context_.clipboardHasClip = true; }
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    // Shift+F: from the playhead (or the selection's start) to the project's end, every track;
    // the clips that begin inside it become the object selection too.
    [[nodiscard]] UiActionDispatchResult selectAllFollowing (UiActionId id, UiActionState state)
    {
        const std::int64_t from = timelineRangeStartFrame_ >= 0 ? timelineRangeStartFrame_
                                                                 : std::max<std::int64_t> (0, context_.playheadFrame);
        std::int64_t end = from;
        for (const engine::Clip& clip : project_.clips)
            end = std::max<std::int64_t> (end, clip.timelineStart + clip.timelineLength);
        for (const engine::MidiClip& clip : project_.midiClips)
            end = std::max<std::int64_t> (end, clip.timelineStart + clip.timelineLength);
        if (end <= from)
            return { id, { false, "nothing follows the playhead" }, false };
        if (! setTimelineRangeSelection (from, end))
            return { id, state, false };
        std::vector<engine::EntityId> following;
        for (const engine::Clip& clip : project_.clips)
            if (clip.timelineStart >= from)
                following.push_back (clip.id);
        (void) selectTimelineClips (std::span<const engine::EntityId> (following.data(), following.size()));
        ++context_.commandDispatchCount;
        return { id, state, true };
    }

    UiActionDispatchResult convertTimelineRangeToLoop (UiActionId id, UiActionState state)
    {
        if (playback_ == nullptr
            || timelineRangeStartFrame_ < 0
            || timelineRangeEndFrame_ <= timelineRangeStartFrame_)
            return { id, { false, "no ruler range selection" }, false };

        if (! playback_->setLoop (timelineRangeStartFrame_, timelineRangeEndFrame_))
            return { id, { false, "loop region rejected" }, false };

        drainTransport (*playback_);
        syncContextFromPlayback();
        context_.loopEnabled = true;
        if (! persistLoopRegionFromPlayback())
            return { id, { false, "loop region did not persist" }, false };
        ++context_.commandDispatchCount;
        return { id, state, true };
    }

    UiActionDispatchResult recallLocatePoint (UiActionId id, UiActionState state)
    {
        const int index = recallLocatePointIndex (id);
        if (index < 0)
            return { id, { false, "unknown locate point" }, false };

        const std::optional<engine::Tick>& point = project_.locatePoints[static_cast<std::size_t> (index)];
        if (! point.has_value())
            return { id, state, false };

        return locatePlaybackAbsolute (id, *point);
    }

    UiActionDispatchResult locateAdjacentTimelineMarker (UiActionId id, bool next)
    {
        const std::int64_t currentFrame = std::max<std::int64_t> (0, context_.playheadFrame);
        if (next)
        {
            for (const engine::Marker& marker : project_.markers)
                if (marker.tick > currentFrame)
                    return locatePlaybackAbsolute (id, marker.tick);
        }
        else
        {
            for (auto marker = project_.markers.rbegin(); marker != project_.markers.rend(); ++marker)
                if (marker->tick < currentFrame)
                    return locatePlaybackAbsolute (id, marker->tick);
        }

        return { id, { false, next ? "no next marker" : "no previous marker" }, false };
    }

    UiActionDispatchResult locatePlaybackAbsolute (UiActionId id, std::int64_t targetFrame)
    {
        UiActionDispatchResult result = dispatchTransport (id, [this, targetFrame] {
            return playback_ != nullptr && postLocateStartingListen (targetFrame);
        });
        if (result.dispatched)
        {
            context_.lastLocateFrame = context_.playheadFrame;
            ++pianoLocateGeneration_;
        }
        return result;
    }

    [[nodiscard]] std::int64_t snapFramesForUnit (UiSnapUnit unit) const noexcept
    {
        const double quarterNoteFrames = headQuarterNoteFrames();
        double gridFrames = headMeterBeatFrames();
        if (unit == UiSnapUnit::Bar)
            gridFrames = headBarFramesExact();
        else if (unit == UiSnapUnit::Sixteenth)
            gridFrames = quarterNoteFrames / 4.0;

        return std::max<std::int64_t> (1, static_cast<std::int64_t> (gridFrames + 0.5));
    }

    [[nodiscard]] double headQuarterNoteFrames() const noexcept
    {
        const double sampleRateHz = project_.sampleRate.isValid() ? project_.sampleRate.hz : 48000.0;
        const double bpm = ! project_.tempoMap.empty() ? project_.tempoMap.front().bpm : 120.0;
        return sampleRateHz * 60.0 / std::clamp (bpm, 20.0, 400.0);
    }

    [[nodiscard]] double headMeterBeatFrames() const noexcept
    {
        const double denominator = ! project_.meterMap.empty()
            ? static_cast<double> (project_.meterMap.front().denominator)
            : 4.0;
        return headQuarterNoteFrames() * 4.0 / std::clamp (denominator, 1.0, 64.0);
    }

    [[nodiscard]] double headBarFramesExact() const noexcept
    {
        const double numerator = ! project_.meterMap.empty()
            ? static_cast<double> (project_.meterMap.front().numerator)
            : 4.0;
        return headMeterBeatFrames() * std::clamp (numerator, 1.0, 32.0);
    }

    [[nodiscard]] std::int64_t headBarFrames() const noexcept
    {
        return std::max<std::int64_t> (
            1, static_cast<std::int64_t> (headBarFramesExact() + 0.5));
    }

    [[nodiscard]] std::shared_ptr<engine::CapturedCountIn> prepareRecordingCountIn()
    {
        if (playback_ == nullptr) return {};
        syncContextFromPlayback();
        std::shared_ptr<engine::CapturedCountIn> prepared;
        const auto status = playback_->prepareCountIn (context_.playheadFrame, prepared);
        if (status != engine::TimeLookupStatus::Ok)
            reportStatus ("Count-in unavailable: musical timing cannot be represented", true);
        return prepared;
    }

    void detachRecordingCountIn()
    {
        auto previous = playback_ != nullptr ? playback_->setCountIn ({}) : nullptr;
        if (recordCountIn_ != nullptr) previous = std::move (recordCountIn_);
        if (previous != nullptr)
            retiredCountIns_.push_back ({ std::move (previous), deviceBlocksStarted_.load (std::memory_order_acquire) });
    }

    [[nodiscard]] bool beginRecordingCountIn (std::shared_ptr<engine::CapturedCountIn> prepared,
                                               bool deterministic, std::size_t captureSlots = 0)
    {
        if (playback_ == nullptr || prepared == nullptr || prepared->openingFrame() <= context_.playheadFrame
            || ! playback_->canQueuePlay())
            return false;
        detachRecordingCountIn();
        recordCountInEndFrame_ = prepared->openingFrame();
        recordCountIn_ = std::move (prepared);
        (void) playback_->setCountIn (recordCountIn_);
        deterministicRecordCountInPending_ = deterministic;
        context_.recordCountInActive = true;
        context_.isRecording = false;
        applyMetronomeToPlayback();
        if (captureSlots != 0)
        {
            captureSlotCount_.store (captureSlots, std::memory_order_release);
            captureActive_.store (true, std::memory_order_release);
        }
        if (! postPlayStartingListen())
        {
            captureActive_.store (false, std::memory_order_release);
            detachRecordingCountIn();
            context_.recordCountInActive = false;
            deterministicRecordCountInPending_ = false;
            return false;
        }
        drainTransport (*playback_);
        syncContextFromPlayback();
        return true;
    }

    void cancelRecordingCountIn()
    {
        detachRecordingCountIn();
        captureActive_.store (false, std::memory_order_release);
        drainRealRecordingCapture();
        for (CaptureSlot& slot : captureSlots_)
        {
            slot.interleaved.clear();
            slot.loopTakes.clear();
            slot.timelineStartFrame = -1;
        }
        context_.recordCountInActive = false;
        deterministicRecordCountInPending_ = false;
        if (playback_ != nullptr)
        {
            (void) stopPlaybackAtConfiguredPosition();
            drainTransport (*playback_);
            syncContextFromPlayback();
        }
        context_.isRecording = false;
        applyMetronomeToPlayback();
    }

    // ADR-0053: every play and locate a person starts goes through these two, so the live loudness measurement
    // restarts BEFORE the command is posted — a stopped engine writes nothing, so after a play every block in the
    // ring is the new listen's; after a locate while playing, at most the one device block already in flight is
    // not. An engine swap's transport restore and the return-to-start on Stop call the engine directly: neither
    // is a new listen.
    [[nodiscard]] bool postPlayStartingListen()
    {
        if (! playback_->isPlaying())
        {
            restartLiveLoudness();
            stopAudition();   // ADR-0056: Play and Record stop an audition
        }
        return playback_->play();
    }

    [[nodiscard]] bool postLocateStartingListen (std::int64_t timelineFrame)
    {
        if (playback_->isPlaying())
            restartLiveLoudness();
        return playback_->locate (timelineFrame);
    }

    void restartLiveLoudness()
    {
        loudnessTap_.drain (loudnessScratch_, [] (const float*, std::size_t, std::size_t, double) {});
        if (liveLoudness_.ready())
            (void) liveLoudness_.reset (liveLoudness_.channels(), liveLoudness_.sampleRate());
        liveLoudnessOverflowMark_ = loudnessTap_.overflowCount();
        liveLoudnessReadout_ = {};
    }

    // ADR-0053: integrated LUFS since the reset and the maximum true peak over the channels; "valid" only once the
    // meter reports finite values; "approximate" when the ring dropped a block since the reset.
    [[nodiscard]] UiMixerLoudnessReadout readLiveLoudness() const
    {
        UiMixerLoudnessReadout readout;
        const analysis::LoudnessResult measured = liveLoudness_.metrics();
        if (measured.status != analysis::LoudnessStatus::Ok)
            return readout;

        const analysis::LoudnessMetrics& metrics = measured.metrics;
        readout.integratedLufs = metrics.integratedLufs;
        readout.momentaryLufs = metrics.momentaryLufs;
        readout.shortTermLufs = metrics.shortTermLufs;
        readout.loudnessRangeLu = metrics.loudnessRangeLu;
        readout.truePeakDbtp = metrics.truePeakDbtp[0];
        for (std::uint32_t channel = 1; channel < liveLoudness_.channels(); ++channel)
            readout.truePeakDbtp = std::max (readout.truePeakDbtp, metrics.truePeakDbtp[channel]);
        readout.valid = std::isfinite (readout.integratedLufs) && std::isfinite (readout.truePeakDbtp);
        readout.approximate = readout.valid && loudnessTap_.overflowCount() != liveLoudnessOverflowMark_;
        return readout;
    }

    void syncContextFromPlayback() noexcept
    {
        if (playback_ == nullptr)
            return;

        context_.isPlaying = playback_->isPlaying();
        context_.loopEnabled = playback_->loopEnabled();
        context_.playheadFrame = playback_->playheadFrame();
        context_.shuttlePlaybackRate = playback_->playbackRate();
    }

    void resetContextForFreshPlayback (bool preserveCountIn = false) noexcept
    {
        context_.isPlaying = false;
        context_.loopEnabled = false;
        context_.playheadFrame = 0;
        context_.playbackStartFrame = 0;
        context_.lastLocateFrame = 0;
        if (! preserveCountIn)
        {
            context_.recordCountInActive = false;
            recordCountInEndFrame_ = 0;
            deterministicRecordCountInPending_ = false;
        }
        context_.shuttlePlaybackRate = 1;
    }

    // R2: an edit must not stop the music. The live transport is captured before an edit
    // adoption replaces the PlaybackEngine and restored onto the new engine through its own
    // command queue — the same post→drain→sync flow every transport verb uses. Project
    // open/reopen, the record commit, and import keep the fresh reset.
    struct TransportAdoptionSnapshot
    {
        bool valid = false;
        bool playing = false;
        bool loop = false;
        std::int64_t playheadFrame = 0;
        std::int64_t loopStartFrame = 0;
        std::int64_t loopEndFrame = 0;
        int playbackRate = 1;
        std::int64_t playbackStartFrame = 0;
        std::int64_t lastLocateFrame = 0;
    };

    [[nodiscard]] TransportAdoptionSnapshot captureTransportForAdoption() const noexcept
    {
        TransportAdoptionSnapshot snapshot;
        if (playback_ == nullptr)
            return snapshot;

        snapshot.valid = true;
        snapshot.playing = playback_->isPlaying();
        snapshot.loop = playback_->loopEnabled();
        snapshot.playheadFrame = playback_->playheadFrame();
        snapshot.loopStartFrame = playback_->loopStartFrame();
        snapshot.loopEndFrame = playback_->loopEndFrame();
        snapshot.playbackRate = playback_->playbackRate();
        snapshot.playbackStartFrame = context_.playbackStartFrame;
        snapshot.lastLocateFrame = context_.lastLocateFrame;
        return snapshot;
    }

    void restoreTransportAfterAdoption (const TransportAdoptionSnapshot& snapshot) noexcept
    {
        if (! snapshot.valid || playback_ == nullptr)
            return;

        // Each restore rides the transport's own legality rules: a loop or position the new
        // engine refuses is dropped honestly, never clamped here.
        if (snapshot.loop)
            (void) playback_->setLoop (snapshot.loopStartFrame, snapshot.loopEndFrame);
        if (snapshot.playheadFrame > 0)
            (void) playback_->locate (snapshot.playheadFrame);
        if (snapshot.playbackRate != 1)
            (void) playback_->setPlaybackRate (snapshot.playbackRate);
        if (snapshot.playing)
            (void) playback_->play();

        drainTransport (*playback_);
        syncContextFromPlayback();
        context_.playbackStartFrame = snapshot.playbackStartFrame;
        context_.lastLocateFrame = snapshot.lastLocateFrame;
    }

    std::vector<engine::StretchedOwnership> readyFixedStretches (const engine::Project& projected) const
    {
        std::vector<engine::StretchedOwnership> ready;
        for (const auto& clip : projected.clips)
            if (clip.timeBase == engine::TimeBase::SampleLocked && clip.stretchFactor != 1.0f)
                if (const auto* cached = findCachedStretch (projected, clip)) ready.push_back (*cached);
        return ready;
    }

#if defined (YESDAW_LISTENING_BUILD)
    void accountListeningBuffers (std::uint64_t& remaining)
    {
        std::erase_if (listeningBuffers_, [] (const auto& item) { return item.expired(); });
        std::set<const engine::AssetSamples*> counted;
        const auto debit = [&] (const std::shared_ptr<const engine::AssetSamples>& pcm) {
            if (pcm && counted.insert (pcm.get()).second)
                remaining -= std::min<std::uint64_t> (remaining, pcm->interleaved.capacity() * sizeof (float));
        };
        for (const auto& item : listeningBuffers_) debit (item.lock());
        for (const auto& item : stretchedSamplesCache_) debit (item.ownership.samples);
        const std::lock_guard<std::mutex> lock (rateMatchedViewsMutex_);
        for (const auto& item : rateMatchedViews_) debit (item.view);
    }
    std::vector<std::weak_ptr<const engine::AssetSamples>> listeningBuffers_;
#endif

    [[nodiscard]] std::shared_ptr<const engine::ListeningClipOwners> readyListeningClips (const engine::Project& candidate) const
    {
        if (!listeningClips_) return {};
        for (const auto& clip : candidate.clips)
        {
            if (clip.timeBase != engine::TimeBase::TempoLocked) continue;
            const auto* asset = candidate.findAsset (clip.assetId);
            const auto entry = std::find_if (listeningClips_->begin(), listeningClips_->end(),
                [&] (const auto& item) { return item.clip().id == clip.id; });
            if (entry == listeningClips_->end() || !asset || *asset != entry->asset()
                || clip.assetId != entry->asset().id || clip.srcOffset != entry->clip().srcOffset
                || clip.srcLen != entry->clip().srcLen) return {};
            const auto decoded = std::find_if (decodedAssets_.begin(), decodedAssets_.end(),
                [&] (const auto& item) { return item.assetId == clip.assetId; });
            if (decoded == decodedAssets_.end()
                || !engine::musical_audio_detail::sameOwner (decoded->samples, entry->request()->originalOwner()))
                return {};
        }
        return listeningClips_;
    }

    [[nodiscard]] engine::OfflineRenderOptions playbackBaseBuildOptions() const
    {
        engine::OfflineRenderOptions options;
        options.maxBlockSize = playbackMaxBlockSize_;
        options.midiInput = &midiInput_;   // G3.10: every live engine drains the one device lane
        options.loudnessTap = &loudnessTap_;   // ADR-0053: and feeds the one live loudness ring
        return options;
    }

    [[nodiscard]] engine::OfflineRenderOptions playbackBuildOptions (const engine::Project* forProject = nullptr) const
    {
        auto options = playbackBaseBuildOptions();
        // G0.5: every engine build references the model's shared per-asset storage by asset id,
        // so the live placement lane's schedules can keep it alive without copying.
        pruneRateMatchedViews();   // ADR-0055: a view goes with its Asset
        options.assetOwners = makeDecodedOwners (decodedAssets_);
        std::optional<engine::Project> engineStorage;   // ADR-0055: stretch from the views, in view frames
        options.listeningClips = readyListeningClips (forProject != nullptr ? *forProject : project_);
        if (listeningClips_)
        {
            options.stretchOwners = readyFixedStretches (engineProjectFor (forProject != nullptr ? *forProject : project_, engineStorage));
            return options;
        }
        options.stretchOwners = refreshStretchOwners (engineProjectFor (forProject != nullptr ? *forProject : project_, engineStorage), options.assetOwners);
        return options;
    }

    [[nodiscard]] const engine::StretchedOwnership* findCachedStretch (
        const engine::Project& project, const engine::Clip& clip) const noexcept
    {
        const auto* asset = project.findAsset (clip.assetId);
        if (asset == nullptr)
            return nullptr;
        const auto* decoded = findDecodedAsset (clip.assetId);
        if (decoded == nullptr)
            return nullptr;
        for (const auto& cached : stretchedSamplesCache_)
        {
            const auto& key = cached.key;
            const auto& ownership = cached.ownership;
            if (key.attachGeneration == attachGeneration_ && key.projectId == project.id
                && key.trackId == clip.trackId && key.contentHash == asset->contentHash
                && key.source == decoded->samples && key.sourceRateHz == decoded->sampleRate.hz
                && key.viewRateHz == project.sampleRate.hz && key.channels == asset->channels
                && ownership.samples != nullptr && ownership.clipId == clip.id && ownership.assetId == clip.assetId
                && ownership.srcOffset == clip.srcOffset && ownership.srcLen == clip.srcLen
                && ownership.stretchFactor == clip.stretchFactor
                && ownership.samples->channels == static_cast<int> (asset->channels))
                return &ownership;
        }
        return nullptr;
    }

    void cachePreparedStretch (app::StretchPreparationKey key, engine::StretchedOwnership ownership) const
    {
        const auto clipId = ownership.clipId;
        std::erase_if (stretchedSamplesCache_, [&] (const auto& cached) {
            return cached.ownership.clipId == clipId && cached.key.source == key.source
                && cached.ownership.srcOffset == ownership.srcOffset && cached.ownership.srcLen == ownership.srcLen
                && cached.ownership.stretchFactor == ownership.stretchFactor;
        });
        stretchedSamplesCache_.push_back ({ std::move (key), std::move (ownership) });
        std::size_t count = static_cast<std::size_t> (std::count_if (
            stretchedSamplesCache_.begin(), stretchedSamplesCache_.end(),
            [&] (const auto& cached) { return cached.ownership.clipId == clipId; }));
        while (count > 2)
        {
            const auto* committed = findClip (clipId);
            const auto window = committed != nullptr ? stretchViewWindow (*committed) : engine::ViewWindow {};
            auto oldest = std::find_if (stretchedSamplesCache_.begin(), stretchedSamplesCache_.end(),
                [&] (const auto& cached) {
                    const auto& item = cached.ownership;
                    const bool current = committed != nullptr && item.srcOffset == window.srcOffset
                        && item.srcLen == window.srcLen && item.stretchFactor == committed->stretchFactor;
                    return item.clipId == clipId && ! current;
                });
            if (oldest == stretchedSamplesCache_.end())
                oldest = std::find_if (stretchedSamplesCache_.begin(), stretchedSamplesCache_.end(),
                    [&] (const auto& cached) { return cached.ownership.clipId == clipId; });
            stretchedSamplesCache_.erase (oldest);
            --count;
        }
    }

    // Keep two recent prepared variants per Clip for immediate undo/redo, rather than pruning
    // the previous factor on every build. Older history and other edits retain existing synchronous
    // preparation. Interactive stretch completion preflights this cache before calling the compiler.
    std::vector<engine::StretchedOwnership> refreshStretchOwners (const engine::Project& project,
                                                                  const std::vector<engine::AssetOwnership>& owners) const
    {
        std::erase_if (stretchedSamplesCache_, [&] (const auto& cached) {
            return cached.key.attachGeneration != attachGeneration_ || cached.key.projectId != project.id
                || project.findAsset (cached.ownership.assetId) == nullptr
                || std::none_of (project.clips.begin(), project.clips.end(), [&] (const auto& clip) {
                    return clip.id == cached.ownership.clipId;
                })
                || std::none_of (decodedAssets_.begin(), decodedAssets_.end(), [&] (const auto& decoded) {
                    return decoded.assetId == cached.ownership.assetId && decoded.samples == cached.key.source;
                });
        });
        std::vector<engine::StretchedOwnership> next;
        for (const engine::Clip& clip : project.clips)
        {
            if (clip.muted || clip.stretchFactor == 1.0f || ! engine::detail::clipStretchIsStorageSafe (clip.stretchFactor))
                continue;
            const engine::Asset* const asset = project.findAsset (clip.assetId);
            if (asset == nullptr || clip.srcOffset > asset->frames || clip.srcLen > asset->frames - clip.srcOffset)
                continue;
            std::shared_ptr<const engine::AssetSamples> owner;
            for (const engine::AssetOwnership& ownership : owners)
                if (ownership.assetId == asset->id && ownership.samples != nullptr
                    && ownership.samples->frames >= asset->frames
                    && ownership.samples->channels == static_cast<int> (asset->channels))
                    owner = ownership.samples;
            if (owner == nullptr)
                continue;
            if (const auto* cached = findCachedStretch (project, clip))
            {
                next.push_back (*cached);
                continue;
            }
            const std::size_t first = static_cast<std::size_t> (clip.srcOffset) * static_cast<std::size_t> (owner->channels);
            const std::size_t count = static_cast<std::size_t> (clip.srcLen) * static_cast<std::size_t> (owner->channels);
            engine::PreparedTimeStretch prepared = engine::prepareTimeStretch (
                std::span<const float> (owner->interleaved.data() + first, count),
                static_cast<std::uint32_t> (owner->channels), project.sampleRate.hz,
                static_cast<double> (clip.stretchFactor));
            if (! prepared.ok())
                continue;
            auto samples = std::make_shared<engine::AssetSamples>();
            samples->channels = owner->channels;
            samples->frames = prepared.outputFrames;
            samples->interleaved = std::move (prepared.interleavedSamples);
            next.push_back ({ clip.id, asset->id, clip.srcOffset, clip.srcLen, clip.stretchFactor, samples });
            if (const auto* decoded = findDecodedAsset (clip.assetId))
            {
                app::StretchPreparationKey key;
                key.attachGeneration = attachGeneration_;
                key.projectId = project.id;
                key.trackId = clip.trackId;
                key.contentHash = asset->contentHash;
                key.source = decoded->samples;
                key.sourceRateHz = decoded->sampleRate.hz;
                key.viewRateHz = project.sampleRate.hz;
                key.channels = asset->channels;
                cachePreparedStretch (std::move (key), next.back());
            }
        }
        return next;
    }

    void replacePlayback (std::unique_ptr<engine::PlaybackEngine> replacement, bool preserveCountIn = false)
    {
        if (! preserveCountIn)
        {
            if (recordCountIn_ != nullptr) captureActive_.store (false, std::memory_order_release);
            detachRecordingCountIn();
        }
        if (replacement != nullptr && preserveCountIn)
            (void) replacement->setCountIn (recordCountIn_);
        ++playbackReplaceCount_;   // R12: every engine swap counts — the live lane must not take this path

        // G0.3: publish the complete new engine in one atomic store (no silent gap), retire the
        // old one for the janitor instead of destroying it under a running callback.
        std::unique_ptr<engine::PlaybackEngine> retired = std::move (playback_);
        playback_ = std::move (replacement);
        liveMidiNoteBounds_.clear();
        observedMidiScheduleRejects_ = 0;
        observedMetronomeFailure_ = engine::TimeLookupStatus::Ok;
        applyMetronomeToPlayback();
        audioPlayback_.store (playback_.get(), std::memory_order_release);
        if (retired != nullptr)
            retiredPlayback_.push_back ({ std::move (retired),
                                          deviceBlocksStarted_.load (std::memory_order_acquire) });
        reclaimRetiredAudioObjects();
    }

    void applyMetronomeToPlayback()
    {
        if (playback_ == nullptr)
            return;

        if (playback_->setMetronomeEnabled (context_.metronomeEnabled)
            != engine::TimeLookupStatus::Ok)
            reportStatus ("Metronome unavailable: musical timing cannot be represented", true);
    }

    static void zeroAudioOutputs (float* const* outputChannels,
                                  int numOutputChannels,
                                  int numFrames) noexcept YESDAW_RT_HOT
    {
        if (outputChannels == nullptr || numOutputChannels <= 0 || numFrames <= 0)
            return;

        for (int channel = 0; channel < numOutputChannels; ++channel)
            if (outputChannels[channel] != nullptr)
                std::fill_n (outputChannels[channel], numFrames, 0.0f);
    }

    UiActionRegistry registry_;
    UiActionContext context_;
    // R4: the shared status line (see reportStatus above).
    std::string statusLineText_;
    std::vector<std::string> statusLineParts_;   // ADR-0076: the facts a joined message was made from
    bool statusLineIsError_ = false;
    int statusLineTicksRemaining_ = 0;
    persistence::ProjectBundleDb bundleDb_;
    std::filesystem::path bundlePath_;
    engine::Project project_;
    engine::ProjectUndoStack undo_;
    std::vector<engine::EntityId> selectedTimelineClipIds_;
    engine::EntityId selectedTimelineClipId_;
    engine::EntityId selectedMidiClipId_;
    engine::EntityId selectedMidiNoteId_;
    engine::EntityId lastControlPointId_;   // G3.3: the control lane's last created / moved point
    std::uint32_t quantizeSeed_ = 1;   // G3.4: the humanize seed the next Q uses (advances per humanized apply)
    std::vector<std::int16_t> typedHeldKeys_;   // G3.6: the notes musical typing holds down
    int lastTypedKey_ = -1;                     // G3.6: the probe's record of the last typed note
    std::vector<engine::EntityId> selectedMidiNoteIds_;   // multi-note selection (B34)
    // Edits since the last explicit Save (B37): every project mutation bumps the serial; Save and
    // a fresh bundle attach mark the session clean. Data is never at risk — the bundle persists
    // every edit synchronously — this tracks the user's saved-state intent only.
    std::uint64_t editSerial_ = 0;
    std::uint64_t lastSavedEditSerial_ = 0;
    std::uint64_t lastAutosavedEditSerial_ = 0;   // ADR-0068 §1: the edit the last autosave (or clean point) holds
    int autosaveSkips_ = 0;                       // ticks gated by a pending recovery question
    bool autosaveNotDurable_ = false;             // sticky: a write failed and none has succeeded since
    bool autosaveHeldUnreadable_ = false;         // §5: an asking snapshot this open could not read - held, not replaced
    std::optional<engine::Tick> tempoGestureTick_;   // UI correctness pass 2b: the tempo change an open drag edits
    std::uint64_t attachGeneration_ = 0;          // bumped by every attach
    std::optional<std::uint64_t> dontSaveAttach_; // the attach a Don't Save retired under (its replace still pending)
    std::function<persistence::AutosaveResult()> autosaveWriteOverride_;   // ADR-0068 §2's test seam
    std::uint64_t playbackReplaceCount_ = 0;   // R12: engine rebuild counter (see replacePlayback)
    std::vector<std::pair<engine::EntityId, std::size_t>> liveMidiNoteBounds_;
    std::uint64_t observedMidiScheduleRejects_ = 0;
    MixerTargetSelection selectedMixerTarget_ {};
    UiRecordingDeviceSelection recordingDevice_;
    std::optional<UiRealRecordingDeviceProfile> adoptedRealDevice_;   // G0.4: survives project resets
    std::uint32_t recordingDeviceGenerationCounter_ = 0;               // G0.4: monotonic
    // M11: the ARM SET, in arm order. The FIRST entry is the primary — the one the single-arm
    // context surface (selectedRecordingTrackIndex/Channel) reports, the one the global pick
    // retargets, and the one captured MIDI rides. Empty = nothing armed.
    std::vector<UiRecordingTrackInputSelection> armedTrackInputs_;
    // E29: the picked input (survives arm toggles); the capture base channel is published
    // with the config before captureActive_ so the audio thread never reads a torn pick.
    std::uint16_t pickedInputChannel_ = 0;
    bool pickedInputStereoPair_ = false;
    // E30: each armed pick packed for the audio thread ((base+1) | stereo<<16; 0 = unarmed)
    // and the live input peak source each publishes for that Track's UI meter (M11: one per
    // armed Track, so every armed strip meters its own input).
    // ADR-0067 §5: the peak is a PeakSinceRead source — the max of every block since the last
    // read, silence when no block ran (an un-armed input runs no blocks, so no second writer
    // needs to stamp 0: silence falls out of the source itself).
    std::array<std::atomic<std::uint32_t>, kMaxArmedRecordingTracks> armedPicksPacked_ {};
    std::array<engine::PeakSinceRead, kMaxArmedRecordingTracks> armedInputPeaks_ {};
    // ADR-0067 §5: the one reader per source — the UI tick's meter step fills this cache; the
    // control-thread accessors (inputMeterPeak / inputMeterPeakForTrackIndex) hand out the cached
    // values and never read the source directly.
    std::array<float, kMaxArmedRecordingTracks> cachedArmedInputPeaks_ {};
    std::atomic<std::size_t> armedPickCount_ { 0 };
    // E31: DirectInput monitoring routes the armed picks into the live outputs.
    std::atomic<bool> monitorDirectInput_ { false };
    // ADR-0053: the monitor stage — the target the control thread publishes; the ramp the device thread owns.
    std::atomic<float> monitorTargetGain_ { 1.0f };
    float monitorGain_ = 1.0f;
    float monitorRampTarget_ = 1.0f;
    float monitorRampStep_ = 0.0f;
    int monitorRampFramesLeft_ = 0;
    std::unique_ptr<MonitorChain> monitorChain_;
    std::atomic<MonitorChain*> audioMonitorChain_ { nullptr };
    MonitorChainSignature monitorChainSignature_ {};
    bool monitorChainBuilt_ = false;
    // E32: loop-recording cycle buffers (index = H5 take ordinal - 1) and the session cap.
    static constexpr std::size_t kMaxLoopRecordingTakes = 8;
    struct CaptureLoopTake
    {
        std::int64_t startFrame = -1;
        std::vector<float> samples;
    };
    // E34: notes collected during the live capture session (control thread only) + the
    // audio thread's published device-frame cursor for MIDI stamping.
    std::vector<UiCapturedMidiEvent> capturedMidi_;
    std::atomic<std::int64_t> captureDeviceFramePublished_ { 0 };
    UiRecordedAudioTake lastRecordedAudioTake_;
    // M11: the last committed take for EACH armed Track of the finished session, in arm order.
    std::vector<UiRecordedAudioTake> lastRecordedAudioTakes_;
    UiRecordedAudioTake pendingAudioPlacement_;
    UiRecordedMidiTake lastRecordedMidiTake_;
    UiRecordedMidiTake pendingMidiPlacement_;
    UiRecordingCompSelection recordingCompSelection_;
    std::shared_ptr<engine::CapturedCountIn> recordCountIn_;
    std::int64_t recordCountInEndFrame_ = 0;
    engine::TimeLookupStatus observedMetronomeFailure_ = engine::TimeLookupStatus::Ok;
    bool deterministicRecordCountInPending_ = false;
    UiAutosaveRecoveryPrompt autosaveRecovery_;
    engine::Project autosaveRecoveryProject_;   // the asking autosave, as the question read it (names a refused asset)
    int exportOutcomes_ = 0;                        // SS-6: finished export jobs (any outcome)
    std::uint32_t exportPaceMilliseconds_ = 0;      // SS-6: the drive's pacing seam (0 = off)
    std::filesystem::path lastExportDestination_;   // SS-6: the destination of the job last started
    AutosaveSchedulePolicy autosaveSchedule_ {};
    int autosaveWrites_ = 0;      // SS-6: confirmed writes that were due
    int autosaveFailures_ = 0;
    UiProjectCounts lastAutosaved_ {};
    double autosaveWriteMs_ = 0.0;       // ADR-0069 §4
    double autosaveWriteMsPeak_ = 0.0;
    std::size_t autosaveLinked_ = 0;
    std::size_t autosaveCopied_ = 0;
    struct UiClipClipboardEntry
    {
        engine::Clip source;
        TimelineFrameSpan placementOffset;
    };
    struct UiMidiClipClipboardEntry
    {
        engine::MidiClip clip;
        TimelineFrameSpan placementOffset;
    };
    struct UiClipClipboard
    {
        bool keepTracks = false;
        TimelineFrameSpan sourceBounds;
        std::vector<UiClipClipboardEntry> clips;
        std::vector<UiMidiClipClipboardEntry> midiClips;
        [[nodiscard]] bool empty() const noexcept { return clips.empty() && midiClips.empty(); }
    };
    UiClipClipboard clipClipboard_;
    NoteClipboard noteClipboard_;
    std::filesystem::path sessionStateDirectory_;
    UiPreferences preferences_;   // ADR-0061
    UiPreferencesState preferencesState_ = UiPreferencesState::NotRead;
    std::vector<std::pair<std::string, std::string>> foreignKeymapEntries_;   // bindings of actions this version lacks
    bool migratedKeymap_ = false;
    bool tipsStartDismissed_ = false;   // ADR-0073 §4: the harness's start (see startWithTipsDismissed)
    UiSnapUnit snapUnit_ = UiSnapUnit::Beat;
    UiNudgeUnit nudgeUnit_ = UiNudgeUnit::Grid;   // G1.4
    PianoStepCursor pianoStepCursor_;
    std::uint64_t pianoLocateGeneration_ = 0;
    int repeatPasteCount_ = kDefaultRepeatPasteCount;
    static constexpr const char* kLastProjectRecordFileName = "last-project.txt";
    static constexpr const char* kRecentProjectsRecordFileName = "recent-projects.txt";

    [[nodiscard]] TimelineCoordinateStatus clipboardEntryForClip (const engine::Clip& clip,
        const TimelineFramePoint& anchor, UiClipClipboardEntry& out) const
    {
        TimelineFrameSpan span;
        const auto clock = playback_ != nullptr ? playback_->metronomeClock() : nullptr;
        const auto status = timelineProjectFrameSpan (clock, { clip.timeBase, clip.timelineStart }, clip.timelineLength, span);
        if (status == TimelineCoordinateStatus::Ok) out = { clip, { anchor, span.start } };
        return status;
    }

    [[nodiscard]] TimelineCoordinateStatus makeClipboardForSelection (UiClipClipboard& clipboard) const
    {
        const auto clock = playback_ != nullptr ? playback_->metronomeClock() : nullptr;
        std::optional<TimelineFrameSpan> bounds;
        std::vector<std::pair<engine::EntityId, TimelineFramePoint>> selectedStarts;
        for (const auto clipId : selectedTimelineClipIds_)
        {
            const auto view = timelineEntityView (clipId);
            if (! view.valid) return TimelineCoordinateStatus::InvalidInput;
            TimelineFrameSpan span;
            auto status = timelineProjectFrameSpan (clock, { view.timeBase, view.timelineStart }, view.timelineLength, span);
            if (status != TimelineCoordinateStatus::Ok) return status;
            if (bounds) status = timelineExpandFrameSpan (*bounds, span);
            else bounds = span;
            if (status != TimelineCoordinateStatus::Ok) return status;
            selectedStarts.push_back ({ clipId, span.start });
        }
        if (! bounds) return TimelineCoordinateStatus::InvalidInput;
        clipboard.sourceBounds = *bounds;
        for (const auto& [clipId, start] : selectedStarts)
        {
            if (const auto* clip = findClip (clipId))
            {
                clipboard.clips.push_back ({ *clip, { bounds->start, start } });
            }
            else if (const auto* midiClip = findMidiClip (clipId))
            {
                clipboard.midiClips.push_back ({ *midiClip, { bounds->start, start } });
            }
        }
        return TimelineCoordinateStatus::Ok;
    }

    [[nodiscard]] static bool trackExists (const engine::Project& project, engine::EntityId trackId) noexcept
    {
        return std::any_of (project.tracks.begin(), project.tracks.end(),
                            [trackId] (const engine::Track& t) { return t.id == trackId; });
    }

    [[nodiscard]] UiActionDispatchResult addClipsFromClipboard (UiActionId id,
        const UiActionState& state, const UiClipClipboard& clipboard, engine::EntityId targetTrackId,
        TimelineFramePoint repeatBase, int repeatCount)
    {
        if (clipboard.empty() || repeatCount < 1) return { id, state, false };
        const auto clock = playback_ != nullptr ? playback_->metronomeClock() : nullptr;
        engine::Project nextProject = project_;
        engine::ProjectUndoStack nextUndo = undo_;
        if (! nextUndo.beginTransactionGroup()) return { id, state, false };
        std::vector<engine::EntityId> pastedClipIds;
        const auto count = clipboard.clips.size() + clipboard.midiClips.size();
        if (count > pastedClipIds.max_size() / static_cast<std::size_t> (repeatCount)) return { id, state, false };
        pastedClipIds.reserve (count * static_cast<std::size_t> (repeatCount));
        engine::EntityId copiedAnchor;
        const auto trackFor = [&] (engine::EntityId source) {
            const bool exists = trackExists (nextProject, source);
            return exists && (count > 1u || clipboard.keepTracks) ? source : targetTrackId;
        };
        for (int repeat = 0; repeat < repeatCount; ++repeat)
        {
            std::vector<engine::EntityId> groupClipIds;
            for (const auto& entry : clipboard.clips)
            {
                TimelineFramePoint target;
                auto status = timelineTranslateFramePoint (repeatBase, entry.placementOffset, target);
                if (status != TimelineCoordinateStatus::Ok) return timelineCoordinateRefusal (status, id);
                auto clip = entry.source;
                status = timelineNativeFrameTarget (clock, clip.timeBase, target, clip.timelineStart);
                if (status != TimelineCoordinateStatus::Ok) return timelineCoordinateRefusal (status, id);
                clip.id = allocateSessionEntityId (0xC3u, nextProject);
                clip.trackId = trackFor (entry.source.trackId);
                if (! nextUndo.apply (nextProject, engine::ProjectEditCommand::addClip (clip)).applied()) return { id, state, false };
                groupClipIds.push_back (clip.id);
                if (id != UiActionId::TimelineClipDuplicate && ! applyEditModeAfterPlacement (nextProject, nextUndo, clip.id, &groupClipIds))
                    return { id, { false, "edit mode refused the paste" }, false };
                if (entry.source.id == selectedTimelineClipId_) copiedAnchor = clip.id;
            }
            for (const auto& entry : clipboard.midiClips)
            {
                TimelineFramePoint target;
                auto status = timelineTranslateFramePoint (repeatBase, entry.placementOffset, target);
                if (status != TimelineCoordinateStatus::Ok) return timelineCoordinateRefusal (status, id);
                engine::Tick start = 0;
                status = timelineNativeFrameTarget (clock, entry.clip.timeBase, target, start);
                if (status != TimelineCoordinateStatus::Ok) return timelineCoordinateRefusal (status, id);
                engine::EntityId copiedId;
                if (! appendMidiClipCopy (nextProject, nextUndo, entry.clip, trackFor (entry.clip.trackId), start, copiedId, 0xC4u, 0xB2u))
                    return { id, state, false };
                groupClipIds.push_back (copiedId);
                if (entry.clip.id == selectedTimelineClipId_) copiedAnchor = copiedId;
            }
            std::optional<TimelineFrameSpan> placedBounds;
            for (const auto clipId : groupClipIds)
            {
                TimelineFrameSpan span;
                auto status = TimelineCoordinateStatus::InvalidInput;
                if (const auto* audio = engine::detail::findClip (nextProject, clipId))
                    status = timelineProjectFrameSpan (clock, { audio->timeBase, audio->timelineStart }, audio->timelineLength, span);
                else if (const auto* midi = engine::detail::findMidiClip (nextProject, clipId))
                    status = timelineProjectFrameSpan (clock, { midi->timeBase, midi->timelineStart }, midi->timelineLength, span);
                if (status != TimelineCoordinateStatus::Ok) return timelineCoordinateRefusal (status, id);
                if (placedBounds) status = timelineExpandFrameSpan (*placedBounds, span);
                else placedBounds = span;
                if (status != TimelineCoordinateStatus::Ok) return timelineCoordinateRefusal (status, id);
            }
            if (! placedBounds) return { id, state, false };
            repeatBase = placedBounds->end;
            pastedClipIds.insert (pastedClipIds.end(), groupClipIds.begin(), groupClipIds.end());
        }
        if (! nextUndo.endTransactionGroup()) return { id, state, false };
        if (! adoptEditedProject (std::move (nextProject), std::move (nextUndo)))
            return { id, { false, "timeline edit did not persist" }, false };
        selectedTimelineClipIds_ = std::move (pastedClipIds);
        selectedTimelineClipId_ = id == UiActionId::TimelineClipDuplicate && copiedAnchor.isValid()
            ? copiedAnchor : selectedTimelineClipIds_.back();
        context_.timelineClipSelected = true;
        ++context_.commandDispatchCount;
        ++context_.timelineEditCount;
        return { id, state, true };
    }

    std::shared_ptr<const engine::ListeningClipOwners> listeningClips_;
    std::vector<UiDecodedAsset> decodedAssets_;
    // RT capture session state (P0-1). Config is published before the active flag; the FIFOs are
    // drained on the shell's control timer, never the audio thread.
    // M11: ONE SLOT PER ARMED TRACK. Slot storage is fixed (never allocated while a session is
    // live) and the count is published before captureActive_, so the audio thread can only ever
    // see fully-built slots. Each slot reads its own picked channel window out of the SAME
    // device block, so every armed Track shares one recording window and one latency model.
    struct CaptureSlot
    {
        engine::RecordingChunkFifo fifo;
        engine::RecordingConfig config {};
        int baseChannel = 0;
        engine::EntityId trackId;
        std::uint16_t inputChannel = 0;
        std::uint16_t channels = 0;
        std::int64_t deviceFrameCursor = -1;    // audio-thread-owned while the session is live
        std::int64_t timelineStartFrame = -1;   // control thread (drain onwards)
        std::vector<float> interleaved;
        std::vector<CaptureLoopTake> loopTakes;
    };
    std::array<CaptureSlot, kMaxArmedRecordingTracks> captureSlots_;
    std::atomic<std::size_t> captureSlotCount_ { 0 };
    std::atomic<bool> captureActive_ { false };
    std::vector<engine::DecodedAssetAudio> decodedAssetViews_;
    std::unique_ptr<engine::PlaybackEngine> playback_;
    mutable engine::MidiInputQueue midiInput_;   // G3.10: the device→engine lane; outlives every engine (attached at build)
    // ADR-0053: the live loudness ring every engine feeds (preallocated once, never freed under a callback), the
    // streaming meter the UI tick drains it into, and the readout the header and the mixer paint.
    mutable engine::LoudnessTap loudnessTap_;   // mutable like midiInput_: the const build options hand engines its address
    analysis::LiveLoudnessMeter liveLoudness_;
    std::vector<float> loudnessScratch_;
    std::uint64_t liveLoudnessOverflowMark_ = 0;
    UiMixerLoudnessReadout liveLoudnessReadout_;
    std::atomic<engine::PlaybackEngine*> audioPlayback_ { nullptr };
    int playbackMaxBlockSize_ = 128;
    UiExportBitDepth exportBitDepth_ = UiExportBitDepth::Float32;
    bool exportLoopRangeOnly_ = false;
    bool exportDither_ = true;   // ADR-0058 cp3
    bool exportNormalize_ = false;
    UiExportStems exportStems_ = UiExportStems::MixOnly;
    // Ruler range selection (parity item 25): transient, never persisted; -1 means no range.
    std::int64_t timelineRangeStartFrame_ = -1;
    std::int64_t timelineRangeEndFrame_ = -1;
    // G0.3: retired audio objects awaiting the janitor (see reclaimRetiredAudioObjects), the
    // device-thread block counter the retire law reads, and whether a device callback is live.
    struct RetiredCountIn
    {
        std::shared_ptr<engine::CapturedCountIn> session;
        std::uint64_t retiredAtBlock = 0;
    };
    std::vector<RetiredCountIn> retiredCountIns_;
    struct RetiredPlayback
    {
        std::unique_ptr<engine::PlaybackEngine> engine;
        std::uint64_t retiredAtBlock = 0;
    };
    struct RetiredMonitorChain
    {
        std::unique_ptr<MonitorChain> chain;
        std::uint64_t retiredAtBlock = 0;
    };
    std::vector<RetiredPlayback> retiredPlayback_;
    // ADR-0055: each cross-rate Asset's live-tier rate-matched view, kept beside its decode for engine rebuilds.
    struct OwnedRateMatchedView
    {
        engine::EntityId assetId;
        double assetRateHz = 0.0;
        double projectRateHz = 0.0;
        std::uint64_t frames = 0;
        std::uint16_t channels = 0;
        std::shared_ptr<const engine::AssetSamples> source;
        std::shared_ptr<const engine::AssetSamples> view;

        [[nodiscard]] bool matches (const UiDecodedAsset& asset, double targetRateHz) const noexcept
        {
            return assetId == asset.assetId && assetRateHz == asset.sampleRate.hz
                && projectRateHz == targetRateHz && frames == asset.frames && channels == asset.channels
                && source == asset.samples;
        }
    };
    mutable std::vector<OwnedRateMatchedView> rateMatchedViews_;   // filled from const build reads
    mutable std::mutex rateMatchedViewsMutex_;
    mutable std::uint32_t sessionEntityIdSerial_ = 0;   // mixed into every session id (allocateSessionEntityId)
    std::uint64_t recentAudioRevision_ = 0;              // ADR-0056: bumped when Recent changes
    struct OwnedStretch
    {
        app::StretchPreparationKey key;
        engine::StretchedOwnership ownership;
    };
    mutable std::vector<OwnedStretch> stretchedSamplesCache_;
    std::optional<PendingStretch> pendingStretch_;
    app::StretchPreparationLane stretchLane_;
    std::uint64_t nextStretchRequestId_ = 1;
    std::uint64_t stretchRequestVersion_ = 0;
    std::optional<PendingAudioImport> pendingAudioImport_;
    std::unique_ptr<app::AudioImportJob> audioImportJob_; // active or retiring, bounded to one worker
    std::optional<UiAudioImportCompletion> audioImportCompletion_;
    std::string audioImportProgressShown_;
    std::uint64_t nextAudioImportRequestId_ = 1;
    std::uint64_t audioImportRequestVersion_ = 0;
    std::uint64_t livePlacementEdits_ = 0;
    std::vector<RetiredMonitorChain> retiredMonitorChains_;
    // ADR-0056 cp2: the audition voice the control thread owns, the pointer the device thread reads, the source
    // file it came from, and the stopped voices awaiting the watermark. Like the retired engines and monitor chains,
    // they are destroyed with the model only after the shell has removed the device callback.
    std::unique_ptr<engine::AuditionVoice> auditionVoice_;
    std::atomic<engine::AuditionVoice*> audioAudition_ { nullptr };
    std::filesystem::path auditionSource_;
    struct RetiredAudition
    {
        std::unique_ptr<engine::AuditionVoice> voice;
        std::uint64_t retiredAtBlock = 0;
    };
    std::vector<RetiredAudition> retiredAuditions_;
    // ADR-0058: the running export job (at most one), jobs of a replaced project awaiting their join, the next job id,
    // the last job's outcome (for the synchronous export's result), and the gates' latch.
    std::unique_ptr<app::ExportJob> activeExport_;
    std::vector<std::unique_ptr<app::ExportJob>> retiringExports_;
    std::uint64_t nextExportJobId_ = 1;
    app::ExportJobState lastExportState_ = app::ExportJobState::Succeeded;
    app::ExportFailure lastExportFailure_ = app::ExportFailure::None;
    engine::OfflineRenderLatch* exportLatchForTest_ = nullptr;
    engine::OfflineRenderLatch* exportWriteLatchForTest_ = nullptr;
    std::atomic<std::uint64_t> deviceBlocksStarted_ { 0 };
    bool deviceCallbackLive_ = false;
    WaveformPeakService waveformService_;
};

} // namespace yesdaw::ui
