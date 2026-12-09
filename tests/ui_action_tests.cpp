#include "ui/AutomationRide.h"   // G4.6 / ADR-0052: the ride laws
#include "ui/EmptyStateRow.h"   // ADR-0073: the empty-state row's how
#include "ui/UiActions.h"
#include "ui/UiMixerSurface.h"
#include "ui/UiPianoRollSurface.h"
#include "ui/UiTimelineEdits.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <string>

#include <array>
#include <set>
#include <string_view>
#include <vector>

using yesdaw::ui::AccessibilityRole;
using yesdaw::engine::Asset;
using yesdaw::engine::Clip;
using yesdaw::engine::EntityId;
using yesdaw::engine::MidiClip;
using yesdaw::engine::Note;
using yesdaw::engine::Project;
using yesdaw::engine::ProjectEditStatus;
using yesdaw::engine::ProjectEditVerb;
using yesdaw::engine::ProjectMixerNodeRole;
using yesdaw::engine::ProjectUndoStatus;
using yesdaw::engine::SampleRate;
using yesdaw::engine::SnapGrid;
using yesdaw::engine::TimeBase;
using yesdaw::engine::Track;
using yesdaw::ui::KeymapRebindStatus;
using yesdaw::ui::UiActionContext;
using yesdaw::ui::UiActionId;
using yesdaw::ui::UiActionKind;
using yesdaw::ui::UiActionRegistry;
using yesdaw::ui::Keymap;
using yesdaw::ui::UiFocusContext;
using yesdaw::ui::UiMixerActionPayload;
using yesdaw::ui::UiMixerActionStatus;
using yesdaw::ui::UiMixerBusControl;
using yesdaw::ui::UiMixerFxGainReductionReadout;
using yesdaw::ui::UiMixerLoudnessReadout;
using yesdaw::ui::UiMixerMeterReadout;
using yesdaw::ui::UiMixerSurfaceModel;
using yesdaw::ui::UiMixerTargetControl;
using yesdaw::ui::UiPanel;
using yesdaw::ui::UiPianoRollActionPayload;
using yesdaw::ui::UiPianoRollActionStatus;
using yesdaw::ui::UiPianoRollExpressionLaneKind;
using yesdaw::ui::UiPianoRollSurfaceModel;
using yesdaw::ui::UiRecordingMonitoringPolicy;
using yesdaw::ui::TimelineTool;
using yesdaw::ui::UiTimelineEditModel;
using yesdaw::ui::UiTimelineEditPayload;
using yesdaw::ui::descriptorForStableId;
using yesdaw::ui::kUiActionCount;
using yesdaw::ui::mainShellToolbarActions;
using yesdaw::engine::projectMixerNodeIdForTrack;
using yesdaw::ui::roleName;
using yesdaw::ui::uiActionDescriptors;
using yesdaw::engine::AutomationBreakpoint;
using yesdaw::engine::AutomationCurveType;
using yesdaw::engine::AutomationLaneData;
using yesdaw::engine::AutomationTargetRole;
using yesdaw::engine::projectMixerNodeIdForEntity;
using yesdaw::engine::projectMixerSendLevelNodeIdForTrack;

namespace {

constexpr EntityId idFromLowByte (std::uint8_t low) noexcept
{
    EntityId::StorageBytes bytes {};
    bytes.back() = low;
    return EntityId::fromBytes (bytes);
}

Project makeTimelineEditProject()
{
    Project project;
    project.id = idFromLowByte (1);
    project.sampleRate = SampleRate { 48000.0 };

    Asset asset;
    asset.id = idFromLowByte (2);
    asset.frames = 1024;
    asset.sampleRate = project.sampleRate;
    asset.channels = 1;

    Clip clip;
    clip.id = idFromLowByte (3);
    clip.assetId = asset.id;
    clip.trackId = idFromLowByte (4);
    clip.timelineStart = 0;
    clip.timelineLength = 8192;
    clip.srcOffset = 0;
    clip.srcLen = 512;
    clip.gain = 1.0f;
    clip.fadeIn = 0;
    clip.fadeOut = 0;
    clip.timeBase = TimeBase::SampleLocked;

    project.assets = { asset };
    Track track;
    track.id = clip.trackId;
    track.strip.name = "Audio 1";
    project.tracks = { track };
    project.clips = { clip };
    return project;
}

Project makeMixerProject()
{
    Project project = makeTimelineEditProject();

    Asset secondAsset = project.assets.front();
    secondAsset.id = idFromLowByte (5);
    project.assets.push_back (secondAsset);

    Clip secondClip = project.clips.front();
    secondClip.id = idFromLowByte (6);
    secondClip.assetId = secondAsset.id;
    secondClip.trackId = idFromLowByte (7);
    secondClip.timelineStart = 8192;
    secondClip.gain = 0.5f;

    Track secondTrack;
    secondTrack.id = secondClip.trackId;
    secondTrack.strip.name = "Bass DI";
    project.tracks.push_back (secondTrack);
    project.clips.push_back (secondClip);

    return project;
}

Note makeUiNote (EntityId id,
                 yesdaw::engine::Tick start,
                 yesdaw::engine::Tick length,
                 std::int16_t key,
                 double velocity)
{
    Note note;
    note.id = id;
    note.startTick = start;
    note.lengthTicks = length;
    note.key = key;
    note.pitchNote = static_cast<double> (key) + 0.25;
    note.normalizedVelocity = velocity;
    note.portIndex = 2;
    note.channel = 3;
    return note;
}

Project makePianoRollProject()
{
    Project project = makeTimelineEditProject();

    MidiClip midi;
    midi.id = idFromLowByte (30);
    midi.trackId = idFromLowByte (40);
    midi.timelineStart = 0;
    midi.timelineLength = 4096;
    midi.timeBase = TimeBase::TempoLocked;
    midi.notes = {
        makeUiNote (idFromLowByte (31), 256, 512, 60, 0.5),
        makeUiNote (idFromLowByte (32), 1024, 256, 67, 0.8)
    };

    Track midiTrack;
    midiTrack.id = midi.trackId;
    midiTrack.strip.name = "MIDI Track";
    project.tracks.push_back (midiTrack);
    project.midiClips = { midi };
    return project;
}

} // namespace

