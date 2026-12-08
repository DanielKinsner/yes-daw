// Control/worker inputs for a proposed Musical tempo edit in the opt-in listening build.
#pragma once

#include "engine/MusicalAudioPrepared.h"

#include <atomic>

namespace yesdaw::app {

inline constexpr std::uint64_t listeningBatchBytes = std::uint64_t { 1 } << 30;

struct MusicalStretchRevision
{
    engine::EntityId projectId;
    std::uint64_t attachGeneration = 0, requestId = 0, requestVersion = 0;

    friend bool operator== (const MusicalStretchRevision&, const MusicalStretchRevision&) = default;
};

struct MusicalStretchInput
{
    engine::Clip clip;
    engine::Asset asset;
    std::shared_ptr<const engine::AssetSamples> original;
    // If present, captured by live-tier lookup for this exact source owner and both rates.
    std::shared_ptr<const engine::AssetSamples> readyView;
};

struct MusicalStretchRequest
{
    MusicalStretchRevision revision;
    engine::SampleRate projectRate;
    std::vector<engine::TempoChange> tempoMap;
    std::vector<MusicalStretchInput> inputs;
    // Available after existing live/retiring owners (including ready views) have been charged.
    std::uint64_t availableBytes = 0;
};

struct MusicalStretchResult
{
    MusicalStretchRevision revision;
    engine::ListeningClipOwners clips;
    std::uint64_t remainingBytes = 0;
};

// The exact same per-clip preparation and remaining-batch debit serve full Open and edit jobs.
// The caller has already charged each distinct cross-rate view against the batch.
inline engine::ListeningPrepareStatus prepareBudgetedListeningClip (
    const MusicalStretchInput& input, const std::shared_ptr<const engine::AssetSamples>& mapped,
    const std::shared_ptr<const engine::MusicalAudioClock>& clock, std::uint64_t& remaining,
    engine::ListeningClipOwners& ready, std::uint64_t work, const std::atomic<bool>* cancel)
{
    using namespace engine;
    if (!mapped || !input.original) return ListeningPrepareStatus::InvalidInput;
    // The batch has already reserved the shared clock. The per-clip planner counts it internally.
    auto allowance = std::min (remaining + clock->reservedBytes(), kMusicalAudioMaxReservedBytes);
    if (mapped != input.original)
    {
        if (mapped->interleaved.capacity() > kMusicalAudioMaxReservedBytes / sizeof (float))
            return ListeningPrepareStatus::ResourceLimit;
        allowance = std::min (allowance, kMusicalAudioMaxReservedBytes
                                          - mapped->interleaved.capacity() * sizeof (float));
    }
    ListeningClipAudio candidate;
    const auto status = prepareListeningClip (input.clip, input.asset, input.original, mapped, clock,
                                               { allowance, work }, candidate, cancel);
    if (status != ListeningPrepareStatus::Ok) return status;
    const auto newBytes = candidate.retainedBytes() - clock->reservedBytes();
    if (newBytes > remaining) return ListeningPrepareStatus::ResourceLimit;
    remaining -= newBytes;
    ready.push_back (std::move (candidate));
    return ListeningPrepareStatus::Ok;
}

// Only the job publishes the completed batch. A refusal or cancellation discards all partial owners.
inline engine::ListeningPrepareStatus prepareMusicalStretchBatch (
    const MusicalStretchRequest& request, MusicalStretchResult& result, const std::atomic<bool>* cancel = nullptr)
try
{
    using namespace engine;
    using Status = ListeningPrepareStatus;
    const auto cancelled = [cancel] { return cancel && cancel->load (std::memory_order_acquire); };
    if (cancelled()) return Status::Cancelled;
    if (!result.clips.empty() || !request.revision.projectId.isValid()
        || request.inputs.empty() || !request.projectRate.isValid())
        return Status::InvalidInput;
    auto remaining = std::min (request.availableBytes, listeningBatchBytes);
    const auto debit = [&](std::uint64_t count, std::size_t size) {
        if (count > remaining / size) return false;
        remaining -= count * size;
        return true;
    };
    if (!debit (request.inputs.capacity(), sizeof (MusicalStretchInput))
        || !debit (request.tempoMap.capacity(), sizeof (TempoChange))
        || !debit (request.inputs.size(), sizeof (ListeningClipAudio)))
        return Status::ResourceLimit;

    std::shared_ptr<const MusicalAudioClock> clock;
    const auto built = MusicalAudioClock::build ({ request.tempoMap.data(), request.tempoMap.size() },
        request.projectRate, { std::min (remaining, kMusicalAudioMaxReservedBytes), kMusicalAudioMaxWorkUnits }, clock);
    if (built == MusicalAudioStatus::ResourceLimit) return Status::ResourceLimit;
    if (built != MusicalAudioStatus::Ok) return Status::GeometryRefused;
    remaining -= clock->reservedBytes();
    MusicalStretchResult batch { request.revision, {}, 0 };
    batch.clips.reserve (request.inputs.size());
    for (const auto& input : request.inputs)
    {
        if (cancelled()) return Status::Cancelled;
        const auto& asset = input.asset;
        if (!asset.isValid() || asset.channels > 2 || !input.clip.sourceWindowFits (asset)
            || !musical_audio_detail::validOwner (input.original, asset.frames, asset.channels))
            return Status::InvalidInput;
        auto work = kMusicalAudioMaxWorkUnits;
        auto view = input.original;
        if (assetNeedsRateMatchedView (asset, request.projectRate))
        {
            view = input.readyView;
            // A view produced on a miss is shared by further windows of the same source.
            if (!view)
                for (const auto& prior : batch.clips)
                    if (prior.asset() == asset && musical_audio_detail::sameOwner (prior.request()->originalOwner(), input.original))
                    {
                        view = prior.request()->mappedOwner();
                        break;
                    }
            if (!view)
            {
                const double frames = static_cast<double> (asset.frames) * request.projectRate.hz / asset.sampleRate.hz;
                if (!std::isfinite (frames) || frames < 0.5 || frames >= 0x1p63) return Status::GeometryRefused;
                const auto count = resampledFrameCount (asset.frames, asset.sampleRate.hz, request.projectRate.hz);
                const auto stride = asset.channels * sizeof (float);
                const auto viewAllowance = std::min (remaining, kMusicalAudioMaxReservedBytes - clock->reservedBytes());
                const auto sumsBytes = asset.channels * sizeof (double);
                if (viewAllowance < sumsBytes || count > (viewAllowance - sumsBytes) / stride
                    || !debit (count, stride))
                    return Status::ResourceLimit;
                // The live sinc filter visits at most this many input samples per output channel.
                const auto spec = resamplerSpecFor (ResampleQuality::LivePlayback);
                const double cutoff = std::min (1.0, request.projectRate.hz / asset.sampleRate.hz) * spec.passband;
                const double taps = std::min (static_cast<double> (asset.frames),
                                              1.0 + std::ceil (2.0 * spec.zeroCrossings / cutoff));
                if (taps > static_cast<double> (work / count / asset.channels)) return Status::ResourceLimit;
                work -= static_cast<std::uint64_t> (taps) * count * asset.channels;
                view = buildRateMatchedSamples (input.original->interleaved, asset.channels, asset.sampleRate.hz,
                                                request.projectRate.hz, ResampleQuality::LivePlayback);
                if (cancelled()) return Status::Cancelled;
            }
        }
        const auto status = prepareBudgetedListeningClip (input, view, clock, remaining, batch.clips, work, cancel);
        if (status != Status::Ok) return status;
    }
    if (cancelled()) return Status::Cancelled;
    batch.remainingBytes = remaining;
    result = std::move (batch);
    return Status::Ok;
}
catch (const std::bad_alloc&) { return engine::ListeningPrepareStatus::ResourceLimit; }
catch (const std::length_error&) { return engine::ListeningPrepareStatus::ResourceLimit; }

} // namespace yesdaw::app