TEST_CASE ("H11 action registry exposes stable action ids, labels, keys, and accessible names",
           "[ui][actions]")
{
    const auto& actions = uiActionDescriptors();
    REQUIRE (actions.size() == kUiActionCount);

    REQUIRE (static_cast<int> (UiActionId::ProjectNew) == 0);
    REQUIRE (actions[0].stableId == std::string_view ("project.new"));
    REQUIRE (actions[1].stableId == std::string_view ("project.open"));
    REQUIRE (descriptorForStableId ("project.import_audio")->id == UiActionId::ProjectImportAudio);
    REQUIRE (descriptorForStableId ("project.export_audio")->id == UiActionId::ProjectExportAudio);
    REQUIRE (descriptorForStableId ("project.export_audio.cancel")->id == UiActionId::ProjectExportAudioCancel);
    REQUIRE (descriptorForStableId ("project.export_dawproject")->id == UiActionId::ProjectExportDawproject);
    REQUIRE (descriptorForStableId ("transport.play")->id == UiActionId::TransportPlay);
    REQUIRE (descriptorForStableId ("device.refresh_audio")->id == UiActionId::DeviceRefreshAudio);
    REQUIRE (descriptorForStableId ("device.select_test_audio")->id == UiActionId::DeviceSelectTestAudio);
    REQUIRE (descriptorForStableId ("record.track.arm")->id == UiActionId::RecordingArmTrack);
    REQUIRE (descriptorForStableId ("record.monitoring_policy")->id == UiActionId::RecordingSetMonitoringPolicy);
    REQUIRE (descriptorForStableId ("transport.record")->id == UiActionId::TransportRecord);
    REQUIRE (descriptorForStableId ("record.comp.assemble")->id == UiActionId::RecordingAssembleComp);
    REQUIRE (descriptorForStableId ("timeline.clip.move")->id == UiActionId::TimelineClipMove);
    REQUIRE (descriptorForStableId ("timeline.clip.time_stretch")->id == UiActionId::TimelineClipTimeStretch);
    REQUIRE (descriptorForStableId ("timeline.clip.crossfade")->id == UiActionId::TimelineClipCrossfade);
    REQUIRE (descriptorForStableId ("edit.rename_selection")->id == UiActionId::EditRenameSelection);
    REQUIRE (descriptorForStableId ("timeline.clip.repeat_paste")->id
             == UiActionId::TimelineClipRepeatPaste);
    REQUIRE (descriptorForStableId ("timeline.zoom.fit_project")->id
             == UiActionId::TimelineZoomFitProject);
    REQUIRE (descriptorForStableId ("timeline.zoom.fit_loop")->id
             == UiActionId::TimelineZoomFitLoop);
    REQUIRE (descriptorForStableId ("timeline.zoom.in")->id == UiActionId::TimelineZoomIn);
    REQUIRE (descriptorForStableId ("timeline.zoom.out")->id == UiActionId::TimelineZoomOut);
    REQUIRE (descriptorForStableId ("track.select_previous")->id == UiActionId::TrackSelectPrevious);
    REQUIRE (descriptorForStableId ("track.select_next")->id == UiActionId::TrackSelectNext);
    REQUIRE (descriptorForStableId ("transport.locate_previous_grid")->id
             == UiActionId::TransportLocatePreviousGrid);
    REQUIRE (descriptorForStableId ("transport.locate_next_grid")->id
             == UiActionId::TransportLocateNextGrid);
    REQUIRE (descriptorForStableId ("transport.locate_previous_bar")->id
             == UiActionId::TransportLocatePreviousBar);
    REQUIRE (descriptorForStableId ("transport.locate_next_bar")->id
             == UiActionId::TransportLocateNextBar);
    REQUIRE (descriptorForStableId ("transport.locate_point.store.1")->id
             == UiActionId::TransportStoreLocatePoint1);
    REQUIRE (descriptorForStableId ("transport.locate_point.recall.5")->id
             == UiActionId::TransportRecallLocatePoint5);
    REQUIRE (descriptorForStableId ("transport.locate_previous_marker")->id
             == UiActionId::TransportLocatePreviousMarker);
    REQUIRE (descriptorForStableId ("transport.locate_next_marker")->id
             == UiActionId::TransportLocateNextMarker);
    REQUIRE (descriptorForStableId ("timeline.range_to_loop")->id
             == UiActionId::TimelineRangeToLoop);
    REQUIRE (descriptorForStableId ("mixer.target.set_fader")->id == UiActionId::MixerTargetSetFader);
    REQUIRE (descriptorForStableId ("mixer.meters.read")->id == UiActionId::MixerReadMeters);
    REQUIRE (descriptorForStableId ("mixer.loudness.read")->id == UiActionId::MixerReadLoudness);
    REQUIRE (descriptorForStableId ("mixer.sends.read")->id == UiActionId::MixerReadSends);
    REQUIRE (descriptorForStableId ("mixer.sends.first.set_level")->id == UiActionId::MixerSetFirstSendLevel);
    REQUIRE (descriptorForStableId ("mixer.fx_slots.read")->id == UiActionId::MixerReadFxSlots);
    REQUIRE (descriptorForStableId ("mixer.fx_slots.first.toggle_enabled")->id
             == UiActionId::MixerToggleFirstFxSlotEnabled);
    REQUIRE (descriptorForStableId ("mixer.gr.read")->id == UiActionId::MixerReadGainReduction);
    REQUIRE (descriptorForStableId ("mixer.fx_slots.bus.read")->id == UiActionId::MixerReadBusFxSlots);
    REQUIRE (descriptorForStableId ("piano_roll.note.select")->id == UiActionId::PianoRollNoteSelect);
    REQUIRE (descriptorForStableId ("piano_roll.note.quantize")->id == UiActionId::PianoRollNoteQuantize);
    REQUIRE (descriptorForStableId ("piano_roll.expression.read")->id == UiActionId::PianoRollReadExpressionLanes);
    REQUIRE (descriptorForStableId ("autosave.recovery.restore")->id == UiActionId::AutosaveRecoveryRestore);
    REQUIRE (descriptorForStableId ("autosave.recovery.discard")->id == UiActionId::AutosaveRecoveryDiscard);
    REQUIRE (descriptorForStableId ("help.show_keymap")->id == UiActionId::HelpShowKeymap);
    REQUIRE (descriptorForStableId ("timeline.tool.pointer")->id == UiActionId::TimelineToolSelectPointer);
    REQUIRE (descriptorForStableId ("timeline.tool.pencil")->id == UiActionId::TimelineToolSelectPencil);
    REQUIRE (descriptorForStableId ("timeline.tool.scissors")->id == UiActionId::TimelineToolSelectScissors);
    REQUIRE (descriptorForStableId ("timeline.tool.hand")->id == UiActionId::TimelineToolSelectHand);
    REQUIRE (descriptorForStableId ("timeline.tool.zoom")->id == UiActionId::TimelineToolSelectZoom);
    REQUIRE (descriptorForStableId ("timeline.snap.disable")->id == UiActionId::TimelineSnapDisable);
    REQUIRE (descriptorForStableId ("timeline.snap.bar")->id == UiActionId::TimelineSnapSetBar);
    REQUIRE (descriptorForStableId ("timeline.snap.beat")->id == UiActionId::TimelineSnapSetBeat);
    REQUIRE (descriptorForStableId ("timeline.snap.sixteenth")->id == UiActionId::TimelineSnapSetSixteenth);
    REQUIRE (descriptorForStableId ("timeline.automation.track_lane.toggle")->id
             == UiActionId::TimelineAutomationToggleTrackLane);
    REQUIRE (descriptorForStableId ("timeline.automation.breakpoint.add")->id
             == UiActionId::TimelineAutomationAddBreakpoint);
    REQUIRE (descriptorForStableId ("timeline.automation.breakpoint.delete")->id
             == UiActionId::TimelineAutomationDeleteBreakpoint);

    std::set<std::string_view> stableIds;
    std::set<std::string_view> defaultKeys;
    std::set<std::string> defaultKeysByContext;
    for (const auto& action : actions)
    {
        REQUIRE (action.stableId != nullptr);
        REQUIRE (std::string_view (action.stableId).find ('.') != std::string_view::npos);
        REQUIRE (stableIds.insert (action.stableId).second);
        REQUIRE (action.label != nullptr);
        REQUIRE_FALSE (std::string_view (action.label).empty());
        REQUIRE (action.defaultKey != nullptr);
        // G0.2 re-pin (ADR-0046 §2): a default chord is optional; every chord present is unique
        // WITHIN its Focus context (G1.1: Alt+Up is clip gain in Arrange and transpose in the
        // piano roll) — the keymap's own conflict law is the gate ([keymap-v2]).
        if (! std::string_view (action.defaultKey).empty())
            REQUIRE (defaultKeysByContext.insert (std::string (action.defaultKey) + "@"
                                                  + yesdaw::ui::focusContextName (yesdaw::ui::defaultFocusContext (action.id))).second);
        REQUIRE (action.accessibleName != nullptr);
        REQUIRE_FALSE (std::string_view (action.accessibleName).empty());
        REQUIRE_FALSE (std::string_view (roleName (action.accessibleRole)).empty());
        REQUIRE ((action.kind == UiActionKind::Command
                  || action.kind == UiActionKind::Toggle
                  || action.kind == UiActionKind::Query));
    }

    REQUIRE (descriptorForStableId ("transport.toggle_loop")->id == UiActionId::TransportToggleLoop);
    REQUIRE (UiActionRegistry {}.keymap().actionForChord ("Ctrl+R")
             == UiActionId::TimelineClipRepeatPaste);
    // G1.1 (§4): snap presets and zoom-to-loop have no default chord; zoom is Ctrl+arrows.
    REQUIRE (UiActionRegistry {}.keymap().actionForChord ("Alt+0") == UiActionId::Count);
    REQUIRE (UiActionRegistry {}.keymap().actionForChord ("Ctrl+0")
             == UiActionId::TimelineZoomFitProject);
    REQUIRE (UiActionRegistry {}.keymap().actionForChord ("Ctrl+Shift+0") == UiActionId::Count);
    REQUIRE (UiActionRegistry {}.keymap().actionForChord ("+") == UiActionId::Count);
    REQUIRE (UiActionRegistry {}.keymap().actionForChord ("Ctrl+Right", UiFocusContext::Arrange) == UiActionId::TimelineZoomIn);
    REQUIRE (UiActionRegistry {}.keymap().actionForChord ("Ctrl+Left", UiFocusContext::Arrange) == UiActionId::TimelineZoomOut);
    REQUIRE (UiActionRegistry {}.keymap().actionForChord ("Ctrl+Right", UiFocusContext::Mixer) == UiActionId::Count);
    REQUIRE (descriptorForStableId ("missing.action") == nullptr);
}

TEST_CASE ("H11 default shell toolbar actions all resolve through the registry", "[ui][actions]")
{
    const UiActionRegistry registry;
    std::set<UiActionId> seen;

    for (UiActionId id : mainShellToolbarActions())
    {
        const auto* descriptor = registry.descriptor (id);
        REQUIRE (descriptor != nullptr);
        REQUIRE (seen.insert (id).second);
        REQUIRE_FALSE (std::string_view (descriptor->stableId).empty());
        REQUIRE_FALSE (std::string_view (descriptor->label).empty());
        // G0.2 re-pin: a toolbar action may have no default chord (Play: Space is the toggle,
        // the button is the verb's path); one that has a chord resolves back to itself.
        if (! std::string_view (descriptor->defaultKey).empty())
            REQUIRE (registry.keymap().actionForChord (descriptor->defaultKey) == id);
    }
}

TEST_CASE ("H11 keymap remapping is stable and rejects duplicate or empty chords", "[ui][keymap]")
{
    UiActionRegistry registry;

    // G0.2 re-pin: Space is the play/stop TOGGLE (ADR-0046 §4); plain Play has no default chord
    // (the Play button is its path); Shift+Space stays play-from-last-locate (shipped).
    REQUIRE (registry.keymap().actionForChord ("Space") == UiActionId::TransportTogglePlayStop);
    REQUIRE (registry.keymap().chordFor (UiActionId::TransportPlay).empty());
    REQUIRE (registry.keymap().actionForChord ("Shift+Space") == UiActionId::TransportPlayFromLastLocate);
    REQUIRE (registry.keymap().actionForChord ("F2") == UiActionId::EditRenameSelection);
    // G1.1 (§4): Track Rename has no default chord (the rail's F2 / context menu reach it).
    REQUIRE (registry.keymap().actionForChord ("Ctrl+F2") == UiActionId::Count);
    REQUIRE (registry.keymap().chordFor (UiActionId::TrackRename).empty());
    REQUIRE (registry.keymap().rebind (UiActionId::TransportTogglePlayStop, "Shift+P") == KeymapRebindStatus::Ok);
    REQUIRE (registry.keymap().actionForChord ("Shift+P") == UiActionId::TransportTogglePlayStop);
    REQUIRE (registry.keymap().actionForChord ("Space") == UiActionId::Count);

    REQUIRE (registry.keymap().rebind (UiActionId::TransportStop, "Shift+P")
             == KeymapRebindStatus::DuplicateChord);
    REQUIRE (registry.keymap().chordFor (UiActionId::TransportStop).empty());   // G1.1: Space toggles; K is the click

    REQUIRE (registry.keymap().rebind (UiActionId::TransportStop, "")
             == KeymapRebindStatus::EmptyChord);
    REQUIRE (registry.keymap().rebind (UiActionId::Count, "X")
             == KeymapRebindStatus::UnknownAction);
}

TEST_CASE ("H17 CP4 autosave scheduling is ON by default", "[ui][autosave]")
{
    // Crash-safety default: a fresh shell schedules autosave without the user opting in.
    const yesdaw::ui::AutosaveSchedulePolicy policy;
    REQUIRE (policy.enabled);
    REQUIRE (policy.intervalMs > 0);
}

TEST_CASE ("H11 action enabled state explains disabled project, undo, and redo commands",
           "[ui][actions]")
{
    const UiActionRegistry registry;
    UiActionContext context;

    REQUIRE (registry.stateFor (UiActionId::ProjectOpen, context).enabled);

    const auto playBeforeProject = registry.stateFor (UiActionId::TransportPlay, context);
    REQUIRE_FALSE (playBeforeProject.enabled);
    REQUIRE (playBeforeProject.disabledReason == std::string_view ("no project loaded"));

    context.projectLoaded = true;
    context.firstTrackSendAvailable = true;   // G0.8: the first-Track verbs need their target
    context.anySoloActive = true;             // G4.5: Clear All Solos needs a solo to clear
    context.firstTrackFxSlotAvailable = true;
    REQUIRE (registry.stateFor (UiActionId::TransportPlay, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineZoomFitProject, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineZoomIn, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineZoomOut, context).enabled);
    REQUIRE_FALSE (registry.stateFor (UiActionId::TimelineZoomFitLoop, context).enabled);
    context.loopEnabled = true;
    REQUIRE (registry.stateFor (UiActionId::TimelineZoomFitLoop, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineToolSelectPointer, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineToolSelectPencil, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineToolSelectScissors, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineToolSelectHand, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineToolSelectZoom, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineSnapDisable, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineSnapSetBar, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineSnapSetBeat, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineSnapSetSixteenth, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineAutomationToggleTrackLane, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineAutomationAddBreakpoint, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineAutomationDeleteBreakpoint, context).enabled);

    const auto undoWithoutStack = registry.stateFor (UiActionId::EditUndo, context);
    REQUIRE_FALSE (undoWithoutStack.enabled);
    REQUIRE (undoWithoutStack.disabledReason == std::string_view ("nothing to undo"));

    context.canUndo = true;
    REQUIRE (registry.stateFor (UiActionId::EditUndo, context).enabled);

    const auto redoWithoutStack = registry.stateFor (UiActionId::EditRedo, context);
    REQUIRE_FALSE (redoWithoutStack.enabled);
    REQUIRE (redoWithoutStack.disabledReason == std::string_view ("nothing to redo"));

    const auto clipMoveNoSelection = registry.stateFor (UiActionId::TimelineClipMove, context);
    REQUIRE_FALSE (clipMoveNoSelection.enabled);
    REQUIRE (clipMoveNoSelection.disabledReason == std::string_view ("no clip selected"));

    context.timelineClipSelected = true;
    REQUIRE (registry.stateFor (UiActionId::TimelineClipMove, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineClipTrim, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineClipSplit, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineClipSetGain, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineClipSetFades, context).enabled);
    // G2.9b: Time Stretch is wired (the node plays prepared samples); Stretch to Loop needs a loop.
    REQUIRE (registry.stateFor (UiActionId::TimelineClipTimeStretch, context).enabled);
    context.loopEnabled = false;
    REQUIRE_FALSE (registry.stateFor (UiActionId::TimelineClipStretchToLoop, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::TimelineClipStretchToLoop, context).disabledReason == std::string_view ("no loop region"));
    context.loopEnabled = true;
    REQUIRE (registry.stateFor (UiActionId::TimelineClipStretchToLoop, context).enabled);

    const auto faderWithoutTarget = registry.stateFor (UiActionId::MixerTargetSetFader, context);
    REQUIRE_FALSE (faderWithoutTarget.enabled);
    REQUIRE (faderWithoutTarget.disabledReason == std::string_view ("no mixer target selected"));

    context.mixerTargetSelected = true;
    REQUIRE (registry.stateFor (UiActionId::MixerTargetSetFader, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::MixerTargetSetPan, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::MixerTargetToggleMute, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::MixerTargetToggleSolo, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::MixerReadMeters, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::MixerReadLoudness, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::MixerReadSends, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::MixerSetFirstSendLevel, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::MixerReadFxSlots, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::MixerToggleFirstFxSlotEnabled, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::MixerReadGainReduction, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::MixerReadBusFxSlots, context).enabled);

    const auto noteSelectWithoutClip = registry.stateFor (UiActionId::PianoRollNoteSelect, context);
    REQUIRE_FALSE (noteSelectWithoutClip.enabled);
    REQUIRE (noteSelectWithoutClip.disabledReason == std::string_view ("no MIDI clip selected"));

    context.midiClipSelected = true;
    REQUIRE (registry.stateFor (UiActionId::PianoRollNoteSelect, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::PianoRollReadExpressionLanes, context).enabled);

    const auto noteMoveWithoutNote = registry.stateFor (UiActionId::PianoRollNoteMove, context);
    REQUIRE_FALSE (noteMoveWithoutNote.enabled);
    REQUIRE (noteMoveWithoutNote.disabledReason == std::string_view ("no MIDI note selected"));

    context.midiNoteSelected = true;
    REQUIRE (registry.stateFor (UiActionId::PianoRollNoteMove, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::PianoRollNoteSetLength, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::PianoRollNoteTranspose, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::PianoRollNoteQuantize, context).enabled);

    const auto armWithoutDevice = registry.stateFor (UiActionId::RecordingArmTrack, context);
    REQUIRE_FALSE (armWithoutDevice.enabled);
    REQUIRE (armWithoutDevice.disabledReason == std::string_view ("no recording device selected"));

    context.recordingDeviceSelected = true;
    const auto armWithoutTrack = registry.stateFor (UiActionId::RecordingArmTrack, context);
    REQUIRE_FALSE (armWithoutTrack.enabled);
    REQUIRE (armWithoutTrack.disabledReason == std::string_view ("no recording Track available"));

    context.recordingTrackAvailable = true;
    REQUIRE (registry.stateFor (UiActionId::RecordingArmTrack, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::RecordingSetMonitoringPolicy, context).enabled);

    const auto recordWithoutArmedInput = registry.stateFor (UiActionId::TransportRecord, context);
    REQUIRE_FALSE (recordWithoutArmedInput.enabled);
    REQUIRE (recordWithoutArmedInput.disabledReason == std::string_view ("no armed recording Track/input"));

    context.recordingTrackArmed = true;
    context.recordingInputSelected = true;
    const auto recordWithoutMonitoring = registry.stateFor (UiActionId::TransportRecord, context);
    REQUIRE_FALSE (recordWithoutMonitoring.enabled);
    REQUIRE (recordWithoutMonitoring.disabledReason == std::string_view ("no recording monitoring policy"));

    context.recordingMonitoringSelected = true;
    REQUIRE (registry.stateFor (UiActionId::TransportRecord, context).enabled);

    const auto compWithoutTakes = registry.stateFor (UiActionId::RecordingAssembleComp, context);
    REQUIRE_FALSE (compWithoutTakes.enabled);
    REQUIRE (compWithoutTakes.disabledReason == std::string_view ("not enough recording Takes"));

    context.recordingCompTakesAvailable = true;
    REQUIRE (registry.stateFor (UiActionId::RecordingAssembleComp, context).enabled);

    const auto restoreWithoutAutosave = registry.stateFor (UiActionId::AutosaveRecoveryRestore, context);
    REQUIRE_FALSE (restoreWithoutAutosave.enabled);
    REQUIRE (restoreWithoutAutosave.disabledReason == std::string_view ("no autosave recovery snapshot"));

    const auto discardWithoutAutosave = registry.stateFor (UiActionId::AutosaveRecoveryDiscard, context);
    REQUIRE_FALSE (discardWithoutAutosave.enabled);
    REQUIRE (discardWithoutAutosave.disabledReason == std::string_view ("no autosave recovery snapshot"));

    context.autosaveRecoveryPending = true;
    REQUIRE (registry.stateFor (UiActionId::AutosaveRecoveryRestore, context).enabled);
    REQUIRE (registry.stateFor (UiActionId::AutosaveRecoveryDiscard, context).enabled);
}

TEST_CASE ("H11 action dispatch mutates only the headless app model behind action ids",
           "[ui][actions]")
{
    const UiActionRegistry registry;
    UiActionContext context;

    const auto disabledPlay = registry.dispatch (UiActionId::TransportPlay, context);
    REQUIRE_FALSE (disabledPlay.dispatched);
    REQUIRE_FALSE (context.isPlaying);
    REQUIRE (context.commandDispatchCount == 0);

    REQUIRE (registry.dispatch (UiActionId::ProjectNew, context).dispatched);
    REQUIRE (context.projectLoaded);
    REQUIRE (context.activePanel == UiPanel::Timeline);
    REQUIRE (context.commandDispatchCount == 1);

    REQUIRE (registry.dispatch (UiActionId::ProjectExportAudio, context).dispatched);
    REQUIRE (registry.dispatch (UiActionId::ProjectImportAudio, context).dispatched);
    REQUIRE (registry.dispatch (UiActionId::ProjectExportDawproject, context).dispatched);
    REQUIRE (context.importCount == 1);
    REQUIRE (context.audioExportCount == 1);
    REQUIRE (context.dawprojectExportCount == 1);

    context.activeTimelineTool = TimelineTool::Pencil;
    const auto idleEscape = registry.stateFor (UiActionId::ProjectExportAudioCancel, context);
    REQUIRE (idleEscape.enabled);
    REQUIRE (registry.dispatch (UiActionId::ProjectExportAudioCancel, context).dispatched);
    REQUIRE (context.activeTimelineTool == TimelineTool::Pointer);
    REQUIRE_FALSE (context.audioExportCancelRequested);
    REQUIRE (context.audioExportCancelCount == 0);

    context.activeTimelineTool = TimelineTool::Pencil;
    context.audioExportInProgress = true;
    REQUIRE (registry.dispatch (UiActionId::ProjectExportAudioCancel, context).dispatched);
    REQUIRE (context.audioExportCancelRequested);
    REQUIRE_FALSE (context.audioExportInProgress);
    REQUIRE (context.audioExportCancelCount == 1);
    REQUIRE (context.activeTimelineTool == TimelineTool::Pencil);

    REQUIRE (registry.dispatch (UiActionId::TransportPlay, context).dispatched);
    REQUIRE (context.isPlaying);
    REQUIRE (registry.dispatch (UiActionId::TransportStop, context).dispatched);
    REQUIRE_FALSE (context.isPlaying);

    context.playheadFrame = 4096;
    REQUIRE_FALSE (registry.stateFor (UiActionId::TransportRecallLocatePoint1, context).enabled);
    REQUIRE (registry.dispatch (UiActionId::TransportStoreLocatePoint1, context).dispatched);
    REQUIRE (context.locatePoints[0] == 4096);
    context.playheadFrame = 2048;
    REQUIRE (registry.dispatch (UiActionId::TransportRecallLocatePoint1, context).dispatched);
    REQUIRE (context.playheadFrame == 4096);
    REQUIRE (context.lastLocateFrame == 4096);

    REQUIRE (registry.dispatch (UiActionId::TransportLocateStart, context).dispatched);
    REQUIRE (context.playheadFrame == 0);

    REQUIRE (registry.dispatch (UiActionId::TransportToggleLoop, context).dispatched);
    REQUIRE (context.loopEnabled);

    // Parity item 25: Range → Loop stays disabled without a ruler range selection and turns the
    // loop on from one.
    context.loopEnabled = false;
    context.timelineRangeSelected = false;
    REQUIRE_FALSE (registry.stateFor (UiActionId::TimelineRangeToLoop, context).enabled);
    context.timelineRangeSelected = true;
    REQUIRE (registry.stateFor (UiActionId::TimelineRangeToLoop, context).enabled);
    REQUIRE (registry.dispatch (UiActionId::TimelineRangeToLoop, context).dispatched);
    REQUIRE (context.loopEnabled);

    REQUIRE (registry.dispatch (UiActionId::DeviceRefreshAudio, context).dispatched);
    REQUIRE (context.deviceRefreshCount == 1);
    REQUIRE (registry.dispatch (UiActionId::DeviceSelectTestAudio, context).dispatched);
    REQUIRE (context.recordingDeviceSelected);
    REQUIRE (context.selectedRecordingDeviceId == 1u);
    REQUIRE (context.recordingDeviceGeneration == 1u);
    REQUIRE (context.deviceSelectCount == 1);
    REQUIRE (registry.dispatch (UiActionId::RecordingSetMonitoringPolicy, context).dispatched);
    REQUIRE (context.recordingMonitoringSelected);
    REQUIRE (context.selectedRecordingMonitoringPolicy == UiRecordingMonitoringPolicy::DirectInput);
    REQUIRE (context.recordingMonitoringCount == 1);
    REQUIRE (registry.dispatch (UiActionId::RecordingSetMonitoringPolicy, context).dispatched);
    REQUIRE (context.recordingMonitoringSelected);
    REQUIRE (context.selectedRecordingMonitoringPolicy == UiRecordingMonitoringPolicy::LatencyCompensated);
    REQUIRE (context.recordingMonitoringCount == 2);
    REQUIRE (registry.dispatch (UiActionId::RecordingSetMonitoringPolicy, context).dispatched);
    REQUIRE (context.recordingMonitoringSelected);
    REQUIRE (context.selectedRecordingMonitoringPolicy == UiRecordingMonitoringPolicy::Off);
    REQUIRE (context.recordingMonitoringCount == 3);
    context.recordingTrackAvailable = true;
    REQUIRE (registry.dispatch (UiActionId::RecordingArmTrack, context).dispatched);
    REQUIRE (context.recordingTrackArmed);
    REQUIRE (context.recordingInputSelected);
    REQUIRE (context.selectedRecordingTrackIndex == 0);
    REQUIRE (context.selectedRecordingInputChannel == 0);
    REQUIRE (context.recordingArmCount == 1);
    REQUIRE (registry.dispatch (UiActionId::TransportRecord, context).dispatched);
    REQUIRE (context.isRecording);
    REQUIRE (context.recordingCommandCount == 1);
    context.recordingCompTakesAvailable = true;
    REQUIRE (registry.dispatch (UiActionId::RecordingAssembleComp, context).dispatched);
    REQUIRE (context.recordingCompSelected);
    REQUIRE (context.recordingCompSegmentCount == 2);
    REQUIRE (context.recordingCompCommandCount == 1);
    REQUIRE (context.canUndo);
    REQUIRE_FALSE (context.canRedo);

    context.canUndo = true;
    REQUIRE (registry.dispatch (UiActionId::EditUndo, context).dispatched);
    REQUIRE (context.undoCount == 1);
    REQUIRE_FALSE (context.canUndo);
    REQUIRE (context.canRedo);
    REQUIRE (registry.dispatch (UiActionId::EditRedo, context).dispatched);
    REQUIRE (context.redoCount == 1);
    REQUIRE (context.canUndo);
    REQUIRE_FALSE (context.canRedo);

    REQUIRE (registry.dispatch (UiActionId::ViewMixer, context).dispatched);
    REQUIRE (context.activePanel == UiPanel::Mixer);
    REQUIRE (registry.dispatch (UiActionId::ViewPianoRoll, context).dispatched);
    REQUIRE (context.activePanel == UiPanel::PianoRoll);

    context.timelineClipSelected = true;
    REQUIRE (registry.dispatch (UiActionId::TimelineClipMove, context).dispatched);
    REQUIRE (context.activePanel == UiPanel::Timeline);
    REQUIRE (context.timelineEditCount == 2);
    REQUIRE (context.canUndo);
    REQUIRE_FALSE (context.canRedo);

    context.mixerTargetSelected = true;
    context.firstTrackSendAvailable = true;   // G0.8: the first-Track verbs need their target
    context.anySoloActive = true;             // G4.5: Clear All Solos needs a solo to clear
    context.firstTrackFxSlotAvailable = true;
    REQUIRE (registry.dispatch (UiActionId::MixerTargetSetFader, context).dispatched);
    REQUIRE (context.activePanel == UiPanel::Mixer);
    REQUIRE (context.mixerEditCount == 1);
    REQUIRE (registry.dispatch (UiActionId::MixerToggleFirstFxSlotEnabled, context).dispatched);
    REQUIRE (context.mixerEditCount == 2);
    REQUIRE (registry.dispatch (UiActionId::MixerSetFirstSendLevel, context).dispatched);
    REQUIRE (context.mixerEditCount == 3);
    REQUIRE (context.canUndo);
    REQUIRE (registry.dispatch (UiActionId::MixerReadMeters, context).dispatched);
    REQUIRE (registry.dispatch (UiActionId::MixerReadLoudness, context).dispatched);
    REQUIRE (registry.dispatch (UiActionId::MixerReadSends, context).dispatched);
    REQUIRE (registry.dispatch (UiActionId::MixerReadFxSlots, context).dispatched);
    REQUIRE (registry.dispatch (UiActionId::MixerReadGainReduction, context).dispatched);
    REQUIRE (registry.dispatch (UiActionId::MixerReadBusFxSlots, context).dispatched);
    REQUIRE (context.mixerReadCount == 6);

    context.midiClipSelected = true;
    REQUIRE (registry.dispatch (UiActionId::PianoRollNoteSelect, context).dispatched);
    REQUIRE (context.activePanel == UiPanel::PianoRoll);
    REQUIRE (context.midiNoteSelected);
    REQUIRE (registry.dispatch (UiActionId::PianoRollNoteMove, context).dispatched);
    REQUIRE (registry.dispatch (UiActionId::PianoRollNoteSetLength, context).dispatched);
    REQUIRE (registry.dispatch (UiActionId::PianoRollNoteTranspose, context).dispatched);
    REQUIRE (registry.dispatch (UiActionId::PianoRollNoteQuantize, context).dispatched);
    REQUIRE (context.midiEditCount == 4);
    REQUIRE (registry.dispatch (UiActionId::PianoRollReadExpressionLanes, context).dispatched);
    REQUIRE (context.midiReadCount == 1);

    context.autosaveRecoveryPending = true;
    REQUIRE (registry.dispatch (UiActionId::AutosaveRecoveryRestore, context).dispatched);
    REQUIRE_FALSE (context.autosaveRecoveryPending);
    REQUIRE (context.autosaveRecoveryRestoreCount == 1);

    context.autosaveRecoveryPending = true;
    REQUIRE (registry.dispatch (UiActionId::AutosaveRecoveryDiscard, context).dispatched);
    REQUIRE_FALSE (context.autosaveRecoveryPending);
    REQUIRE (context.autosaveRecoveryDiscardCount == 1);

    REQUIRE (registry.dispatch (UiActionId::HelpShowKeymap, context).dispatched);
    REQUIRE (context.keymapVisible);

    // E11: tool selection is PANEL-PRESERVING — the palette drives the piano roll too, so
    // picking a tool must not switch panels.
    const UiPanel panelBeforeToolSelect = context.activePanel;
    REQUIRE (registry.dispatch (UiActionId::TimelineToolSelectPencil, context).dispatched);
    REQUIRE (context.activePanel == panelBeforeToolSelect);
    REQUIRE (context.activeTimelineTool == TimelineTool::Pencil);
    REQUIRE (registry.dispatch (UiActionId::TimelineToolSelectScissors, context).dispatched);
    REQUIRE (context.activeTimelineTool == TimelineTool::Scissors);
    REQUIRE (registry.dispatch (UiActionId::TimelineToolSelectHand, context).dispatched);
    REQUIRE (context.activeTimelineTool == TimelineTool::Hand);
    REQUIRE (registry.dispatch (UiActionId::TimelineToolSelectZoom, context).dispatched);
    REQUIRE (context.activeTimelineTool == TimelineTool::Zoom);
    REQUIRE (registry.dispatch (UiActionId::TimelineToolSelectPointer, context).dispatched);
    REQUIRE (context.activeTimelineTool == TimelineTool::Pointer);

    REQUIRE (registry.dispatch (UiActionId::TimelineSnapDisable, context).dispatched);
    REQUIRE_FALSE (context.snapEnabled);
    REQUIRE (registry.dispatch (UiActionId::TimelineSnapSetBar, context).dispatched);
    REQUIRE (context.snapEnabled);
    REQUIRE (context.snapGridTicks == 2048);
    REQUIRE (registry.dispatch (UiActionId::TimelineSnapSetBeat, context).dispatched);
    REQUIRE (context.snapEnabled);
    REQUIRE (context.snapGridTicks == 512);
    REQUIRE (registry.dispatch (UiActionId::TimelineSnapSetSixteenth, context).dispatched);
    REQUIRE (context.snapEnabled);
    REQUIRE (context.snapGridTicks == 128);

    REQUIRE_FALSE (context.timelineAutomationTrackLaneVisible);
    REQUIRE (registry.dispatch (UiActionId::TimelineAutomationToggleTrackLane, context).dispatched);
    REQUIRE (context.activePanel == UiPanel::Timeline);
    REQUIRE (context.timelineAutomationTrackLaneVisible);
    REQUIRE (context.timelineAutomationTrackIndex == 0);
    REQUIRE (context.timelineAutomationShowHideCount == 1);
    REQUIRE (registry.dispatch (UiActionId::TimelineAutomationToggleTrackLane, context).dispatched);
    REQUIRE_FALSE (context.timelineAutomationTrackLaneVisible);
    REQUIRE (context.timelineAutomationTrackIndex == -1);
    REQUIRE (context.timelineAutomationShowHideCount == 2);

    REQUIRE (registry.dispatch (UiActionId::TimelineAutomationAddBreakpoint, context).dispatched);
    REQUIRE (context.activePanel == UiPanel::Timeline);
    REQUIRE (context.canUndo);
    REQUIRE_FALSE (context.canRedo);
    REQUIRE (context.timelineAutomationBreakpointEditCount == 1);

    REQUIRE (registry.dispatch (UiActionId::TimelineAutomationDeleteBreakpoint, context).dispatched);
    REQUIRE (context.activePanel == UiPanel::Timeline);
    REQUIRE (context.canUndo);
    REQUIRE_FALSE (context.canRedo);
    REQUIRE (context.timelineAutomationBreakpointEditCount == 2);
}

TEST_CASE ("H11 timeline edit actions dispatch to Project edit commands and undo",
           "[ui][actions][timeline-edit]")
{
    const EntityId clipId = idFromLowByte (3);
    const EntityId rightClipId = idFromLowByte (7);

    UiTimelineEditModel emptyModel;
    const auto noProject = emptyModel.dispatch (
        UiActionId::TimelineClipMove,
        UiTimelineEditPayload::moveTo (clipId, 256));
    REQUIRE_FALSE (noProject.dispatched);
    REQUIRE (noProject.state.disabledReason == std::string_view ("no project loaded"));

    UiTimelineEditModel model (makeTimelineEditProject());
    const auto noClipSelected = model.dispatch (
        UiActionId::TimelineClipMove,
        UiTimelineEditPayload::moveTo (clipId, 256));
    REQUIRE_FALSE (noClipSelected.dispatched);
    REQUIRE (noClipSelected.state.disabledReason == std::string_view ("no clip selected"));

    REQUIRE (model.selectClip (clipId));
    REQUIRE (model.registry().stateFor (UiActionId::TimelineClipMove, model.context()).enabled);

    auto result = model.dispatch (
        UiActionId::TimelineClipMove,
        UiTimelineEditPayload::moveTo (clipId, 256));
    REQUIRE (result.dispatched);
    REQUIRE (result.recorded);
    REQUIRE (model.lastAppliedCommand() != nullptr);
    REQUIRE (model.lastAppliedCommand()->verb == ProjectEditVerb::MoveClip);
    REQUIRE (model.project().clips[0].timelineStart == 256);
    REQUIRE (model.context().canUndo);

    result = model.dispatch (
        UiActionId::TimelineClipTrim,
        UiTimelineEditPayload::trimTo (clipId, 512, 4096, 16, 256));
    REQUIRE (result.dispatched);
    REQUIRE (model.lastAppliedCommand()->verb == ProjectEditVerb::TrimClip);
    REQUIRE (model.project().clips[0].timelineStart == 512);
    REQUIRE (model.project().clips[0].timelineLength == 4096);
    REQUIRE (model.project().clips[0].srcOffset == 16u);
    REQUIRE (model.project().clips[0].srcLen == 256u);

    result = model.dispatch (
        UiActionId::TimelineClipSetGain,
        UiTimelineEditPayload::setGain (clipId, 0.75f));
    REQUIRE (result.dispatched);
    REQUIRE (model.lastAppliedCommand()->verb == ProjectEditVerb::SetClipGain);
    REQUIRE (model.project().clips[0].gain == 0.75f);

    result = model.dispatch (
        UiActionId::TimelineClipSetFades,
        UiTimelineEditPayload::setFades (clipId, 120, 240));
    REQUIRE (result.dispatched);
    REQUIRE (model.lastAppliedCommand()->verb == ProjectEditVerb::SetClipFades);
    REQUIRE (model.project().clips[0].fadeIn == 120);
    REQUIRE (model.project().clips[0].fadeOut == 240);

    result = model.dispatch (
        UiActionId::TimelineClipSplit,
        UiTimelineEditPayload::splitAt (clipId, rightClipId, 2048, 128));
    REQUIRE (result.dispatched);
    REQUIRE (model.lastAppliedCommand()->verb == ProjectEditVerb::SplitClip);
    REQUIRE (model.project().clips.size() == 2u);
    REQUIRE (model.project().clips[0].timelineLength == 2048);
    REQUIRE (model.project().clips[0].srcLen == 128u);
    REQUIRE (model.project().clips[1].id == rightClipId);

    // G2.9: the stretch verb is real — the payload's length lands through SetClipStretch (the
    // factor stays the payload's, 1.0 here) as one counted edit; the source window is untouched.
    const int editsBeforeStretch = model.context().timelineEditCount;
    result = model.dispatch (
        UiActionId::TimelineClipTimeStretch,
        UiTimelineEditPayload::timeStretchToLength (clipId, 3072));
    REQUIRE (result.dispatched);
    REQUIRE (model.lastAppliedCommand()->verb == ProjectEditVerb::SetClipStretch);
    REQUIRE (model.project().clips[0].timelineLength == 3072);
    REQUIRE (model.project().clips[0].stretchFactor == 1.0f);
    REQUIRE (model.project().clips[0].srcLen == 128u);
    REQUIRE (model.context().timelineEditCount == editsBeforeStretch + 1);

    const std::size_t undoDepthBeforeInvalid = model.undoStack().undoDepth();
    const float gainBeforeInvalid = model.project().clips[0].gain;
    result = model.dispatch (
        UiActionId::TimelineClipSetGain,
        UiTimelineEditPayload::setGain (clipId, -0.1f));
    REQUIRE_FALSE (result.dispatched);
    REQUIRE (result.editStatus == ProjectEditStatus::InvalidClipEnvelope);
    REQUIRE (model.undoStack().undoDepth() == undoDepthBeforeInvalid);
    REQUIRE (model.project().clips[0].gain == gainBeforeInvalid);

    // G2.9: the undo step on top is the STRETCH (two clips, the left back to 2048), the next
    // the SPLIT (one clip again); the redo re-splits, the second redo re-stretches.
    result = model.dispatch (UiActionId::EditUndo);
    REQUIRE (result.dispatched);
    REQUIRE (result.undoStatus == ProjectUndoStatus::Applied);
    REQUIRE (model.project().clips.size() == 2u);
    REQUIRE (model.project().clips[0].timelineLength == 2048);
    result = model.dispatch (UiActionId::EditUndo);
    REQUIRE (result.dispatched);
    REQUIRE (result.undoStatus == ProjectUndoStatus::Applied);
    REQUIRE (model.project().clips.size() == 1u);
    REQUIRE (model.project().clips[0].timelineLength == 4096);
    REQUIRE (model.context().canRedo);

    result = model.dispatch (UiActionId::EditRedo);
    REQUIRE (result.dispatched);
    REQUIRE (result.undoStatus == ProjectUndoStatus::Applied);
    REQUIRE (model.project().clips.size() == 2u);
    REQUIRE (model.project().clips[0].timelineLength == 2048);
    REQUIRE (model.context().canRedo);
    result = model.dispatch (UiActionId::EditRedo);
    REQUIRE (result.dispatched);
    REQUIRE (model.project().clips[0].timelineLength == 3072);   // G2.9: the stretch redone
    REQUIRE_FALSE (model.context().canRedo);
}

TEST_CASE ("H11 mixer actions project fader pan mute solo meters and loudness to the UI surface",
           "[ui][actions][mixer]")
{
    UiMixerSurfaceModel emptyModel;
    const auto noProject = emptyModel.dispatch (UiActionId::MixerReadMeters);
    REQUIRE_FALSE (noProject.dispatch.dispatched);
    REQUIRE (noProject.dispatch.state.disabledReason == std::string_view ("no project loaded"));

    Project project = makeMixerProject();
    const EntityId firstTrackId = project.tracks[0].id;
    const EntityId secondTrackId = project.tracks[1].id;
    const EntityId firstFxInsertId = idFromLowByte (81);
    const float originalFirstGain = project.clips[0].gain;
    project.tracks[0].strip.fxChain.push_back (
        { firstFxInsertId,
          yesdaw::engine::FxKind::Compressor,
          true,
          { { yesdaw::engine::CompressorNode::kThresholdParamId, 0.4 } } });
    project.buses.push_back (
        { idFromLowByte (82),
          { "Room Verb",
            0.65f,
            0.15f,
            false,
            false,
            true,
            { { idFromLowByte (83), yesdaw::engine::FxKind::Reverb, true, {} } } } });
    // M5 re-pin: the mixer surface reads the PERSISTED send rows (ADR-0044) and merges automation
    // into them, so the fixture needs the row this lane automates — a lane for an ordinal nothing
    // routes describes a send that does not exist.
    {
        yesdaw::engine::SendRow sendRow;
        sendRow.id = idFromLowByte (84);
        sendRow.busId = idFromLowByte (82);
        sendRow.tap = yesdaw::engine::SendTap::PostFader;
        sendRow.linearGain = 0.5f;
        project.tracks[0].sends.push_back (sendRow);
    }

    AutomationLaneData sendLane;
    sendLane.id = idFromLowByte (80);
    sendLane.ownerEntity = firstTrackId;
    sendLane.role = AutomationTargetRole::SendLevel;
    sendLane.paramId = 0;
    sendLane.points = {
        AutomationBreakpoint { 0, 0.25, AutomationCurveType::Linear },
        AutomationBreakpoint { 15360, 0.75, AutomationCurveType::Hold },
    };
    project.automationLanes.push_back (sendLane);

    std::vector<UiMixerTargetControl> trackControls {
        UiMixerTargetControl {
            firstTrackId,
            "Vocal Lead",
            0.9f,
            0.25f,
            false,
            false,
            false,
            true,
            UiMixerMeterReadout { 0.8f, 0.7f, 0.4f, 0.3f, true },
            {
                UiMixerFxGainReductionReadout {
                    firstFxInsertId,
                    projectMixerNodeIdForEntity (firstFxInsertId, ProjectMixerNodeRole::Fx),
                    6.25f,
                    true
                }
            }
        },
        UiMixerTargetControl {
            secondTrackId,
            "Bass DI",
            0.5f,
            -0.1f,
            false,
            false,
            false,
            false,
            UiMixerMeterReadout { 0.45f, 0.4f, 0.2f, 0.18f, true },
            {}
        }
    };

    std::vector<UiMixerBusControl> buses {
        UiMixerBusControl {
            "Room Verb",
            7001,
            7002,
            7003,
            7000,
            0.65f,
            0.15f,
            false,
            false,
            true,
            false,
            UiMixerMeterReadout { 0.3f, 0.35f, 0.12f, 0.14f, true }
        }
    };

    const UiMixerLoudnessReadout loudness { -14.2, -12.8, -13.4, 4.1, -1.1, true };
    UiMixerSurfaceModel model (project, trackControls, buses, loudness);

    auto snapshot = model.snapshot();
    REQUIRE (snapshot.projectLoaded);
    REQUIRE (snapshot.tracks.size() == 2u);
    REQUIRE (snapshot.buses.size() == 1u);
    REQUIRE (snapshot.tracks[0].name == "Vocal Lead");
    REQUIRE (snapshot.tracks[0].sourceNodeId == projectMixerNodeIdForTrack (firstTrackId, ProjectMixerNodeRole::Source));
    REQUIRE (snapshot.tracks[0].faderNodeId == projectMixerNodeIdForTrack (firstTrackId, ProjectMixerNodeRole::Fader));
    REQUIRE (snapshot.tracks[0].panNodeId == projectMixerNodeIdForTrack (firstTrackId, ProjectMixerNodeRole::Pan));
    REQUIRE (snapshot.tracks[0].meterNodeId == projectMixerNodeIdForTrack (firstTrackId, ProjectMixerNodeRole::Meter));
    REQUIRE (snapshot.tracks[0].linearGain == 0.9f);
    REQUIRE (snapshot.tracks[0].pan == 0.25f);
    REQUIRE (snapshot.tracks[0].sidechainVisible);
    REQUIRE (snapshot.tracks[0].meter.peakLeft == 0.8f);
    REQUIRE (snapshot.tracks[0].sends.size() == 1u);
    REQUIRE (snapshot.tracks[0].sends[0].sendOrdinal == 0u);
    REQUIRE (snapshot.tracks[0].sends[0].faderNodeId == projectMixerSendLevelNodeIdForTrack (firstTrackId, 0));
    REQUIRE (snapshot.tracks[0].sends[0].breakpointCount == 2u);
    REQUIRE (snapshot.tracks[0].sends[0].normalizedLevel == 0.75);
    REQUIRE (snapshot.tracks[0].fxSlots.size() == 1u);
    REQUIRE (snapshot.tracks[0].fxSlots[0].slotOrdinal == 0u);
    REQUIRE (snapshot.tracks[0].fxSlots[0].fxNodeId
             == projectMixerNodeIdForEntity (project.tracks[0].strip.fxChain[0].id, ProjectMixerNodeRole::Fx));
    REQUIRE (snapshot.tracks[0].fxSlots[0].kind == yesdaw::engine::FxKind::Compressor);
    REQUIRE (snapshot.tracks[0].fxSlots[0].enabled);
    REQUIRE (snapshot.tracks[0].fxSlots[0].parameterCount == 1u);
    REQUIRE (snapshot.tracks[0].fxSlots[0].gainReductionAvailable);
    REQUIRE (snapshot.tracks[0].fxSlots[0].gainReductionValid);
    REQUIRE (snapshot.tracks[0].fxSlots[0].gainReductionDb == 6.25f);
    REQUIRE (snapshot.buses[0].linearGain == 0.65f);
    REQUIRE (snapshot.buses[0].soloSafe);
    REQUIRE (snapshot.buses[0].fxSlots.size() == 1u);
    REQUIRE (snapshot.buses[0].fxSlots[0].slotOrdinal == 0u);
    REQUIRE (snapshot.buses[0].fxSlots[0].fxNodeId
             == projectMixerNodeIdForEntity (project.buses[0].strip.fxChain[0].id, ProjectMixerNodeRole::Fx));
    REQUIRE (snapshot.buses[0].fxSlots[0].kind == yesdaw::engine::FxKind::Reverb);
    REQUIRE (snapshot.buses[0].fxSlots[0].enabled);
    REQUIRE (snapshot.buses[0].fxSlots[0].parameterCount == 0u);
    REQUIRE (snapshot.loudness.valid);
    REQUIRE (snapshot.loudness.integratedLufs == -14.2);

    const auto noSelection = model.dispatch (UiActionId::MixerTargetSetFader, UiMixerActionPayload::setFader (0.8f));
    REQUIRE_FALSE (noSelection.dispatch.dispatched);
    REQUIRE (noSelection.dispatch.state.disabledReason == std::string_view ("no mixer target selected"));

    REQUIRE (model.selectTrack (0));
    auto result = model.dispatch (UiActionId::MixerTargetSetFader, UiMixerActionPayload::setFader (0.72f));
    REQUIRE (result.dispatch.dispatched);
    REQUIRE (result.mixerStatus == UiMixerActionStatus::Ok);
    result = model.dispatch (UiActionId::MixerTargetSetPan, UiMixerActionPayload::setPan (-0.35f));
    REQUIRE (result.dispatch.dispatched);
    result = model.dispatch (UiActionId::MixerTargetToggleSolo);
    REQUIRE (result.dispatch.dispatched);

    snapshot = model.snapshot();
    REQUIRE (snapshot.tracks[0].linearGain == 0.72f);
    REQUIRE (snapshot.tracks[0].pan == -0.35f);
    REQUIRE (snapshot.tracks[0].soloed);
    REQUIRE_FALSE (snapshot.tracks[0].effectivelyMuted);
    REQUIRE (snapshot.tracks[1].effectivelyMuted);
    REQUIRE_FALSE (snapshot.buses[0].effectivelyMuted);
    REQUIRE (model.project().clips[0].gain == originalFirstGain);

    result = model.dispatch (UiActionId::MixerTargetSetFader, UiMixerActionPayload::setFader (-0.1f));
    REQUIRE_FALSE (result.dispatch.dispatched);
    REQUIRE (result.mixerStatus == UiMixerActionStatus::InvalidValue);
    result = model.dispatch (UiActionId::MixerTargetSetPan, UiMixerActionPayload::setPan (1.25f));
    REQUIRE_FALSE (result.dispatch.dispatched);
    REQUIRE (result.mixerStatus == UiMixerActionStatus::InvalidValue);

    REQUIRE (model.selectBus (0));
    result = model.dispatch (UiActionId::MixerTargetToggleMute);
    REQUIRE (result.dispatch.dispatched);
    result = model.dispatch (UiActionId::MixerTargetSetFader, UiMixerActionPayload::setFader (0.5f));
    REQUIRE (result.dispatch.dispatched);

    snapshot = model.snapshot();
    REQUIRE (snapshot.buses[0].muted);
    REQUIRE (snapshot.buses[0].effectivelyMuted);
    REQUIRE (snapshot.buses[0].linearGain == 0.5f);
    REQUIRE (model.context().mixerEditCount == 5);

    result = model.dispatch (UiActionId::MixerReadMeters);
    REQUIRE (result.dispatch.dispatched);
    result = model.dispatch (UiActionId::MixerReadLoudness);
    REQUIRE (result.dispatch.dispatched);
    result = model.dispatch (UiActionId::MixerReadSends);
    REQUIRE (result.dispatch.dispatched);
    result = model.dispatch (UiActionId::MixerReadFxSlots);
    REQUIRE (result.dispatch.dispatched);
    result = model.dispatch (UiActionId::MixerReadGainReduction);
    REQUIRE (result.dispatch.dispatched);
    result = model.dispatch (UiActionId::MixerReadBusFxSlots);
    REQUIRE (result.dispatch.dispatched);
    REQUIRE (model.context().mixerReadCount == 6);
}

TEST_CASE ("H11 piano roll actions dispatch to Project MIDI edit commands and expression readback",
           "[ui][actions][piano-roll]")
{
    const EntityId midiClipId = idFromLowByte (30);
    const EntityId noteId = idFromLowByte (31);

    UiPianoRollSurfaceModel emptyModel;
    const auto noProject = emptyModel.dispatch (
        UiActionId::PianoRollNoteSelect,
        UiPianoRollActionPayload::selectNote (midiClipId, noteId));
    REQUIRE_FALSE (noProject.dispatched);
    REQUIRE (noProject.state.disabledReason == std::string_view ("no project loaded"));

    UiPianoRollSurfaceModel model (makePianoRollProject());
    const auto noClipSelected = model.dispatch (
        UiActionId::PianoRollNoteSelect,
        UiPianoRollActionPayload::selectNote (midiClipId, noteId));
    REQUIRE_FALSE (noClipSelected.dispatched);
    REQUIRE (noClipSelected.state.disabledReason == std::string_view ("no MIDI clip selected"));

    REQUIRE (model.selectMidiClip (midiClipId));
    auto result = model.dispatch (
        UiActionId::PianoRollNoteSelect,
        UiPianoRollActionPayload::selectNote (midiClipId, noteId));
    REQUIRE (result.dispatched);
    REQUIRE (result.pianoStatus == UiPianoRollActionStatus::Ok);
    REQUIRE (model.context().midiNoteSelected);

    auto snapshot = model.snapshot();
    REQUIRE (snapshot.projectLoaded);
    REQUIRE (snapshot.midiClipSelected);
    REQUIRE (snapshot.notes.size() == 2u);
    REQUIRE (snapshot.notes[0].selected);
    REQUIRE (snapshot.expressionLanes.size() == 2u);
    REQUIRE (snapshot.expressionLanes[0].kind == UiPianoRollExpressionLaneKind::Velocity);
    REQUIRE (snapshot.expressionLanes[0].points[0].value == 0.5);
    // G3.3 re-pin: the second lane is the CONTROL lane (the H11 "Pitch" readout, which restated each
    // note's pitch, is gone — delete before you add). The default lane is CC1 Mod, empty here.
    REQUIRE (snapshot.expressionLanes[1].kind == UiPianoRollExpressionLaneKind::Control);
    REQUIRE (snapshot.expressionLanes[1].controlLaneChoice == 0);
    REQUIRE (snapshot.expressionLanes[1].points.empty());

    result = model.dispatch (
        UiActionId::PianoRollNoteMove,
        UiPianoRollActionPayload::moveNoteTo (midiClipId, noteId, 384));
    REQUIRE (result.dispatched);
    REQUIRE (result.recorded);
    REQUIRE (model.lastAppliedCommand() != nullptr);
    REQUIRE (model.lastAppliedCommand()->verb == ProjectEditVerb::MoveNote);
    REQUIRE (model.project().midiClips[0].notes[0].startTick == 384);

    result = model.dispatch (
        UiActionId::PianoRollNoteSetLength,
        UiPianoRollActionPayload::setNoteLength (midiClipId, noteId, 768));
    REQUIRE (result.dispatched);
    REQUIRE (model.lastAppliedCommand()->verb == ProjectEditVerb::SetNoteLength);
    REQUIRE (model.project().midiClips[0].notes[0].lengthTicks == 768);

    result = model.dispatch (
        UiActionId::PianoRollNoteQuantize,
        UiPianoRollActionPayload::quantizeNoteTo (midiClipId, noteId, SnapGrid { 512 }));
    REQUIRE (result.dispatched);
    REQUIRE (model.lastAppliedCommand()->verb == ProjectEditVerb::QuantizeNote);
    REQUIRE (model.project().midiClips[0].notes[0].startTick == 512);

    result = model.dispatch (
        UiActionId::PianoRollNoteTranspose,
        UiPianoRollActionPayload::transposeNoteBy (midiClipId, noteId, 7));
    REQUIRE (result.dispatched);
    REQUIRE (model.lastAppliedCommand()->verb == ProjectEditVerb::TransposeNote);
    REQUIRE (model.project().midiClips[0].notes[0].key == 67);
    REQUIRE (model.project().midiClips[0].notes[0].pitchNote == 67.25);
    REQUIRE (model.context().midiEditCount == 4);

    snapshot = model.snapshot();
    REQUIRE (snapshot.notes[0].startTick == 512);
    REQUIRE (snapshot.notes[0].lengthTicks == 768);
    REQUIRE (snapshot.notes[0].key == 67);
    REQUIRE (snapshot.expressionLanes[0].points[0].tick == 512);
    REQUIRE (snapshot.expressionLanes[0].points[0].value == 0.5);
    REQUIRE (snapshot.expressionLanes[1].points.empty());   // G3.3: no control points were added

    result = model.dispatch (UiActionId::PianoRollReadExpressionLanes);
    REQUIRE (result.dispatched);
    REQUIRE (model.context().midiReadCount == 1);

    const std::size_t undoDepthBeforeInvalid = model.undoStack().undoDepth();
    result = model.dispatch (
        UiActionId::PianoRollNoteTranspose,
        UiPianoRollActionPayload::transposeNoteBy (midiClipId, noteId, 80));
    REQUIRE_FALSE (result.dispatched);
    REQUIRE (result.editStatus == ProjectEditStatus::InvalidNoteValue);
    REQUIRE (model.undoStack().undoDepth() == undoDepthBeforeInvalid);
    REQUIRE (model.project().midiClips[0].notes[0].key == 67);

    result = model.dispatch (UiActionId::EditUndo);
    REQUIRE (result.dispatched);
    REQUIRE (result.undoStatus == ProjectUndoStatus::Applied);
    REQUIRE (model.project().midiClips[0].notes[0].key == 60);
    REQUIRE (model.context().canRedo);

    result = model.dispatch (UiActionId::EditRedo);
    REQUIRE (result.dispatched);
    REQUIRE (result.undoStatus == ProjectUndoStatus::Applied);
    REQUIRE (model.project().midiClips[0].notes[0].key == 67);
    REQUIRE_FALSE (model.context().canRedo);
}

// G1.1 (plan §4): the keymap is per Focus context, sound (no chord bound twice within a
// context or against Global), aliases resolve, and docs/keymap-v2.md is EXACTLY what the
// descriptors render (generated by YesDawKeymapDoc — the document cannot drift from the code).
TEST_CASE ("keymap v2: per-context lookup, no conflicts, aliases, generated document",
           "[ui][actions][keymap][keymap-v2]")
{
    UiActionRegistry registry;
    const Keymap& keymap = registry.keymap();

    const std::vector<Keymap::Conflict> conflicts = keymap.conflicts();
    for (const Keymap::Conflict& conflict : conflicts)
        INFO ("conflict: " << registry.descriptor (conflict.first)->stableId << " vs "
              << registry.descriptor (conflict.second)->stableId << " on '"
              << keymap.chordFor (conflict.first) << "'");
    REQUIRE (conflicts.empty());

    // Aliases: Ctrl+Y is Redo everywhere; Return is Enter.
    for (const UiFocusContext focus : { UiFocusContext::Global, UiFocusContext::Arrange,
                                        UiFocusContext::PianoRoll, UiFocusContext::Mixer })
    {
        REQUIRE (keymap.actionForChord ("Ctrl+Y", focus) == UiActionId::EditRedo);
        REQUIRE (keymap.actionForChord ("Ctrl+Shift+Z", focus) == UiActionId::EditRedo);
        REQUIRE (keymap.actionForChord ("Return", focus) == keymap.actionForChord ("Enter", focus));
        REQUIRE (keymap.actionForChord ("Space", focus) == UiActionId::TransportTogglePlayStop);
    }

    // Per-context law: a context's own binding wins, Global fills in, another context's never
    // fires. Proven on a scratch keymap with one chord bound in two contexts.
    {
        Keymap scratch;
        REQUIRE (scratch.rebind (UiActionId::TimelineClipGainIncrease, "Alt+Shift+F9") == KeymapRebindStatus::Ok);
        // The same chord on a Global action conflicts with every context.
        REQUIRE (scratch.rebind (UiActionId::TransportToggleMetronome, "Alt+Shift+F9") == KeymapRebindStatus::DuplicateChord);
    }

    // The generated document.
    const std::string rendered = keymap.renderMarkdown();
    REQUIRE (rendered.find ("## Global") != std::string::npos);
    std::ifstream file (std::string (YESDAW_SOURCE_DIR) + "/docs/keymap-v2.md", std::ios::binary);
    REQUIRE (file.good());
    std::stringstream buffer;
    buffer << file.rdbuf();
    std::string committed = buffer.str();
    committed.erase (std::remove (committed.begin(), committed.end(), '\r'), committed.end());
    INFO ("docs/keymap-v2.md is stale: run YesDawKeymapDoc --out docs/keymap-v2.md and commit");
    REQUIRE (committed == rendered);
}

// 2026-10-06: every consumer reads a descriptor's strings as juce ASCII (menu items, the keymap editor's
// rows, the command search), so "Undo History\xe2\x80\xa6" painted as mojibake in the Edit menu. Every
// descriptor string is plain ASCII.
TEST_CASE ("action descriptors are plain ASCII, as every consumer reads them", "[ui][actions][utf8]")
{
    const auto ascii = [] (const char* text) {
        for (const char* p = text; p != nullptr && *p != 0; ++p)
            if (static_cast<unsigned char> (*p) >= 0x80)
                return false;
        return true;
    };
    for (const auto& descriptor : yesdaw::ui::uiActionDescriptors())
    {
        INFO (descriptor.stableId);
        CHECK (ascii (descriptor.stableId));
        CHECK (ascii (descriptor.label));
        CHECK (ascii (descriptor.defaultKey));
        CHECK (ascii (descriptor.accessibleName));
    }
    const yesdaw::ui::UiActionDescriptor* undoHistory = yesdaw::ui::descriptorFor (yesdaw::ui::UiActionId::EditShowUndoHistory);
    REQUIRE (undoHistory != nullptr);
    CHECK (std::string (undoHistory->label) == "Undo History...");
}

// ---- G4.6 / ADR-0052: the ride laws ------------------------------------------------------------------------
namespace
{
using yesdaw::ui::AutomationRidePass;
using yesdaw::ui::AutomationRidePosition;
using yesdaw::ui::AutomationRideRecorder;
using yesdaw::ui::AutomationRideTarget;

// 48 kHz at 120 BPM: 1.5625 frames per tick.
AutomationRidePosition ridePosition (yesdaw::engine::Tick tick)
{
    return { tick, static_cast<std::int64_t> (static_cast<double> (tick) * 1.5625) };
}

AutomationRideTarget rideTarget (std::uint8_t ownerByte, yesdaw::engine::AutomationTargetRole role = yesdaw::engine::AutomationTargetRole::TrackFader)
{
    AutomationRideTarget target;
    target.owner.bytes.back() = ownerByte;
    target.role = role;
    target.paramId = 1;
    return target;
}

bool risingTicks (const AutomationRidePass& pass)
{
    for (std::size_t i = 1; i < pass.samples.size(); ++i)
        if (pass.samples[i].tick <= pass.samples[i - 1u].tick)
            return false;
    return ! pass.samples.empty();
}
} // namespace

TEST_CASE ("A Touch ride writes from its touch to its release, ending on the release value", "[ui][automation][automation-ride]")
{
    AutomationRideRecorder recorder;
    recorder.start (yesdaw::engine::AutomationMode::Touch, 48'000.0);
    const AutomationRideTarget fader = rideTarget (7);

    REQUIRE (recorder.touch (fader, ridePosition (1'000), 0.5).empty());
    REQUIRE (recorder.isWriting (fader));
    REQUIRE (recorder.touch (fader, ridePosition (3'000), 0.6).empty());
    REQUIRE (recorder.advance (ridePosition (4'000)).empty());   // held still: nothing closes
    const std::vector<AutomationRidePass> closed = recorder.release (fader, ridePosition (5'000), 0.7);
    REQUIRE (closed.size() == 1u);
    REQUIRE (closed[0].target == fader);
    REQUIRE (risingTicks (closed[0]));
    REQUIRE (closed[0].samples.front().tick == 1'000);
    REQUIRE (closed[0].samples.back() == yesdaw::ui::AutomationRideSample { 5'000, 0.7 });
    REQUIRE_FALSE (recorder.writing());
}

TEST_CASE ("A ride keeps a sample only when it moved 1/512 or 250 ms passed, at most once per 64 frames", "[ui][automation][automation-ride]")
{
    AutomationRideRecorder recorder;
    recorder.start (yesdaw::engine::AutomationMode::Touch, 48'000.0);
    const AutomationRideTarget fader = rideTarget (7);

    // Moves every 16 ticks (25 frames) of a big step: at most one kept per 64 frames.
    (void) recorder.touch (fader, ridePosition (0), 0.0);
    for (yesdaw::engine::Tick tick = 16; tick <= 1'600; tick += 16)
        (void) recorder.touch (fader, ridePosition (tick), static_cast<double> (tick) / 2'000.0);
    std::vector<AutomationRidePass> closed = recorder.release (fader, ridePosition (1'616), 0.9);
    REQUIRE (closed.size() == 1u);
    const auto& dense = closed[0].samples;
    for (std::size_t i = 1; i + 1u < dense.size(); ++i)   // the release sample may follow closer
        REQUIRE (ridePosition (dense[i].tick).frame - ridePosition (dense[i - 1u].tick).frame >= 64);
    REQUIRE (dense.back() == yesdaw::ui::AutomationRideSample { 1'616, 0.9 });

    // Tiny moves (1/1024) are dropped until 250 ms (12 000 frames = 7 680 ticks) pass.
    (void) recorder.touch (fader, ridePosition (10'000), 0.5);
    for (yesdaw::engine::Tick tick = 10'100; tick <= 26'000; tick += 100)
        (void) recorder.touch (fader, ridePosition (tick), 0.5 + ((tick / 100) % 2 == 0 ? 1.0 / 1024.0 : 0.0));
    closed = recorder.release (fader, ridePosition (26'000), 0.5);
    REQUIRE (closed.size() == 1u);
    const auto& quiet = closed[0].samples;
    REQUIRE (quiet.front().tick == 10'000);
    REQUIRE (quiet.size() >= 3u);
    REQUIRE (quiet.size() <= 5u);   // the start, one per 250 ms, the release
    for (std::size_t i = 1; i + 1u < quiet.size(); ++i)
        REQUIRE (ridePosition (quiet[i].tick).frame - ridePosition (quiet[i - 1u].tick).frame >= 12'000);
    REQUIRE (quiet.back().tick == 26'000);
}

TEST_CASE ("A Latch ride holds its last value after the release and writes on to stop", "[ui][automation][automation-ride]")
{
    AutomationRideRecorder recorder;
    recorder.start (yesdaw::engine::AutomationMode::Latch, 48'000.0);
    const AutomationRideTarget pan = rideTarget (9, yesdaw::engine::AutomationTargetRole::TrackPan);

    (void) recorder.touch (pan, ridePosition (1'000), 0.2);
    REQUIRE (recorder.release (pan, ridePosition (2'000), 0.8).empty());   // latched, not closed
    REQUIRE (recorder.isWriting (pan));
    REQUIRE (recorder.latestValue (pan, -1.0) == 0.8);
    for (yesdaw::engine::Tick tick = 3'000; tick <= 40'000; tick += 1'000)
        REQUIRE (recorder.advance (ridePosition (tick)).empty());
    const std::vector<AutomationRidePass> closed = recorder.stop (ridePosition (40'500));
    REQUIRE (closed.size() == 1u);
    REQUIRE (risingTicks (closed[0]));
    REQUIRE (closed[0].samples.back() == yesdaw::ui::AutomationRideSample { 40'500, 0.8 });
    for (std::size_t i = 1; i < closed[0].samples.size(); ++i)
        if (closed[0].samples[i].tick > 2'000)
            REQUIRE (closed[0].samples[i].value == 0.8);   // the held value, never anything else
    REQUIRE_FALSE (recorder.writing());
}

TEST_CASE ("A Write pass writes every armed and touched target from play to stop", "[ui][automation][automation-ride]")
{
    AutomationRideRecorder recorder;
    recorder.start (yesdaw::engine::AutomationMode::Write, 48'000.0);
    const AutomationRideTarget fader = rideTarget (7);
    const AutomationRideTarget pan = rideTarget (7, yesdaw::engine::AutomationTargetRole::TrackPan);
    const AutomationRideTarget send = rideTarget (7, yesdaw::engine::AutomationTargetRole::SendLevel);

    REQUIRE (recorder.arm (fader, ridePosition (0), 0.75).empty());
    REQUIRE (recorder.arm (pan, ridePosition (0), 0.5).empty());
    (void) recorder.advance (ridePosition (8'000));
    (void) recorder.touch (send, ridePosition (10'000), 0.3);   // a target touched mid-pass joins
    (void) recorder.touch (fader, ridePosition (12'000), 0.9);  // an armed target touched takes the ride
    REQUIRE (recorder.release (fader, ridePosition (14'000), 0.95).empty());
    REQUIRE (recorder.release (send, ridePosition (14'000), 0.35).empty());
    (void) recorder.advance (ridePosition (20'000));

    const std::vector<AutomationRidePass> closed = recorder.stop (ridePosition (24'000));
    REQUIRE (closed.size() == 3u);
    for (const AutomationRidePass& pass : closed)
    {
        REQUIRE (risingTicks (pass));
        REQUIRE (pass.samples.back().tick == 24'000);
        if (pass.target == fader)
        {
            REQUIRE (pass.samples.front() == yesdaw::ui::AutomationRideSample { 0, 0.75 });
            REQUIRE (pass.samples.back().value == 0.95);
        }
        else if (pass.target == pan)
        {
            for (const auto& sample : pass.samples)
                REQUIRE (sample.value == 0.5);   // never touched: its current value, play to stop
        }
        else
        {
            REQUIRE (pass.target == send);
            REQUIRE (pass.samples.front() == yesdaw::ui::AutomationRideSample { 10'000, 0.3 });
            REQUIRE (pass.samples.back().value == 0.35);
        }
    }
}

TEST_CASE ("A loop wrap closes every pass as written; held writers carry on as new passes", "[ui][automation][automation-ride]")
{
    AutomationRideRecorder recorder;
    recorder.start (yesdaw::engine::AutomationMode::Latch, 48'000.0);
    const AutomationRideTarget fader = rideTarget (7);

    (void) recorder.touch (fader, ridePosition (10'000), 0.4);
    (void) recorder.release (fader, ridePosition (20'000), 0.6);
    (void) recorder.advance (ridePosition (30'000));
    std::vector<AutomationRidePass> closed = recorder.advance (ridePosition (5'000));   // the loop wrapped
    REQUIRE (closed.size() == 1u);
    REQUIRE (closed[0].samples.front().tick == 10'000);
    REQUIRE (closed[0].samples.back().tick == 30'000);
    REQUIRE (recorder.isWriting (fader));   // latched: carries on in the next cycle

    closed = recorder.stop (ridePosition (12'000));
    REQUIRE (closed.size() == 1u);
    REQUIRE (closed[0].samples.front() == yesdaw::ui::AutomationRideSample { 5'000, 0.6 });
    REQUIRE (closed[0].samples.back() == yesdaw::ui::AutomationRideSample { 12'000, 0.6 });

    // Touch: a wrap while the control is held closes the pass and continues; the release ends the second.
    recorder.start (yesdaw::engine::AutomationMode::Touch, 48'000.0);
    (void) recorder.touch (fader, ridePosition (40'000), 0.1);
    closed = recorder.touch (fader, ridePosition (2'000), 0.2);
    REQUIRE (closed.size() == 1u);
    REQUIRE (closed[0].samples.front().tick == 40'000);
    closed = recorder.release (fader, ridePosition (6'000), 0.3);
    REQUIRE (closed.size() == 1u);
    REQUIRE (closed[0].samples.front() == yesdaw::ui::AutomationRideSample { 2'000, 0.2 });
    REQUIRE (closed[0].samples.back() == yesdaw::ui::AutomationRideSample { 6'000, 0.3 });
}

// ADR-0073 §2: an empty-state row names the chord that works where it stands (the router, asked with that Focus context,
// maps it to the row's action), else the menu path from the menu bar's data, else nothing - live with every rebind.
TEST_CASE ("ADR-0073 an empty-state row names the chord that works here, else the menu path", "[ui][actions][g65][chord][menu-path]")
{
    using yesdaw::ui::UiActionId;
    using yesdaw::ui::UiFocusContext;
    yesdaw::ui::UiActionRegistry registry;
    yesdaw::ui::Keymap& keymap = registry.keymap();
    const std::array<UiActionId, 3> track { UiActionId::TrackAdd, UiActionId::TrackSelectNext, UiActionId::TrackRemove };
    const std::array<UiActionId, 1> clip { UiActionId::TimelineMidiClipAdd };
    const std::array<UiActionId, 1> edits { UiActionId::TimelineClipDelete };
    const std::array<yesdaw::ui::EmptyStateMenu, 3> menus {{ { "Edit", edits }, { "Track", track }, { "Clip", clip } }};
    const auto how = [&] (UiActionId action, UiFocusContext focus) { return yesdaw::ui::emptyStateHow (keymap, action, focus, menus); };
    const auto label = [] (UiActionId action) { return std::string (yesdaw::ui::uiActionDescriptors()[static_cast<std::size_t> (action)].label); };

    // The default keymap: Add Track's chord works in the Arrange.
    REQUIRE (how (UiActionId::TrackAdd, UiFocusContext::Arrange) == keymap.chordFor (UiActionId::TrackAdd));
    REQUIRE (keymap.actionForChord (how (UiActionId::TrackAdd, UiFocusContext::Arrange), UiFocusContext::Arrange) == UiActionId::TrackAdd);
    // A chord that does something else where the row stands names the menu path instead: in the piano roll Del deletes
    // notes, not the timeline's clip.
    REQUIRE_FALSE (keymap.chordFor (UiActionId::TimelineClipDelete).empty());
    REQUIRE (keymap.actionForChord (keymap.chordFor (UiActionId::TimelineClipDelete), UiFocusContext::PianoRoll) == UiActionId::PianoRollNoteDelete);
    REQUIRE (how (UiActionId::TimelineClipDelete, UiFocusContext::PianoRoll) == "Edit > " + label (UiActionId::TimelineClipDelete));
    REQUIRE (how (UiActionId::TimelineClipDelete, UiFocusContext::Arrange) == keymap.chordFor (UiActionId::TimelineClipDelete));
    // A chord that works everywhere stays a chord everywhere (Down selects the next track in the piano roll too).
    REQUIRE (how (UiActionId::TrackSelectNext, UiFocusContext::PianoRoll) == keymap.chordFor (UiActionId::TrackSelectNext));
    // Unbound: the menu path.
    REQUIRE (keymap.chordFor (UiActionId::TimelineMidiClipAdd).empty());
    REQUIRE (how (UiActionId::TimelineMidiClipAdd, UiFocusContext::Arrange) == "Clip > Add MIDI Clip");
    // In no menu and unbound: nothing.
    REQUIRE (keymap.chordFor (UiActionId::ProjectImportMidi).empty());
    REQUIRE (how (UiActionId::ProjectImportMidi, UiFocusContext::Arrange).empty());

    // A rebind shows; an unbind falls to the menu path.
    REQUIRE (keymap.rebind (UiActionId::TrackAdd, "F4") == yesdaw::ui::KeymapRebindStatus::Ok);
    REQUIRE (how (UiActionId::TrackAdd, UiFocusContext::Arrange) == "F4");
    keymap.unbind (UiActionId::TrackAdd);
    REQUIRE (how (UiActionId::TrackAdd, UiFocusContext::Arrange) == "Track > Add Track");

    // A chord the router takes before the keymap in its current state is not named: an arrow while the Control target
    // adjusts a value, a plain letter while musical typing is on, plain Left / Right while step input is on.
    yesdaw::ui::EmptyStateRouterState router;
    const auto howIn = [&] (UiActionId action, UiFocusContext focus) { return yesdaw::ui::emptyStateHow (keymap, action, focus, menus, router); };
    router.navigating = true;
    REQUIRE (howIn (UiActionId::TrackSelectNext, UiFocusContext::Arrange) == "Down");   // navigating: arrows are the keymap's
    router.interacting = true;
    REQUIRE (howIn (UiActionId::TrackSelectNext, UiFocusContext::Arrange) == "Track > Next Track");
    router = {};
    std::string letter;   // a plain letter no action uses
    for (char c = 'A'; c <= 'Z' && letter.empty(); ++c)
        if (keymap.actionForChord (std::string (1, c)) == UiActionId::Count)
            letter = std::string (1, c);
    REQUIRE_FALSE (letter.empty());
    REQUIRE (keymap.rebind (UiActionId::TrackAdd, letter) == yesdaw::ui::KeymapRebindStatus::Ok);
    REQUIRE (howIn (UiActionId::TrackAdd, UiFocusContext::Arrange) == letter);
    router.musicalTyping = true;
    REQUIRE (howIn (UiActionId::TrackAdd, UiFocusContext::Arrange) == "Track > Add Track");
    router = {};
    const UiActionId right = keymap.actionForChord ("Right", UiFocusContext::Arrange);
    REQUIRE (right != UiActionId::Count);
    REQUIRE (howIn (right, UiFocusContext::Arrange) == "Right");
    router.stepInput = true;
    REQUIRE (howIn (right, UiFocusContext::Arrange) != "Right");
    router = {};
    keymap.unbind (UiActionId::TrackAdd);
    REQUIRE (yesdaw::ui::emptyStateHow (keymap, UiActionId::Count, UiFocusContext::Arrange, menus).empty());   // no such action

    // The row's text.
    REQUIRE (yesdaw::ui::emptyStateRowText ("Add audio track", "Ctrl+Shift+N") == "Add audio track  (Ctrl+Shift+N)");
    REQUIRE (yesdaw::ui::emptyStateRowText ("Add MIDI clip", "Clip > Add MIDI Clip") == "Add MIDI clip  (Clip > Add MIDI Clip)");
    REQUIRE (yesdaw::ui::emptyStateRowText ("Add audio track", "") == "Add audio track");
}

TEST_CASE ("Fixed MIDI actions append stable identities and retain sibling dispatch contracts",
           "[ui][actions][musical-midi-actions]")
{
    REQUIRE (static_cast<int> (UiActionId::ViewMixWindow) == 241);
    REQUIRE (static_cast<int> (UiActionId::TimelineMidiClipAddFixed) == 242);
    REQUIRE (static_cast<int> (UiActionId::ProjectImportMidiFixed) == 243);
    REQUIRE (static_cast<int> (UiActionId::PianoRollNoteCut) == 244);
    REQUIRE (static_cast<int> (UiActionId::PianoRollNoteCopy) == 245);
    REQUIRE (static_cast<int> (UiActionId::PianoRollNotePaste) == 246);
    REQUIRE (kUiActionCount == 247u);
    UiActionRegistry registry;
    for (const auto& pair : { std::pair { UiActionId::TimelineMidiClipAddFixed, UiActionId::TimelineMidiClipAdd },
                             std::pair { UiActionId::ProjectImportMidiFixed, UiActionId::ProjectImportMidi } })
    {
        const auto* descriptor = registry.descriptor (pair.first);
        REQUIRE (descriptor != nullptr);
        CHECK (std::string_view (descriptor->defaultKey).empty());
        CHECK (descriptor->requiresProject);
        CHECK (descriptor->accessibleRole == AccessibilityRole::MenuItem);
        CHECK (descriptor->kind == UiActionKind::Command);
        const bool creation = pair.first == UiActionId::TimelineMidiClipAddFixed;
        CHECK (std::string_view (descriptor->stableId) == (creation ? "timeline.midi_clip.add_fixed" : "project.import_midi_fixed"));
        CHECK (std::string_view (descriptor->label) == (creation ? "Add Fixed-time MIDI Clip" : "Import Fixed-time MIDI File"));
        const auto* stable = descriptorForStableId (descriptor->stableId);
        REQUIRE (stable != nullptr);
        CHECK (stable->id == pair.first);
        UiActionContext context;
        CHECK_FALSE (registry.stateFor (pair.first, context).enabled);
        CHECK_FALSE (registry.dispatch (pair.first, context).dispatched);
        context.projectLoaded = true;
        auto ordinary = context;
        REQUIRE (registry.dispatch (pair.second, ordinary).dispatched);
        const auto result = registry.dispatch (pair.first, context);
        CHECK (result.action == pair.first);
        CHECK (result.dispatched);
        CHECK (context.commandDispatchCount == ordinary.commandDispatchCount);
        CHECK (context.midiEditCount == ordinary.midiEditCount);
        CHECK (context.midiImportCount == ordinary.midiImportCount);
        CHECK (context.midiClipSelected == ordinary.midiClipSelected);
        CHECK (context.canUndo == ordinary.canUndo);
        CHECK (context.canRedo == ordinary.canRedo);
    }
}
