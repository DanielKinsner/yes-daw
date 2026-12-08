cmake_minimum_required(VERSION 3.25)
project(YesDaw VERSION 0.1.0 LANGUAGES C CXX)

# H17: git-describe version stamp, shared by the YesDawSelfCheck CLI and the YesDaw GUI app (both are
# compiled with -DYESDAW_VERSION_STRING="${YESDAW_GIT_VERSION}"). Best-effort at configure time; falls
# back to the numeric project version above when git is unavailable (e.g. an exported tarball). The
# bare 0.0.0 placeholder is gone: the numeric metadata is 0.1.0 (alpha) and the runtime version the
# apps report is the precise git-describe string.
execute_process(
  COMMAND git describe --tags --always --dirty
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
  OUTPUT_VARIABLE YESDAW_GIT_VERSION
  OUTPUT_STRIP_TRAILING_WHITESPACE
  ERROR_QUIET)
if(NOT YESDAW_GIT_VERSION)
  set(YESDAW_GIT_VERSION "${PROJECT_VERSION}")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)   # clang-format / clang-tidy / editors consume this

# YESDAW_BUILD_APPS=OFF configures ONLY the pure Catch2 test (no JUCE) — used by the RTSan CI leg so
# it needs neither the JUCE clone nor the X11/ALSA dev libs that JUCE's GUI/audio modules require.
option(YESDAW_LISTENING_BUILD "Enable Musical audio full Open in the listening test app" OFF)
option(YESDAW_BUILD_APPS "Build the JUCE GUI app + soak tool (off => pure-test-only)" ON)
option(YESDAW_DIAGNOSTIC_TIMELINE_PAINT_PROFILE
  "Instrument only YesDawTimelineGpuCheck; CTest must execute it (diagnostic timings are not clean evidence)" OFF)
# Always regenerate: switching an existing diagnostic directory to pure tests must disable its hooks.
configure_file(tools/timeline-paint-CTestCustom.cmake.in CTestCustom.cmake @ONLY)

# YESDAW_SANITIZER plumbs in the RTSan CI leg (-fsanitize=realtime) that enforces
# "the audio thread never allocates/locks".
option(YESDAW_SANITIZER "asan | undefined | thread | realtime  (empty = off)" "")

# --- Dependencies (fetched + pinned to a tag; bump deliberately) ------------------
# SYSTEM demotes their headers to -isystem / /external:I, so our warnings-as-errors
# (yesdaw_harden below) applies to OUR code only and never trips on a JUCE/Catch2 header.
include(FetchContent)
FetchContent_Declare(Catch2
  GIT_REPOSITORY https://github.com/catchorg/Catch2.git
  GIT_TAG        v3.7.1
  GIT_SHALLOW    TRUE
  SYSTEM)
FetchContent_Declare(JUCE
  GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
  GIT_TAG        8.0.4
  GIT_SHALLOW    TRUE
  SYSTEM)
# choc: header-only, ISC. We use choc::fifo::SingleReaderSingleWriterFIFO as the ONE sanctioned
# lock-free SPSC primitive (ADR-0006 / deepening-notes ADOPT #1 — "do not hand-roll three"). Pinned by
# commit (no semver tags upstream); GIT_SHALLOW FALSE so the exact SHA stays fetchable as HEAD moves.
# Pure C++, so it is fetched on the RTSan/TSan legs too (it carries no JUCE/X11/ALSA dependency).
FetchContent_Declare(choc
  GIT_REPOSITORY https://github.com/Tracktion/choc.git
  GIT_TAG        5685fb59db9e60d31a35df7bff0ce7967beaaf25
  GIT_SHALLOW    FALSE
  SYSTEM)
FetchContent_Declare(sqlite3
  URL       https://www.sqlite.org/2026/sqlite-amalgamation-3530200.zip
  URL_HASH SHA3_256=81142986038e18f96c4a54e1a72562ae17e502a916f2a7701eff43388cbf1a40
  SYSTEM)
FetchContent_Declare(libebur128
  GIT_REPOSITORY https://github.com/jiixyj/libebur128.git
  GIT_TAG        v1.2.6
  GIT_SHALLOW    TRUE
  SYSTEM)
FetchContent_Declare(signalsmith_stretch
  GIT_REPOSITORY https://github.com/Signalsmith-Audio/signalsmith-stretch.git
  GIT_TAG        44c8f865af9da8c29cc4a70a2d5a3ec83639c711
  GIT_SHALLOW    FALSE
  SOURCE_SUBDIR  cmake-do-not-add
  SYSTEM)

set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build static dependencies" FORCE)
set(ENABLE_TESTS OFF CACHE BOOL "Do not build libebur128 tests" FORCE)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

if (YESDAW_BUILD_APPS)
  FetchContent_MakeAvailable(JUCE Catch2 choc sqlite3 libebur128 signalsmith_stretch)
else()
  FetchContent_MakeAvailable(Catch2 choc sqlite3 libebur128 signalsmith_stretch)   # RTSan/TSan leg: skip the JUCE clone, still get choc
endif()

# ADR-0053: the app model meters the live mix (a streaming libebur128 state, message thread only), so every
# target that compiles UiAppModel.h links this (SYSTEM: the library's header warnings are not ours).
add_library(yesdaw_loudness INTERFACE)
target_include_directories(yesdaw_loudness SYSTEM INTERFACE ${libebur128_SOURCE_DIR}/ebur128)
target_link_libraries(yesdaw_loudness INTERFACE ebur128)

# G2.9: the engine's clip resolver prepares stretched Clips (ADR-0030), so every target that
# includes OfflineRenderer.h sees the pinned Signalsmith header (SYSTEM: its warnings are not ours).
include_directories(SYSTEM ${signalsmith_stretch_SOURCE_DIR})

# ADR-0054: JUCE's own MP3 decoder (off by default) — one setting for every target that compiles
# juce_audio_formats, so the module is configured the same everywhere (no encoder).
add_compile_definitions(JUCE_USE_MP3AUDIOFORMAT=1)

add_library(sqlite3_amalgamation STATIC ${sqlite3_SOURCE_DIR}/sqlite3.c)
target_include_directories(sqlite3_amalgamation SYSTEM PUBLIC ${sqlite3_SOURCE_DIR})
target_compile_definitions(sqlite3_amalgamation PRIVATE
  SQLITE_DQS=0
  SQLITE_OMIT_LOAD_EXTENSION
  SQLITE_THREADSAFE=1)

# --- Hardening: warnings-as-errors on OUR code only + an optional sanitizer --------
# CLAUDE.md makes warnings-as-errors a mechanical gate. JUCE/Catch2 are SYSTEM (above),
# so only our own code is held to the bar.

function(yesdaw_harden target)
  if (MSVC)
    target_compile_options(${target} PRIVATE /W4)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra)
  endif()

  if (YESDAW_SANITIZER)
    # The sanitizer leg's job is RUNTIME real-time safety, not warning-cleanliness (the normal matrix
    # already enforces warnings-as-errors). We deliberately do NOT add -Werror here: the
    # [[clang::nonblocking]] attribute turns on a *static* -Wfunction-effects check that flags any call
    # to an unannotated function (std::sin, std::min, ...), which is too strict for RT-safe stdlib math.
    # RTSan's runtime detection — which actually intercepts allocations/locks/syscalls — is the gate.
    target_compile_options(${target} PRIVATE -fsanitize=${YESDAW_SANITIZER} -fno-omit-frame-pointer)
    target_link_options   (${target} PRIVATE -fsanitize=${YESDAW_SANITIZER})
    if (YESDAW_SANITIZER STREQUAL "realtime")
      # Bind all symbols at load time. Otherwise the FIRST call to a lazily-resolved libm symbol
      # (std::sin) runs the dynamic linker's PLT resolver INSIDE the [[clang::nonblocking]] hot path,
      # and RTSan flags that resolver's internal lock — an intermittent false failure that surfaced
      # only depending on Catch2's randomized test order.
      target_link_options(${target} PRIVATE -Wl,-z,now)
    endif()
  elseif (MSVC)
    target_compile_options(${target} PRIVATE /WX)
  else()
    target_compile_options(${target} PRIVATE -Werror)
  endif()
endfunction()

# Project headers under src/ are includable as "dsp/SineSource.h".
set(YESDAW_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/src)

if (YESDAW_BUILD_APPS)

# --- H0 spike app (throwaway GUI; proves device I/O + the build) ------------------
juce_add_gui_app(YesDaw
  PRODUCT_NAME "YesDaw"
  COMPANY_NAME "YesDaw")

# Plan §5.1 cp2: the shell is one class declared in src/ui/MainComponentShell.h and defined by domain.
set(YESDAW_SHELL_SOURCES
  src/ui/DesktopAudioStartup.cpp
  src/ui/KeyTimeModifiers.cpp
  src/ui/MainComponent.cpp
  src/ui/MainComponentArrange.cpp
  src/ui/MainComponentBrowser.cpp
  src/ui/MainComponentProject.cpp
  src/ui/MainComponentCommands.cpp
  src/ui/MainComponentControls.cpp
  src/ui/MainComponentInspector.cpp
  src/ui/MainComponentMixer.cpp
  src/ui/MainComponentPianoRoll.cpp
  src/ui/MainComponentProbe.cpp)
target_sources(YesDaw PRIVATE src/Main.cpp ${YESDAW_SHELL_SOURCES})
target_include_directories(YesDaw PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDaw SYSTEM PRIVATE ${choc_SOURCE_DIR})

target_compile_definitions(YesDaw PRIVATE
  $<$<BOOL:${YESDAW_LISTENING_BUILD}>:YESDAW_LISTENING_BUILD=1>
  JUCE_WEB_BROWSER=0
  JUCE_USE_CURL=0
  JUCE_MODAL_LOOPS_PERMITTED=0   # ADR-0077 rule 1: no blocking dialog call in the app; the test harnesses keep 1
  JUCE_APPLICATION_NAME_STRING="$<TARGET_PROPERTY:YesDaw,JUCE_PRODUCT_NAME>"
  JUCE_APPLICATION_VERSION_STRING="$<TARGET_PROPERTY:YesDaw,JUCE_VERSION>"
  YESDAW_VERSION_STRING="${YESDAW_GIT_VERSION}")

target_link_libraries(YesDaw
  PRIVATE
    sqlite3_amalgamation
    juce::juce_audio_devices
    juce::juce_audio_formats
    juce::juce_gui_extra
    juce::juce_recommended_config_flags)

yesdaw_harden(YesDaw)

# --- Real-machine soak (H0 exit gate; built everywhere, RUN by the owner on real hardware) ---
# Console app, links only juce_audio_devices (no GUI -> ALSA-only on Linux). CI compile-checks it on
# all three OSes; it is never run in CI (no audio device). See tools/soak.sh.
juce_add_console_app(YesDawSoak PRODUCT_NAME "YesDawSoak")
target_sources(YesDawSoak PRIVATE tools/soak/SoakMain.cpp)
target_include_directories(YesDawSoak PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawSoak SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_compile_definitions(YesDawSoak PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(YesDawSoak
  PRIVATE
    juce::juce_audio_devices
    juce::juce_recommended_config_flags)
yesdaw_harden(YesDawSoak)

# --- Headless self-check (H17 CP1; console app, mechanical PASS/FAIL, no device/display) ---
# Mirrors YesDawSoak: a console app so stdout is clean on all three OSes (a GUI-subsystem exe can't
# reliably print to a Windows console). Slice 1 opens a .yesdaw bundle, reads the snapshot, and
# validates it; render (slice 2) + export round-trip (slice 3) build on this. Compile-checked in CI
# on all three OSes once merged; safe to run anywhere (no device/display).
juce_add_console_app(YesDawSelfCheck PRODUCT_NAME "YesDawSelfCheck")
target_sources(YesDawSelfCheck PRIVATE src/app/SelfCheckMain.cpp)
target_include_directories(YesDawSelfCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawSelfCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_include_directories(YesDawSelfCheck SYSTEM PRIVATE ${libebur128_SOURCE_DIR}/ebur128)
target_compile_definitions(YesDawSelfCheck PRIVATE
  JUCE_WEB_BROWSER=0
  JUCE_USE_CURL=0
  YESDAW_VERSION_STRING="${YESDAW_GIT_VERSION}")
target_link_libraries(YesDawSelfCheck
  PRIVATE
    sqlite3_amalgamation
    juce::juce_audio_formats
    ebur128
    juce::juce_recommended_config_flags)
yesdaw_harden(YesDawSelfCheck)

endif() # YESDAW_BUILD_APPS

# --- Headless DSP self-check (the mechanical gate; runs in CI, no device/display) ---
# Pure C++ + Catch2 — depends ONLY on src/dsp, never on JUCE — so it builds/runs fast anywhere.
enable_testing()

# std::thread in the Runtime stress test needs the platform threads library (pthread on Linux/macOS).
find_package(Threads REQUIRED)

if (YESDAW_BUILD_APPS)
  # --- Plugin host worker (H3; ADR-0015 process-model shell) ---
  # This is only the child executable boundary. It owns JUCE plugin-hosting modules; the engine/pure
  # targets stay hosting-free and the layering assertion near the end of this file enforces that.
  juce_add_console_app(YesDawPluginHost PRODUCT_NAME "YesDawPluginHost")
  target_sources(YesDawPluginHost PRIVATE src/plugin_host/PluginHostMain.cpp)
  target_include_directories(YesDawPluginHost PRIVATE ${YESDAW_SRC_DIR})
  target_compile_definitions(YesDawPluginHost PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST=0
    JUCE_PLUGINHOST_VST3=1
    JUCE_PLUGINHOST_AU=$<IF:$<PLATFORM_ID:Darwin>,1,0>
    JUCE_PLUGINHOST_LADSPA=0
    JUCE_PLUGINHOST_LV2=0)
  target_link_libraries(YesDawPluginHost
    PRIVATE
      juce::juce_audio_processors
      juce::juce_recommended_config_flags)
  if (APPLE)
    target_link_libraries(YesDawPluginHost PRIVATE "-framework AudioUnit" "-framework CoreAudioKit")
  endif()
  yesdaw_harden(YesDawPluginHost)
  add_test(NAME YesDawPluginHostSelfCheck COMMAND $<TARGET_FILE:YesDawPluginHost> --self-check)

  # --- H17 CP1: runtime behavior gate for YesDawSelfCheck (compiling is not "works") ---
  # Prove the self-check actually loads + validates a real bundle and exits 0 (PASS), that --version
  # exits 0, and — the implementer-brief #8 negative control landing in the same change — that a path
  # which is NOT a valid bundle is rejected (non-zero). Uses the committed schema-v8 fixture; pure
  # load/validate, so no audio device or display is needed and it runs on every desktop CI leg. Opening
  # an older schema migrates it, so self-check a build-tree copy and never mutate the committed fixture.
  set(YESDAW_SELFCHECK_STUB_FIXTURE_ROOT "${CMAKE_CURRENT_BINARY_DIR}/selfcheck-fixtures")
  file(COPY "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/h15_cp1_automation_schema_v8.yesdaw"
       DESTINATION "${YESDAW_SELFCHECK_STUB_FIXTURE_ROOT}")
  set(YESDAW_SELFCHECK_STUB_FIXTURE
      "${YESDAW_SELFCHECK_STUB_FIXTURE_ROOT}/h15_cp1_automation_schema_v8.yesdaw")
  add_test(NAME YesDawSelfCheckVersion COMMAND $<TARGET_FILE:YesDawSelfCheck> --version)
  # The committed schema fixtures ship STUB (9-byte) asset files, not audio, so a full --selfcheck
  # (which renders) correctly REJECTS them at asset-decode: a schema-valid bundle whose audio is
  # missing/corrupt must not PASS. The render happy-path is proven by the YesDawSelfCheckTest Catch2
  # target below, which generates a real bundle from the sine WAV fixture.
  add_test(NAME YesDawSelfCheckStubAssetRejected
           COMMAND $<TARGET_FILE:YesDawSelfCheck> --selfcheck
                   ${YESDAW_SELFCHECK_STUB_FIXTURE})
  set_tests_properties(YesDawSelfCheckStubAssetRejected PROPERTIES WILL_FAIL TRUE)
  # Negative control: an existing directory that is NOT a .yesdaw bundle (no project.db) must be
  # rejected by openExistingBundle -> exit non-zero. Guards the "corrupted/invalid bundle is caught"
  # claim so a always-PASS self-check can't slip through.
  add_test(NAME YesDawSelfCheckRejectsNonBundle
           COMMAND $<TARGET_FILE:YesDawSelfCheck> --selfcheck ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures)
  set_tests_properties(YesDawSelfCheckRejectsNonBundle PROPERTIES WILL_FAIL TRUE)

  # --- Plugin host coordinator launch/handshake shell (H3; ADR-0015 control lane) ---
  # The coordinator owns process launch + JUCE's control message channel, but not plugin-hosting modules.
  # This self-check proves the worker boundary with a ready/echo handshake, RT-lane identity transfer,
  # and the worker pollOnce path through the hosted synthetic AudioProcessor. No scanner, blacklist/cache,
  # plugin watchdog policy, or UI embedding is introduced here.
  juce_add_console_app(YesDawPluginHostCoordinatorCheck PRODUCT_NAME "YesDawPluginHostCoordinatorCheck")
  target_sources(YesDawPluginHostCoordinatorCheck PRIVATE src/plugin_host/PluginHostCoordinatorCheck.cpp)
  target_include_directories(YesDawPluginHostCoordinatorCheck PRIVATE ${YESDAW_SRC_DIR})
  target_include_directories(YesDawPluginHostCoordinatorCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
  target_compile_definitions(YesDawPluginHostCoordinatorCheck PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
  target_link_libraries(YesDawPluginHostCoordinatorCheck
    PRIVATE
      juce::juce_events
      juce::juce_recommended_config_flags)
  add_dependencies(YesDawPluginHostCoordinatorCheck YesDawPluginHost)
  yesdaw_harden(YesDawPluginHostCoordinatorCheck)
  add_test(NAME YesDawPluginHostCoordinatorCheck
           COMMAND $<TARGET_FILE:YesDawPluginHostCoordinatorCheck> $<TARGET_FILE:YesDawPluginHost>)

  # --- H3 close-out exit gate ----------------------------------------------------
  # The H3 finish line: a blocking ctest that runs the in-repo synthetic plugin as a real hosted
  # juce::AudioProcessor in the worker child (OS shared-memory RT lane, real child-side crash/hang
  # isolation, persistent blacklist, opaque-state round-trip). Plain add_test — no [!shouldfail].
  add_executable(YesDawHostIsolationCheck tests/host_isolation_tests.cpp)
  target_include_directories(YesDawHostIsolationCheck PRIVATE ${YESDAW_SRC_DIR})
  target_include_directories(YesDawHostIsolationCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
  target_compile_definitions(YesDawHostIsolationCheck PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
  target_link_libraries(YesDawHostIsolationCheck PRIVATE Catch2::Catch2WithMain juce::juce_events sqlite3_amalgamation)
  add_dependencies(YesDawHostIsolationCheck YesDawPluginHost)
  yesdaw_harden(YesDawHostIsolationCheck)
  add_test(NAME YesDawHostIsolationCheck
           COMMAND ${CMAKE_COMMAND} -E env
                   "YESDAW_PLUGIN_HOST_PATH=$<TARGET_FILE:YesDawPluginHost>"
                   $<TARGET_FILE:YesDawHostIsolationCheck>)

  # --- Reality-lane Smoke 2: one real plugin across the worker boundary (M14; ADR-0037) ---
  # YesDawPluginSmoke launches the worker, loads ONE named plugin into it, processes real blocks
  # through the OS-shared-memory RT lane, and self-asserts liveness, finiteness, actual processing
  # and an opaque-state round-trip. CI compiles it, pins --version, and runs the WHOLE
  # load -> process -> assert path against the in-repo synthetic worker plugin; the real-VST3 run is
  # the owner-machine action (tools/plugin-smoke.ps1). Deliberately NOT hosting: no scanner, no
  # plugin identity/blacklist surface, no parameter surface, no editor.
  juce_add_console_app(YesDawPluginSmoke PRODUCT_NAME "YesDawPluginSmoke")
  target_sources(YesDawPluginSmoke PRIVATE tools/plugin/PluginSmokeMain.cpp)
  target_include_directories(YesDawPluginSmoke PRIVATE ${YESDAW_SRC_DIR})
  target_include_directories(YesDawPluginSmoke SYSTEM PRIVATE ${choc_SOURCE_DIR})
  target_compile_definitions(YesDawPluginSmoke PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    YESDAW_VERSION_STRING="${YESDAW_GIT_VERSION}")
  target_link_libraries(YesDawPluginSmoke
    PRIVATE
      juce::juce_events
      juce::juce_recommended_config_flags)
  add_dependencies(YesDawPluginSmoke YesDawPluginHost)
  yesdaw_harden(YesDawPluginSmoke)
  add_test(NAME YesDawPluginSmokeVersion COMMAND $<TARGET_FILE:YesDawPluginSmoke> --version)
  set_tests_properties(YesDawPluginSmokeVersion PROPERTIES
    PASS_REGULAR_EXPRESSION "YesDawPluginSmoke ${YESDAW_GIT_VERSION}")
  add_test(NAME YesDawPluginSmokeSynthetic
           COMMAND $<TARGET_FILE:YesDawPluginSmoke>
                   --worker $<TARGET_FILE:YesDawPluginHost> --synthetic)
endif()

add_executable(YesDawCheck tests/dsp_tests.cpp)
target_include_directories(YesDawCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawCheck PRIVATE Catch2::Catch2)

# Absolute path to the golden so the test doesn't depend on ctest's working directory.
target_compile_definitions(YesDawCheck PRIVATE
  YESDAW_GOLDEN_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/sine_440_48k.csv")

yesdaw_harden(YesDawCheck)

list(APPEND CMAKE_MODULE_PATH ${catch2_SOURCE_DIR}/extras)
include(Catch)
catch_discover_tests(YesDawCheck)

# --- Timeline layout check (spike #2; pure viewport virtualization, no JUCE/GPU) ---
add_executable(YesDawUiCheck tests/timeline_tests.cpp)
target_include_directories(YesDawUiCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawUiCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawUiCheck)
catch_discover_tests(YesDawUiCheck)

# --- UI action registry check (H11; app shell command/keymap/accessibility seam) ---
add_executable(YesDawUiActionCheck tests/ui_action_tests.cpp)
target_include_directories(YesDawUiActionCheck PRIVATE ${YESDAW_SRC_DIR})
target_compile_definitions(YesDawUiActionCheck PRIVATE
  YESDAW_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(YesDawUiActionCheck PRIVATE Catch2::Catch2WithMain)

# --- G1.1: the keymap document generator (docs/keymap-v2.md is generated, gated by [keymap-v2]) ---
add_executable(YesDawKeymapDoc tools/keymap/KeymapDocMain.cpp)
target_include_directories(YesDawKeymapDoc PRIVATE ${YESDAW_SRC_DIR})
yesdaw_harden(YesDawKeymapDoc)
yesdaw_harden(YesDawUiActionCheck)
add_test(NAME YesDawUiActionCheck COMMAND $<TARGET_FILE:YesDawUiActionCheck>)

# --- UI theme token audit (H16 CP1; raw color source scan with negative control) ---
add_executable(YesDawThemeAuditCheck tests/theme_audit_tests.cpp)
target_compile_definitions(YesDawThemeAuditCheck PRIVATE
  YESDAW_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(YesDawThemeAuditCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawThemeAuditCheck)
add_test(NAME YesDawThemeAuditCheck COMMAND $<TARGET_FILE:YesDawThemeAuditCheck>)

# --- Waveform cache service check (H16 CP2a; worker-thread build + negative control) ---
add_executable(YesDawWaveformCacheCheck tests/waveform_cache_service_tests.cpp)
target_include_directories(YesDawWaveformCacheCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawWaveformCacheCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawWaveformCacheCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation)
if (YESDAW_BUILD_APPS)
  target_compile_definitions(YesDawWaveformCacheCheck PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    YESDAW_WAVEFORM_CACHE_PAINT_TESTS=1)
  target_link_libraries(YesDawWaveformCacheCheck
    PRIVATE
      juce::juce_gui_basics
      juce::juce_recommended_config_flags)
endif()
yesdaw_harden(YesDawWaveformCacheCheck)
add_test(NAME YesDawWaveformCacheCheck COMMAND $<TARGET_FILE:YesDawWaveformCacheCheck>)

# --- App smoke check (H11; Project bundle load -> action IDs -> playback transport) ---
add_executable(YesDawAppSmokeCheck tests/app_smoke_tests.cpp tests/musical_audio_open_tests.cpp)
target_compile_definitions(YesDawAppSmokeCheck PRIVATE YESDAW_LISTENING_BUILD=1)
target_include_directories(YesDawAppSmokeCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawAppSmokeCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawAppSmokeCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation)
target_compile_options(YesDawAppSmokeCheck PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/bigobj>)
yesdaw_harden(YesDawAppSmokeCheck)
add_test(NAME YesDawAppSmokeCheck COMMAND $<TARGET_FILE:YesDawAppSmokeCheck>)

# --- Accessibility parity check (H11; visible controls/regions -> role/name/key/action backing) ---
add_executable(YesDawAccessibilityCheck tests/accessibility_tests.cpp)
target_include_directories(YesDawAccessibilityCheck PRIVATE ${YESDAW_SRC_DIR})
target_compile_definitions(YesDawAccessibilityCheck PRIVATE
  YESDAW_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(YesDawAccessibilityCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawAccessibilityCheck)
add_test(NAME YesDawAccessibilityCheck COMMAND $<TARGET_FILE:YesDawAccessibilityCheck>)

if (YESDAW_BUILD_APPS)
  # --- UI input harness (H12; shipped MainComponent real-Component activation) ---
  juce_add_console_app(YesDawUiInputCheck PRODUCT_NAME "YesDawUiInputCheck")
  target_sources(YesDawUiInputCheck PRIVATE tests/ui_input_tests.cpp tests/ui_saveas_tests.cpp tests/ui_project_load_tests.cpp tests/ui_canvas_cache_tests.cpp tests/audio_import_tests.cpp tests/cross_rate_tests.cpp tests/browser_tests.cpp tests/export_tests.cpp tests/asset_sharing_tests.cpp tests/project_lifecycle_tests.cpp tests/preferences_tests.cpp tests/relink_tests.cpp tests/token_contrast_tests.cpp ${YESDAW_SHELL_SOURCES})
  target_include_directories(YesDawUiInputCheck PRIVATE ${YESDAW_SRC_DIR})
  target_include_directories(YesDawUiInputCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
  target_compile_definitions(YesDawUiInputCheck PRIVATE
    YESDAW_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"   # ADR-0063: the token gate reads UiTheme.h and src/ui
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_MODAL_LOOPS_PERMITTED=1
    YESDAW_WAV_FIXTURE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/sine_440_48k_mono.wav"
    YESDAW_IMPORT_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/import"   # ADR-0054
    # Close-out unit 3: test-only persistence seams, defined for the WHOLE target so every translation unit (the shell
    # sources this target compiles too) sees one definition of each header; the shipped app is built without them.
    YESDAW_PERSISTENCE_TEST_HOOKS=1)
  target_link_libraries(YesDawUiInputCheck
    PRIVATE
      Catch2::Catch2WithMain
      sqlite3_amalgamation
      juce::juce_audio_devices
      juce::juce_audio_formats
      juce::juce_gui_extra
      juce::juce_recommended_config_flags)
  yesdaw_harden(YesDawUiInputCheck)
  add_test(NAME YesDawUiInputCheck COMMAND $<TARGET_FILE:YesDawUiInputCheck>)
  # ADR-0057: the key-time modifier gate (a queued chord through JUCE's real window procedure on Windows).
  target_sources(YesDawUiInputCheck PRIVATE tests/key_time_modifier_tests.cpp)

  # --- State probe gate (G0.1; ADR-0046 §10) -------------------------------------------
  # The debug-only JSON snapshot the Session drive reads: schema version, required sections,
  # element ids in the layout map (widgets by id, lanes, clips by hex id), and the "never in a
  # normal launch" law. Built the same way as the UI input harness (real MainComponent).
  juce_add_console_app(YesDawStateProbeCheck PRODUCT_NAME "YesDawStateProbeCheck")
  target_sources(YesDawStateProbeCheck PRIVATE tests/state_probe_tests.cpp ${YESDAW_SHELL_SOURCES})
  target_include_directories(YesDawStateProbeCheck PRIVATE ${YESDAW_SRC_DIR})
  target_include_directories(YesDawStateProbeCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
  target_compile_definitions(YesDawStateProbeCheck PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_MODAL_LOOPS_PERMITTED=1
    YESDAW_WAV_FIXTURE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/sine_440_48k_mono.wav")
  target_link_libraries(YesDawStateProbeCheck
    PRIVATE
      Catch2::Catch2WithMain
      sqlite3_amalgamation
      juce::juce_audio_devices
      juce::juce_audio_formats
      juce::juce_gui_extra
      juce::juce_recommended_config_flags)
  yesdaw_harden(YesDawStateProbeCheck)
  add_test(NAME YesDawStateProbeCheck COMMAND $<TARGET_FILE:YesDawStateProbeCheck>)

  # --- UI screenshot harness (H16 CP8; mechanical nonblank PNG proof) ---
  juce_add_console_app(YesDawUiScreenshotCheck PRODUCT_NAME "YesDawUiScreenshotCheck")
  target_sources(YesDawUiScreenshotCheck PRIVATE tests/ui_screenshot_tests.cpp ${YESDAW_SHELL_SOURCES})
  target_include_directories(YesDawUiScreenshotCheck PRIVATE ${YESDAW_SRC_DIR})
  target_include_directories(YesDawUiScreenshotCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
  target_compile_definitions(YesDawUiScreenshotCheck PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_MODAL_LOOPS_PERMITTED=1
    YESDAW_WAV_FIXTURE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/sine_440_48k_mono.wav")
  target_link_libraries(YesDawUiScreenshotCheck
    PRIVATE
      Catch2::Catch2WithMain
      sqlite3_amalgamation
      juce::juce_audio_devices
      juce::juce_audio_formats
      juce::juce_gui_extra
      juce::juce_recommended_config_flags)
  yesdaw_harden(YesDawUiScreenshotCheck)
  add_test(NAME YesDawUiScreenshotCheck COMMAND $<TARGET_FILE:YesDawUiScreenshotCheck>)

  # --- Recording UX harness (H13; shipped MainComponent recording/device skeleton) ---
  juce_add_console_app(YesDawRecordingUxCheck PRODUCT_NAME "YesDawRecordingUxCheck")
  target_sources(YesDawRecordingUxCheck PRIVATE tests/recording_ux_tests.cpp ${YESDAW_SHELL_SOURCES})
  target_include_directories(YesDawRecordingUxCheck PRIVATE ${YESDAW_SRC_DIR})
  target_include_directories(YesDawRecordingUxCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
  target_compile_definitions(YesDawRecordingUxCheck PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_MODAL_LOOPS_PERMITTED=1
    YESDAW_WAV_FIXTURE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/sine_440_48k_mono.wav")
  target_link_libraries(YesDawRecordingUxCheck
    PRIVATE
      Catch2::Catch2WithMain
      sqlite3_amalgamation
      juce::juce_audio_devices
      juce::juce_audio_formats
      juce::juce_gui_extra
      juce::juce_recommended_config_flags)
  yesdaw_harden(YesDawRecordingUxCheck)
  add_test(NAME YesDawRecordingUxCheck COMMAND $<TARGET_FILE:YesDawRecordingUxCheck>)

  # --- Timeline canvas GPU/frame-time check (H11; native canvas over large arrangement fixture) ---
  juce_add_console_app(YesDawTimelineGpuCheck PRODUCT_NAME "YesDawTimelineGpuCheck")
  target_sources(YesDawTimelineGpuCheck PRIVATE tests/timeline_gpu_tests.cpp)
  target_include_directories(YesDawTimelineGpuCheck PRIVATE ${YESDAW_SRC_DIR})
  target_compile_definitions(YesDawTimelineGpuCheck PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
  if(YESDAW_DIAGNOSTIC_TIMELINE_PAINT_PROFILE)
    target_compile_definitions(YesDawTimelineGpuCheck PRIVATE YESDAW_TIMELINE_PAINT_PROFILE=1)
    add_custom_command(TARGET YesDawTimelineGpuCheck POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E sha256sum $<TARGET_FILE:YesDawTimelineGpuCheck>
      COMMENT "Diagnostic timeline paint profile executable SHA256"
      VERBATIM)
  endif()
  target_link_libraries(YesDawTimelineGpuCheck
    PRIVATE
      Catch2::Catch2WithMain
      juce::juce_gui_basics
      juce::juce_recommended_config_flags)
  yesdaw_harden(YesDawTimelineGpuCheck)
  set(timeline_profile_args)
  if(YESDAW_DIAGNOSTIC_TIMELINE_PAINT_PROFILE)
    list(APPEND timeline_profile_args --success --out "${CMAKE_CURRENT_BINARY_DIR}/timeline-paint-profile.log")
  endif()
  add_test(NAME YesDawTimelineGpuCheck COMMAND $<TARGET_FILE:YesDawTimelineGpuCheck> ${timeline_profile_args})

  # --- Hardware verification policy check (H17 packaged verifier U1) ---
  # Deterministic and device-free: schema v1, child-document acceptance, the pass-record
  # consistency policy, and the KTD11 aggregate verdict. Replays the SAME committed fixtures that
  # tools/verify-hardware.ps1 -SelfTest replays with its PowerShell mirror of this policy; both
  # sides assert the exact fixture set so the two implementations cannot drift silently.
  add_executable(YesDawHardwareVerificationCheck tests/hardware_verification_tests.cpp)
  target_include_directories(YesDawHardwareVerificationCheck PRIVATE ${YESDAW_SRC_DIR})
  target_include_directories(YesDawHardwareVerificationCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
  target_compile_definitions(YesDawHardwareVerificationCheck PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    YESDAW_HWVERIFY_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/hardware-verification")
  target_link_libraries(YesDawHardwareVerificationCheck
    PRIVATE
      Catch2::Catch2WithMain
      juce::juce_core)
  yesdaw_harden(YesDawHardwareVerificationCheck)
  add_test(NAME YesDawHardwareVerificationCheck COMMAND $<TARGET_FILE:YesDawHardwareVerificationCheck>)

  # The PowerShell side of the lockstep, on the platform whose 5.1 host is the compatibility
  # floor. Uses powershell.exe (not pwsh) deliberately; the packaged owner command runs there.
  if (WIN32)
    add_test(NAME YesDawSessionDriveChooserCheck
             COMMAND powershell -NoProfile -ExecutionPolicy Bypass
                     -File ${CMAKE_CURRENT_SOURCE_DIR}/tools/test-session-drive-chooser.ps1)
    # UI correctness pass unit 14: the drive's shots composite the app's own popups and alerts, nothing else. It opens real
    # windows, so it needs an interactive desktop (the Windows CI runner has one).
    add_test(NAME YesDawSessionDriveCaptureCheck
             COMMAND powershell -NoProfile -ExecutionPolicy Bypass
                     -File ${CMAKE_CURRENT_SOURCE_DIR}/tools/test-session-drive-capture.ps1)
    set_tests_properties(YesDawSessionDriveCaptureCheck PROPERTIES LABELS desktop-drive)
    add_test(NAME YesDawVerifyHardwareSelfTest
             COMMAND powershell -NoProfile -ExecutionPolicy Bypass
                     -File ${CMAKE_CURRENT_SOURCE_DIR}/tools/verify-hardware.ps1 -SelfTest)
  endif()

  # --- Packaged frame stage checker (H17 packaged verifier U2) ---
  # YesDawFrameCheck runs the SAME dense-Timeline measurement core as YesDawTimelineGpuCheck
  # (src/ui/TimelineFrameCheck.h) under the FIXED owner policy in src/app/HardwareVerification.h —
  # no CI relaxation, no threshold flags — and emits the schema-v1 frame stage document for the
  # verify-hardware.ps1 orchestrator. CI proves the binary runs and reports the build version; the
  # strict-policy measurement itself is owner-machine evidence (U7), not a shared-runner test.
  juce_add_console_app(YesDawFrameCheck PRODUCT_NAME "YesDawFrameCheck")
  target_sources(YesDawFrameCheck PRIVATE tools/hardware/FrameCheckMain.cpp)
  target_include_directories(YesDawFrameCheck PRIVATE ${YESDAW_SRC_DIR})
  target_compile_definitions(YesDawFrameCheck PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    YESDAW_VERSION_STRING="${YESDAW_GIT_VERSION}")
  target_link_libraries(YesDawFrameCheck
    PRIVATE
      juce::juce_gui_basics
      juce::juce_recommended_config_flags)
  yesdaw_harden(YesDawFrameCheck)
  # --version must run and print the same stamp every packaged binary carries (R4 groundwork).
  add_test(NAME YesDawFrameCheckVersion COMMAND $<TARGET_FILE:YesDawFrameCheck> --version)
  set_tests_properties(YesDawFrameCheckVersion PROPERTIES
    PASS_REGULAR_EXPRESSION "YesDawFrameCheck ${YESDAW_GIT_VERSION}")

  # --- Packaged playback stage checker (H17 packaged verifier U3) ---
  # YesDawHardwarePlaybackCheck shares the soak's callback + tone-Project fixture (KTD6: one
  # playback engine path), requests the locked 48 kHz/128 explicitly through a deterministic
  # backend order, records every route attempt with a stable reason code, and emits the schema-v1
  # playback stage document. CI compiles it and runs --version only — a positive device test needs
  # real hardware (owner evidence, U7). Links only juce_audio_devices, like the soak.
  juce_add_console_app(YesDawHardwarePlaybackCheck PRODUCT_NAME "YesDawHardwarePlaybackCheck")
  target_sources(YesDawHardwarePlaybackCheck PRIVATE tools/hardware/PlaybackCheckMain.cpp)
  target_include_directories(YesDawHardwarePlaybackCheck PRIVATE ${YESDAW_SRC_DIR})
  target_include_directories(YesDawHardwarePlaybackCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
  target_compile_definitions(YesDawHardwarePlaybackCheck PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    YESDAW_VERSION_STRING="${YESDAW_GIT_VERSION}")
  target_link_libraries(YesDawHardwarePlaybackCheck
    PRIVATE
      juce::juce_audio_devices
      juce::juce_recommended_config_flags)
  yesdaw_harden(YesDawHardwarePlaybackCheck)
  add_test(NAME YesDawHardwarePlaybackCheckVersion
           COMMAND $<TARGET_FILE:YesDawHardwarePlaybackCheck> --version)
  set_tests_properties(YesDawHardwarePlaybackCheckVersion PROPERTIES
    PASS_REGULAR_EXPRESSION "YesDawHardwarePlaybackCheck ${YESDAW_GIT_VERSION}")

  # --- Packaged recording stage checker (H17 packaged verifier U4) ---
  # YesDawHardwareRecordingCheck captures through the real bounded H5 path
  # (captureRecordingInputBlock -> RecordingChunkFifo -> RecordingTakeFileWriter), persists through
  # the SAME app::commitRecordedAudioTake service the app model uses (KTD7), reopens the bundle,
  # and verifies linkage + canonical WAV + sample-hash identity. Alignment is claimed only for a
  # mechanically identified loopback route with a valid coded-burst correlation; everything else is
  # the explicit capture_only claim. CI compiles it and runs --version only — real capture is
  # owner-machine evidence (U7).
  juce_add_console_app(YesDawHardwareRecordingCheck PRODUCT_NAME "YesDawHardwareRecordingCheck")
  target_sources(YesDawHardwareRecordingCheck PRIVATE tools/hardware/RecordingCheckMain.cpp)
  target_include_directories(YesDawHardwareRecordingCheck PRIVATE ${YESDAW_SRC_DIR})
  target_include_directories(YesDawHardwareRecordingCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
  target_compile_definitions(YesDawHardwareRecordingCheck PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    YESDAW_VERSION_STRING="${YESDAW_GIT_VERSION}")
  target_link_libraries(YesDawHardwareRecordingCheck
    PRIVATE
      sqlite3_amalgamation
      juce::juce_audio_devices
      juce::juce_recommended_config_flags)
  yesdaw_harden(YesDawHardwareRecordingCheck)
  add_test(NAME YesDawHardwareRecordingCheckVersion
           COMMAND $<TARGET_FILE:YesDawHardwareRecordingCheck> --version)
  set_tests_properties(YesDawHardwareRecordingCheckVersion PROPERTIES
    PASS_REGULAR_EXPRESSION "YesDawHardwareRecordingCheck ${YESDAW_GIT_VERSION}")

  # --- Shipped-path record checker (E35) ---
  # YesDawShippedRecordCheck drives the SAME model verbs the shipped Record button calls
  # (adoptRealRecordingDevice -> arm -> startRealRecordingCapture -> processDeviceAudioBlock ->
  # stopRealRecordingCaptureAndCommit) against the real device, and self-asserts the committed
  # take contains the played coded burst. CI compiles it and runs --version only — real capture
  # is owner-machine evidence via tools/verify-hardware.ps1. Never "listen and check".
  juce_add_console_app(YesDawShippedRecordCheck PRODUCT_NAME "YesDawShippedRecordCheck")
  target_sources(YesDawShippedRecordCheck PRIVATE tools/hardware/ShippedRecordCheckMain.cpp)
  target_include_directories(YesDawShippedRecordCheck PRIVATE ${YESDAW_SRC_DIR})
  target_include_directories(YesDawShippedRecordCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
  target_compile_definitions(YesDawShippedRecordCheck PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    YESDAW_VERSION_STRING="${YESDAW_GIT_VERSION}")
  target_link_libraries(YesDawShippedRecordCheck
    PRIVATE
      sqlite3_amalgamation
      juce::juce_audio_devices
      juce::juce_recommended_config_flags)
  yesdaw_harden(YesDawShippedRecordCheck)
  add_test(NAME YesDawShippedRecordCheckVersion
           COMMAND $<TARGET_FILE:YesDawShippedRecordCheck> --version)
  set_tests_properties(YesDawShippedRecordCheckVersion PROPERTIES
    PASS_REGULAR_EXPRESSION "YesDawShippedRecordCheck ${YESDAW_GIT_VERSION}")
endif()

# --- Node-trait check (spike #3; pure, proves block-size-independent processing) ---
add_executable(YesDawEngineCheck tests/node_tests.cpp)
target_include_directories(YesDawEngineCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawEngineCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawEngineCheck)
catch_discover_tests(YesDawEngineCheck)

# --- Time-model check (H1; pure, ADR-0010 storage-facing value types) ---
add_executable(YesDawTimeCheck tests/time_tests.cpp)
target_include_directories(YesDawTimeCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawTimeCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawTimeCheck)
catch_discover_tests(YesDawTimeCheck)

# --- Resampler check (G5.1 cp2 / ADR-0055; pure, the band-limited rate-matched view) ---
add_executable(YesDawResampleCheck tests/resample_tests.cpp)
target_include_directories(YesDawResampleCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawResampleCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawResampleCheck)
catch_discover_tests(YesDawResampleCheck)

# --- Event-stream check (H1; pure, ADR-0009 generic block-sliced events + param changes) ---
add_executable(YesDawEventCheck tests/event_tests.cpp)
target_include_directories(YesDawEventCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawEventCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawEventCheck)
catch_discover_tests(YesDawEventCheck)

# --- Automation evaluator characterization check (H15 CP0; audit-first evaluator lock) ---
add_executable(YesDawAutomationCheck tests/automation_tests.cpp)
target_include_directories(YesDawAutomationCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawAutomationCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawAutomationCheck)
add_test(NAME YesDawAutomationCheck COMMAND $<TARGET_FILE:YesDawAutomationCheck>)

add_executable(YesDawFxAutomationCheck tests/fx_automation_tests.cpp)
target_include_directories(YesDawFxAutomationCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawFxAutomationCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawFxAutomationCheck)
add_test(NAME YesDawFxAutomationCheck COMMAND $<TARGET_FILE:YesDawFxAutomationCheck>)

# --- ParamSpec check (H14 CP1; normalized-to-real mapping for built-in FX params) ---
add_executable(YesDawParamCheck tests/param_tests.cpp)
target_include_directories(YesDawParamCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawParamCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawParamCheck)
add_test(NAME YesDawParamCheck COMMAND $<TARGET_FILE:YesDawParamCheck>)

# --- EqNode check (H14 CP4; six-band TPT SVF built-in EQ) ---
add_executable(YesDawEqCheck tests/eq_tests.cpp)
target_include_directories(YesDawEqCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawEqCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawEqCheck)
add_test(NAME YesDawEqCheck COMMAND $<TARGET_FILE:YesDawEqCheck>)

# --- CompressorNode check (H14 CP5; feed-forward log-domain built-in compressor) ---
add_executable(YesDawCompressorCheck tests/compressor_tests.cpp)
target_include_directories(YesDawCompressorCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawCompressorCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawCompressorCheck)
add_test(NAME YesDawCompressorCheck COMMAND $<TARGET_FILE:YesDawCompressorCheck>)

# --- FxDelayNode check (H14 CP6; stereo delay with feedback, damping, and ping-pong) ---
add_executable(YesDawFxDelayCheck tests/fx_delay_tests.cpp)
target_include_directories(YesDawFxDelayCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawFxDelayCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawFxDelayCheck)
add_test(NAME YesDawFxDelayCheck COMMAND $<TARGET_FILE:YesDawFxDelayCheck>)

# --- ReverbNode check (H14 CP7; stereo Householder FDN reverb + tails) ---
add_executable(YesDawReverbCheck tests/reverb_tests.cpp)
target_include_directories(YesDawReverbCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawReverbCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawReverbCheck)
add_test(NAME YesDawReverbCheck COMMAND $<TARGET_FILE:YesDawReverbCheck>)

# --- LimiterNode check (H14 CP8; lookahead limiter + PDC alignment) ---
add_executable(YesDawLimiterCheck tests/limiter_tests.cpp)
target_include_directories(YesDawLimiterCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawLimiterCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawLimiterCheck)
add_test(NAME YesDawLimiterCheck COMMAND $<TARGET_FILE:YesDawLimiterCheck>)

# --- FX suite integration check (H14 CP9; persisted insert chains + suite offline/RT parity) ---
add_executable(YesDawFxSuiteCheck tests/fx_suite_tests.cpp)
target_include_directories(YesDawFxSuiteCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawFxSuiteCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_compile_definitions(YesDawFxSuiteCheck PRIVATE
  YESDAW_FX_SCHEMA_FIXTURE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/h14_cp9_fx_schema.yesdaw")
target_link_libraries(YesDawFxSuiteCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation)
yesdaw_harden(YesDawFxSuiteCheck)
add_test(NAME YesDawFxSuiteCheck COMMAND $<TARGET_FILE:YesDawFxSuiteCheck>)

# --- MIDI timing check (H4; MIDI Clip Notes -> Events -> latent Instrument Node under PDC) ---
add_executable(YesDawMidiTimingCheck tests/midi_timing_tests.cpp)
target_include_directories(YesDawMidiTimingCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawMidiTimingCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawMidiTimingCheck)
add_test(NAME YesDawMidiTimingCheck COMMAND $<TARGET_FILE:YesDawMidiTimingCheck>)

# --- Project value-surface check (H1; pure, ADR-0011 EntityId + Asset/Clip/Project values) ---
add_executable(YesDawProjectCheck tests/project_tests.cpp)
target_include_directories(YesDawProjectCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawProjectCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawProjectCheck)
catch_discover_tests(YesDawProjectCheck)

add_executable(YesDawProjectHistoryEligibilityCheck tests/project_history_eligibility_tests.cpp)
target_include_directories(YesDawProjectHistoryEligibilityCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawProjectHistoryEligibilityCheck PRIVATE Catch2::Catch2WithMain)
# Observe scalar allocations through the real Linux allocator for GCC and sanitizers.
if (CMAKE_SYSTEM_NAME STREQUAL "Linux"
    AND CMAKE_SIZEOF_VOID_P EQUAL 8)
  target_compile_definitions(YesDawProjectHistoryEligibilityCheck PRIVATE YESDAW_HISTORY_WRAP_NEW=1)
  target_link_options(YesDawProjectHistoryEligibilityCheck PRIVATE "LINKER:--wrap=_Znwm")
endif()
yesdaw_harden(YesDawProjectHistoryEligibilityCheck)
add_test(NAME YesDawProjectHistoryEligibilityCheck COMMAND $<TARGET_FILE:YesDawProjectHistoryEligibilityCheck>)

# --- Persistence check (H1; SQLite .yesdaw bundle schema/migrations/intent log — ADR-0012) ---
add_executable(YesDawImportStagingCrashHelper tests/import_staging_crash_helper.cpp)
target_include_directories(YesDawImportStagingCrashHelper PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawImportStagingCrashHelper PRIVATE sqlite3_amalgamation)
yesdaw_harden(YesDawImportStagingCrashHelper)
add_executable(YesDawPersistenceCheck tests/persistence_tests.cpp tests/autosave_cloud_tests.cpp)
add_dependencies(YesDawPersistenceCheck YesDawImportStagingCrashHelper)
target_include_directories(YesDawPersistenceCheck PRIVATE ${YESDAW_SRC_DIR})
target_compile_definitions(YesDawPersistenceCheck PRIVATE
  YESDAW_IMPORT_STAGING_CRASH_HELPER_PATH="$<TARGET_FILE:YesDawImportStagingCrashHelper>"
  YESDAW_AUTOMATION_SCHEMA_FIXTURE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/h15_cp1_automation_schema_v8.yesdaw")
target_link_libraries(YesDawPersistenceCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation)
yesdaw_harden(YesDawPersistenceCheck)
catch_discover_tests(YesDawPersistenceCheck)

# --- Song fixture (G0.6; the deterministic 16-track three-minute song, never committed as audio) ---
# The generator is a pure header (src/app/SongFixture.h); the gate pins its hashes on a small variant
# and proves the bundle reopens and renders; the console tool builds the full fixture for the
# Session drive and the feel budgets (tools/fixtures).
add_executable(YesDawSongFixtureCheck tests/song_fixture_tests.cpp)
target_include_directories(YesDawSongFixtureCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawSongFixtureCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation)
yesdaw_harden(YesDawSongFixtureCheck)
add_test(NAME YesDawSongFixtureCheck COMMAND $<TARGET_FILE:YesDawSongFixtureCheck>)

add_executable(YesDawMakeSongFixture tools/fixtures/MakeSongFixtureMain.cpp)
target_include_directories(YesDawMakeSongFixture PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawMakeSongFixture PRIVATE sqlite3_amalgamation)
yesdaw_harden(YesDawMakeSongFixture)

# --- CompiledGraph check (H1; pure, the immutable graph the audio thread runs — ADR-0006/0007) ---
add_executable(YesDawGraphCheck tests/compiledgraph_tests.cpp)
target_include_directories(YesDawGraphCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawGraphCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawGraphCheck)
catch_discover_tests(YesDawGraphCheck)

# --- GraphBuilder check (H1; pure, compiler Pass 1+2 + first real render — ADR-0007) ---
add_executable(YesDawBuilderCheck tests/builder_tests.cpp)
target_include_directories(YesDawBuilderCheck PRIVATE ${YESDAW_SRC_DIR})
target_compile_definitions(YesDawBuilderCheck PRIVATE YESDAW_TEST_DEBUG_POOL_PAINT=1)
target_link_libraries(YesDawBuilderCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawBuilderCheck)
catch_discover_tests(YesDawBuilderCheck)

# --- Runtime check (H1; pure, RT-safe graph publish/swap + generation-counter reclamation — ADR-0006) ---
# Built UNCONDITIONALLY so the RTSan leg (-fsanitize=realtime) covers processBlock and the TSan leg
# (-fsanitize=thread) covers the publish/process/reclaim data race. Uses choc's SPSC FIFO + std::thread.
add_executable(YesDawRuntimeCheck tests/runtime_tests.cpp)
target_include_directories(YesDawRuntimeCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawRuntimeCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawRuntimeCheck PRIVATE Catch2::Catch2WithMain Threads::Threads)
yesdaw_harden(YesDawRuntimeCheck)
catch_discover_tests(YesDawRuntimeCheck)

# --- Runtime audio driver check (H3 item 4b; device-callback -> Runtime.processBlock) ---
add_executable(YesDawRuntimeAudioDriverCheck tests/runtime_audio_driver_tests.cpp)
target_include_directories(YesDawRuntimeAudioDriverCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawRuntimeAudioDriverCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawRuntimeAudioDriverCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawRuntimeAudioDriverCheck)
catch_discover_tests(YesDawRuntimeAudioDriverCheck)

# --- Render equivalence check (H1; RT path vs same-Project offline Render path) ---
add_executable(YesDawRenderCheck tests/render_tests.cpp)
target_include_directories(YesDawRenderCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawRenderCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawRenderCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawRenderCheck)
catch_discover_tests(YesDawRenderCheck)

# --- Recording check (H5; audio callback FIFO -> writer-thread disk take + latency alignment) ---
add_executable(YesDawRecordingCheck tests/recording_tests.cpp)
target_include_directories(YesDawRecordingCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawRecordingCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawRecordingCheck PRIVATE Catch2::Catch2WithMain Threads::Threads)
yesdaw_harden(YesDawRecordingCheck)
catch_discover_tests(YesDawRecordingCheck)

# --- Reliability check (H6; deadline soak + autosave hard-kill recovery) ---
add_executable(YesDawReliabilityCheck tests/reliability_tests.cpp)
target_include_directories(YesDawReliabilityCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawReliabilityCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation)
if (YESDAW_SANITIZER)
  target_compile_definitions(YesDawReliabilityCheck PRIVATE YESDAW_SANITIZER_BUILD=1)
endif()
yesdaw_harden(YesDawReliabilityCheck)
catch_discover_tests(YesDawReliabilityCheck)

# --- Offline render/export check (H7; Project -> OfflineRenderer -> float32 WAV -> bundle Asset) ---
add_executable(YesDawOfflineRenderCheck tests/offline_render_tests.cpp)
target_include_directories(YesDawOfflineRenderCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawOfflineRenderCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation)
yesdaw_harden(YesDawOfflineRenderCheck)
add_test(NAME YesDawOfflineRenderCheck COMMAND $<TARGET_FILE:YesDawOfflineRenderCheck>)

# --- Playback runtime check (H8; Project -> PlaybackEngine -> realtime Runtime == independent reference) ---
add_executable(YesDawPlaybackCheck tests/playback_tests.cpp)
target_include_directories(YesDawPlaybackCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawPlaybackCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawPlaybackCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation)
yesdaw_harden(YesDawPlaybackCheck)
add_test(NAME YesDawPlaybackCheck COMMAND $<TARGET_FILE:YesDawPlaybackCheck>)

# Exact-query metronome cache: independent PCM/eligibility and fresh-thread proof.
add_executable(YesDawClickQueryCacheCheck tests/playback_click_query_cache_tests.cpp tests/playback_click_failure_replay_tests.cpp)
target_include_directories(YesDawClickQueryCacheCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawClickQueryCacheCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawClickQueryCacheCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation Threads::Threads)
yesdaw_harden(YesDawClickQueryCacheCheck)
add_test(NAME YesDawClickQueryCacheCheck COMMAND $<TARGET_FILE:YesDawClickQueryCacheCheck>)

add_executable(YesDawClickPositionCacheCheck tests/playback_click_position_cache_tests.cpp)
target_include_directories(YesDawClickPositionCacheCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawClickPositionCacheCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawClickPositionCacheCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation Threads::Threads)
yesdaw_harden(YesDawClickPositionCacheCheck)
add_test(NAME YesDawClickPositionCacheCheck COMMAND $<TARGET_FILE:YesDawClickPositionCacheCheck>)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME YesDawFrozenProofCompilePolicyCheck
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/frozen-proof-compile-tests.py")
if (CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$" AND NOT YESDAW_SANITIZER)
  get_target_property(_yesdaw_proof_launcher YesDawClickPositionCacheCheck CXX_COMPILER_LAUNCHER)
  if (NOT _yesdaw_proof_launcher OR _yesdaw_proof_launcher MATCHES "-NOTFOUND$")
    set(_yesdaw_proof_launcher "")
  endif()
  list(LENGTH _yesdaw_proof_launcher _yesdaw_proof_launcher_count)
  set_property(TARGET YesDawClickPositionCacheCheck PROPERTY CXX_COMPILER_LAUNCHER
    "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/frozen-proof-compile.py"
    --launcher-count "${_yesdaw_proof_launcher_count}" -- ${_yesdaw_proof_launcher})
endif()

# --- Scheduler/robustness check (H9; deterministic scheduled render + transport/fuzz/plugin gates) ---
# --- Track instrument check (G3.1 / ADR-0047: N event inputs merge; one instrument per Track) ---
add_executable(YesDawTrackInstrumentCheck tests/track_instrument_tests.cpp)
target_include_directories(YesDawTrackInstrumentCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawTrackInstrumentCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawTrackInstrumentCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation Threads::Threads)
if (YESDAW_SANITIZER)
  target_compile_definitions(YesDawTrackInstrumentCheck PRIVATE YESDAW_SANITIZER_BUILD=1)
endif()
yesdaw_harden(YesDawTrackInstrumentCheck)
add_test(NAME YesDawTrackInstrumentCheck COMMAND $<TARGET_FILE:YesDawTrackInstrumentCheck>)

# --- MIDI clip ops check (G3.5: mute / transpose / velocity offset / loop at the flatten; split / join; undo; v29) ---
add_executable(YesDawMidiClipOpsCheck tests/midi_clip_ops_tests.cpp)
target_include_directories(YesDawMidiClipOpsCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawMidiClipOpsCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawMidiClipOpsCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation Threads::Threads)
if (YESDAW_SANITIZER)
  target_compile_definitions(YesDawMidiClipOpsCheck PRIVATE YESDAW_SANITIZER_BUILD=1)
endif()
yesdaw_harden(YesDawMidiClipOpsCheck)
add_test(NAME YesDawMidiClipOpsCheck COMMAND $<TARGET_FILE:YesDawMidiClipOpsCheck>)

add_executable(YesDawSmfCheck tests/smf_tests.cpp)
target_include_directories(YesDawSmfCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawSmfCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawSmfCheck)
add_test(NAME YesDawSmfCheck COMMAND $<TARGET_FILE:YesDawSmfCheck>)

add_executable(YesDawProjectSmfCheck tests/project_smf_tests.cpp)
target_include_directories(YesDawProjectSmfCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawProjectSmfCheck PRIVATE Catch2::Catch2WithMain)
if (YESDAW_SANITIZER STREQUAL "thread"
    AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
    AND CMAKE_SIZEOF_VOID_P EQUAL 8)
  target_compile_definitions(YesDawProjectSmfCheck PRIVATE YESDAW_PROJECT_SMF_WRAP_NEW=1)
  target_link_options(YesDawProjectSmfCheck PRIVATE "LINKER:--wrap=_Znwm")
endif()
yesdaw_harden(YesDawProjectSmfCheck)
add_test(NAME YesDawProjectSmfCheck COMMAND $<TARGET_FILE:YesDawProjectSmfCheck>)

add_executable(YesDawMidiCreationGeometryCheck tests/midi_creation_geometry_tests.cpp)
target_include_directories(YesDawMidiCreationGeometryCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawMidiCreationGeometryCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawMidiCreationGeometryCheck)
add_test(NAME YesDawMidiCreationGeometryCheck COMMAND $<TARGET_FILE:YesDawMidiCreationGeometryCheck>)

add_executable(YesDawSmfSourceTracksCheck tests/smf_source_tracks_tests.cpp)
target_include_directories(YesDawSmfSourceTracksCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawSmfSourceTracksCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawSmfSourceTracksCheck)
add_test(NAME YesDawSmfSourceTracksCheck COMMAND $<TARGET_FILE:YesDawSmfSourceTracksCheck>)

add_executable(YesDawMusicalAudioWindowCheck tests/musical_audio_window_tests.cpp)
target_include_directories(YesDawMusicalAudioWindowCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawMusicalAudioWindowCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawMusicalAudioWindowCheck)
add_test(NAME YesDawMusicalAudioWindowCheck COMMAND $<TARGET_FILE:YesDawMusicalAudioWindowCheck>)

add_executable(YesDawMusicalAudioCutPlanCheck tests/musical_audio_cut_plan_tests.cpp)
target_include_directories(YesDawMusicalAudioCutPlanCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawMusicalAudioCutPlanCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawMusicalAudioCutPlanCheck)
add_test(NAME YesDawMusicalAudioCutPlanCheck COMMAND $<TARGET_FILE:YesDawMusicalAudioCutPlanCheck>)

add_executable(YesDawMusicalAudioChannelPlanCheck tests/musical_audio_channel_plan_tests.cpp)
target_include_directories(YesDawMusicalAudioChannelPlanCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawMusicalAudioChannelPlanCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawMusicalAudioChannelPlanCheck)
add_test(NAME YesDawMusicalAudioChannelPlanCheck COMMAND $<TARGET_FILE:YesDawMusicalAudioChannelPlanCheck>)

add_executable(YesDawMusicalAudioChannelMaterializationCheck tests/musical_audio_channel_materialization_tests.cpp)
target_include_directories(YesDawMusicalAudioChannelMaterializationCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawMusicalAudioChannelMaterializationCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawMusicalAudioChannelMaterializationCheck)
add_test(NAME YesDawMusicalAudioChannelMaterializationCheck COMMAND $<TARGET_FILE:YesDawMusicalAudioChannelMaterializationCheck>)

# --- MIDI FX check (G3.8: transpose / scale / arpeggiator / chord inserts on the Track's MIDI path) ---
add_executable(YesDawMidiFxCheck tests/midi_fx_tests.cpp)
target_include_directories(YesDawMidiFxCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawMidiFxCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawMidiFxCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation Threads::Threads)
if (YESDAW_SANITIZER)
  target_compile_definitions(YesDawMidiFxCheck PRIVATE YESDAW_SANITIZER_BUILD=1)
endif()
yesdaw_harden(YesDawMidiFxCheck)
add_test(NAME YesDawMidiFxCheck COMMAND $<TARGET_FILE:YesDawMidiFxCheck>)

# --- Compressor sidechain key check (G4.4 / ADR-0051: a Compressor keyed by another strip, rendered) ---
add_executable(YesDawSidechainKeyCheck tests/compressor_sidechain_tests.cpp)
target_include_directories(YesDawSidechainKeyCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawSidechainKeyCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawSidechainKeyCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation Threads::Threads)
if (YESDAW_SANITIZER)
  target_compile_definitions(YesDawSidechainKeyCheck PRIVATE YESDAW_SANITIZER_BUILD=1)
endif()
yesdaw_harden(YesDawSidechainKeyCheck)
add_test(NAME YesDawSidechainKeyCheck COMMAND $<TARGET_FILE:YesDawSidechainKeyCheck>)

# --- Sampler check (G3.9 / ADR-0048: pads on the Track referencing Assets; one-shot + pitched; render goldens) ---
add_executable(YesDawSamplerCheck tests/sampler_tests.cpp)
target_include_directories(YesDawSamplerCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawSamplerCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawSamplerCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation Threads::Threads)
if (YESDAW_SANITIZER)
  target_compile_definitions(YesDawSamplerCheck PRIVATE YESDAW_SANITIZER_BUILD=1)
endif()
yesdaw_harden(YesDawSamplerCheck)
add_test(NAME YesDawSamplerCheck COMMAND $<TARGET_FILE:YesDawSamplerCheck>)

# --- MIDI input check (G3.10: the device→engine lane, thru, the one-block latency law; runs on the RTSan leg) ---
add_executable(YesDawMidiInputCheck tests/midi_input_tests.cpp)
target_include_directories(YesDawMidiInputCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawMidiInputCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawMidiInputCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation Threads::Threads)
if (YESDAW_SANITIZER)
  target_compile_definitions(YesDawMidiInputCheck PRIVATE YESDAW_SANITIZER_BUILD=1)
endif()
yesdaw_harden(YesDawMidiInputCheck)
add_test(NAME YesDawMidiInputCheck COMMAND $<TARGET_FILE:YesDawMidiInputCheck>)

# --- Audition check (G5.2 cp2 / ADR-0056: the audition voice's device-thread read; runs on the RTSan leg) ---
add_executable(YesDawAuditionCheck tests/audition_tests.cpp)
target_include_directories(YesDawAuditionCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawAuditionCheck PRIVATE Catch2::Catch2WithMain)
if (YESDAW_SANITIZER)
  target_compile_definitions(YesDawAuditionCheck PRIVATE YESDAW_SANITIZER_BUILD=1)
endif()
yesdaw_harden(YesDawAuditionCheck)
add_test(NAME YesDawAuditionCheck COMMAND $<TARGET_FILE:YesDawAuditionCheck>)

# --- Export job check (G5.3 / ADR-0058: the worker job and its handoff; runs on the RTSan and TSan legs) ---
add_executable(YesDawExportJobCheck tests/export_job_tests.cpp)
target_include_directories(YesDawExportJobCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawExportJobCheck SYSTEM PRIVATE ${choc_SOURCE_DIR} ${signalsmith_stretch_SOURCE_DIR})
target_link_libraries(YesDawExportJobCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation Threads::Threads)
if (YESDAW_SANITIZER)
  target_compile_definitions(YesDawExportJobCheck PRIVATE YESDAW_SANITIZER_BUILD=1)
endif()
yesdaw_harden(YesDawExportJobCheck)
add_test(NAME YesDawExportJobCheck COMMAND $<TARGET_FILE:YesDawExportJobCheck>)

# Owned background stretch preparation (ADR-0080); pure, including the worker handoff.
add_executable(YesDawStretchPreparationCheck tests/stretch_preparation_job_tests.cpp)
target_compile_definitions(YesDawStretchPreparationCheck PRIVATE YESDAW_LISTENING_BUILD=1)
target_include_directories(YesDawStretchPreparationCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawStretchPreparationCheck SYSTEM PRIVATE ${signalsmith_stretch_SOURCE_DIR})
target_link_libraries(YesDawStretchPreparationCheck PRIVATE Catch2::Catch2WithMain Threads::Threads)
yesdaw_harden(YesDawStretchPreparationCheck)
add_test(NAME YesDawStretchPreparationCheck COMMAND $<TARGET_FILE:YesDawStretchPreparationCheck>)

# Owned audio import preparation; real files and a pure decoder seam, without JUCE or devices.
add_executable(YesDawAudioImportJobCheck tests/audio_import_job_tests.cpp)
target_compile_definitions(YesDawAudioImportJobCheck PRIVATE YESDAW_PERSISTENCE_TEST_HOOKS=1)
target_include_directories(YesDawAudioImportJobCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawAudioImportJobCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation Threads::Threads)
yesdaw_harden(YesDawAudioImportJobCheck)
add_test(NAME YesDawAudioImportJobCheck COMMAND $<TARGET_FILE:YesDawAudioImportJobCheck>)

# Owner-thread adoption of background imports, without a native shell or devices.
add_executable(YesDawAudioImportModelCheck tests/audio_import_model_tests.cpp)
target_compile_definitions(YesDawAudioImportModelCheck PRIVATE YESDAW_PERSISTENCE_TEST_HOOKS=1)
target_include_directories(YesDawAudioImportModelCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawAudioImportModelCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawAudioImportModelCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation Threads::Threads yesdaw_loudness)
yesdaw_harden(YesDawAudioImportModelCheck)
add_test(NAME YesDawAudioImportModelCheck COMMAND $<TARGET_FILE:YesDawAudioImportModelCheck>)

# Reversed audio edits through the pure model and renderer; no native shell or devices.
add_executable(YesDawReversedClipEditCheck tests/reversed_clip_edit_tests.cpp)
target_include_directories(YesDawReversedClipEditCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawReversedClipEditCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawReversedClipEditCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation Threads::Threads yesdaw_loudness)
yesdaw_harden(YesDawReversedClipEditCheck)
add_test(NAME YesDawReversedClipEditCheck COMMAND $<TARGET_FILE:YesDawReversedClipEditCheck>)

# --- Quantize v2 check (G3.4: strength / swing / note ends / humanize — closed forms per parameter) ---
add_executable(YesDawQuantizeCheck tests/quantize_tests.cpp)
target_include_directories(YesDawQuantizeCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawQuantizeCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawQuantizeCheck)
add_test(NAME YesDawQuantizeCheck COMMAND $<TARGET_FILE:YesDawQuantizeCheck>)

# --- MIDI control check (G3.3: CC / pitch bend / aftertouch / program change - storage, flatten, render, undo) ---
add_executable(YesDawMidiControlCheck tests/midi_control_tests.cpp)
target_include_directories(YesDawMidiControlCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawMidiControlCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawMidiControlCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation Threads::Threads)
if (YESDAW_SANITIZER)
  target_compile_definitions(YesDawMidiControlCheck PRIVATE YESDAW_SANITIZER_BUILD=1)
endif()
yesdaw_harden(YesDawMidiControlCheck)
add_test(NAME YesDawMidiControlCheck COMMAND $<TARGET_FILE:YesDawMidiControlCheck>)

add_executable(YesDawSchedulerCheck tests/scheduler_tests.cpp)
target_include_directories(YesDawSchedulerCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawSchedulerCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawSchedulerCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation Threads::Threads)
if (YESDAW_SANITIZER)
  target_compile_definitions(YesDawSchedulerCheck PRIVATE YESDAW_SANITIZER_BUILD=1)
endif()
yesdaw_harden(YesDawSchedulerCheck)
add_test(NAME YesDawSchedulerCheck COMMAND $<TARGET_FILE:YesDawSchedulerCheck>)

# --- Loudness check (H10; libebur128-backed BS.1770 / EBU R128 wrapper) ---
add_executable(YesDawLoudnessCheck tests/loudness_tests.cpp)
target_include_directories(YesDawLoudnessCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawLoudnessCheck SYSTEM PRIVATE ${libebur128_SOURCE_DIR}/ebur128)
target_link_libraries(YesDawLoudnessCheck PRIVATE Catch2::Catch2WithMain ebur128)
yesdaw_harden(YesDawLoudnessCheck)
add_test(NAME YesDawLoudnessCheck COMMAND $<TARGET_FILE:YesDawLoudnessCheck>)

# --- DAWproject primitive check (H10; deterministic XML ids/paths/timing before package writer) ---
add_executable(YesDawDawprojectPrimitivesCheck tests/dawproject_primitives_tests.cpp)
target_include_directories(YesDawDawprojectPrimitivesCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawDawprojectPrimitivesCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawDawprojectPrimitivesCheck)
add_test(NAME YesDawDawprojectPrimitivesCheck COMMAND $<TARGET_FILE:YesDawDawprojectPrimitivesCheck>)

# --- DAWproject export check (H10; stored package + independent summary reader) ---
add_executable(YesDawDawprojectCheck tests/dawproject_package_tests.cpp)
target_include_directories(YesDawDawprojectCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawDawprojectCheck PRIVATE Catch2::Catch2WithMain)
# Compile the interchange export with the real git-describe stamp so the test exercises (and can
# assert) the actual <Application version="..."> that ships, not the header's dev fallback.
target_compile_definitions(YesDawDawprojectCheck PRIVATE YESDAW_VERSION_STRING="${YESDAW_GIT_VERSION}")
yesdaw_harden(YesDawDawprojectCheck)
add_test(NAME YesDawDawprojectCheck COMMAND $<TARGET_FILE:YesDawDawprojectCheck>)

# --- Time-stretch check (H10; Signalsmith-backed control-side preparation + source Node) ---
add_executable(YesDawTimeStretchCheck tests/time_stretch_tests.cpp tests/musical_audio_process_block_tests.cpp
  tests/musical_audio_sequence_tests.cpp tests/musical_audio_envelope_tests.cpp)
target_include_directories(YesDawTimeStretchCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawTimeStretchCheck SYSTEM PRIVATE ${signalsmith_stretch_SOURCE_DIR} ${choc_SOURCE_DIR})
target_link_libraries(YesDawTimeStretchCheck PRIVATE Catch2::Catch2WithMain sqlite3_amalgamation)
yesdaw_harden(YesDawTimeStretchCheck)
add_test(NAME YesDawTimeStretchCheck COMMAND $<TARGET_FILE:YesDawTimeStretchCheck>)

# --- Device hot-swap check (H10; fake-device stop/snapshot/rebuild/resume gate) ---
add_executable(YesDawDeviceHotSwapCheck tests/device_hot_swap_tests.cpp)
target_include_directories(YesDawDeviceHotSwapCheck PRIVATE ${YESDAW_SRC_DIR})
target_include_directories(YesDawDeviceHotSwapCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
target_link_libraries(YesDawDeviceHotSwapCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawDeviceHotSwapCheck)
add_test(NAME YesDawDeviceHotSwapCheck COMMAND $<TARGET_FILE:YesDawDeviceHotSwapCheck>)

# --- DelayNode check (H1; pure, the ONE delay primitive for PDC + feedback — ADR-0007 #5) ---
add_executable(YesDawDelayCheck tests/delaynode_tests.cpp)
target_include_directories(YesDawDelayCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawDelayCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawDelayCheck)
catch_discover_tests(YesDawDelayCheck)

# --- FaderNode check (H1; pure, ramped linear gain behind the Node contract — ADR-0008) ---
add_executable(YesDawFaderCheck tests/fader_tests.cpp)
target_include_directories(YesDawFaderCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawFaderCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawFaderCheck)
catch_discover_tests(YesDawFaderCheck)

# --- PanNode check (H1; pure, equal-power mono->stereo placement — ADR-0008) ---
add_executable(YesDawPanCheck tests/pan_tests.cpp)
target_include_directories(YesDawPanCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawPanCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawPanCheck)
catch_discover_tests(YesDawPanCheck)

# --- SumNode check (H1; pure, f64 Bus summing + canonical order — ADR-0007 #6) ---
add_executable(YesDawSumCheck tests/sum_tests.cpp)
target_include_directories(YesDawSumCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawSumCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawSumCheck)
catch_discover_tests(YesDawSumCheck)

# --- MeterNode check (H1; pure, peak/RMS tap with lock-free publish — ADR-0008) ---
add_executable(YesDawMeterCheck tests/meter_tests.cpp)
target_include_directories(YesDawMeterCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawMeterCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawMeterCheck)
catch_discover_tests(YesDawMeterCheck)

# --- Mixer projection check (H3; pure headless mixer-as-graph foundation) ---
add_executable(YesDawMixerProjectionCheck tests/mixer_projection_tests.cpp)
target_include_directories(YesDawMixerProjectionCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawMixerProjectionCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawMixerProjectionCheck)
catch_discover_tests(YesDawMixerProjectionCheck)

# --- Mixer mute policy check (H3; mute / SIP-solo / solo-safe -> post-compile mute mask, ADR-0014) ---
add_executable(YesDawMixerMutePolicyCheck tests/mixer_mute_policy_tests.cpp)
target_include_directories(YesDawMixerMutePolicyCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawMixerMutePolicyCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawMixerMutePolicyCheck)
catch_discover_tests(YesDawMixerMutePolicyCheck)

# --- Sidechain input pin check (H3; ordered aux inputs + PDC convergence, ADR-0014) ---
add_executable(YesDawSidechainCheck tests/sidechain_tests.cpp)
target_include_directories(YesDawSidechainCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawSidechainCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawSidechainCheck)
catch_discover_tests(YesDawSidechainCheck)

# --- RT-lane IPC ring check (H3; pure, the lock-free double-buffered audio+Event ring — ADR-0015) ---
# Built UNCONDITIONALLY (no JUCE) so the RTSan leg covers the audio-thread role (exchangeBlock) under
# -fsanitize=realtime and the TSan leg covers the producer/consumer release/acquire protocol under
# -fsanitize=thread. The free-running stress test needs the platform threads library.
add_executable(YesDawPluginIpcCheck tests/rt_lane_tests.cpp)
target_include_directories(YesDawPluginIpcCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawPluginIpcCheck PRIVATE Catch2::Catch2WithMain Threads::Threads)
yesdaw_harden(YesDawPluginIpcCheck)
catch_discover_tests(YesDawPluginIpcCheck)

# --- PluginNode IPC-proxy check (H3; the graph-visible Node adapter over the RT-lane ring — ADR-0015) ---
# Pure C++ (the "plugin" is an in-process stub child — NO JUCE hosting yet), built UNCONDITIONALLY so the
# RTSan leg covers PluginNode::process() (exchangeBlock on the audio thread) and the TSan leg covers it too.
# The stub child is pumped synchronously by the test, so no platform threads library is needed here.
add_executable(YesDawPluginNodeCheck tests/plugin_node_tests.cpp)
target_include_directories(YesDawPluginNodeCheck PRIVATE ${YESDAW_SRC_DIR})
target_link_libraries(YesDawPluginNodeCheck PRIVATE Catch2::Catch2WithMain)
yesdaw_harden(YesDawPluginNodeCheck)
catch_discover_tests(YesDawPluginNodeCheck)

# --- WAV load + scrub check (spike #1; links JUCE, so guarded + headless-but-CI-run) ---
# Decodes a committed fixture WAV and golden-diffs/scrubs it — no listening. Links juce_audio_formats
# (file decode only, no device/display), so it joins the normal matrix + ctest but is skipped on the
# pure-test RTSan leg.
if (YESDAW_BUILD_APPS)
  juce_add_console_app(YesDawAssetCheck PRODUCT_NAME "YesDawAssetCheck")
  target_sources(YesDawAssetCheck PRIVATE tests/wav_tests.cpp)
  target_compile_definitions(YesDawAssetCheck PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    YESDAW_WAV_FIXTURE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/sine_440_48k_mono.wav")
  target_link_libraries(YesDawAssetCheck
    PRIVATE
      Catch2::Catch2WithMain
      juce::juce_audio_formats
      juce::juce_recommended_config_flags)
  yesdaw_harden(YesDawAssetCheck)
  catch_discover_tests(YesDawAssetCheck)

  juce_add_console_app(YesDawBundleRenderCheck PRODUCT_NAME "YesDawBundleRenderCheck")
  target_sources(YesDawBundleRenderCheck PRIVATE tests/bundle_render_tests.cpp)
  target_include_directories(YesDawBundleRenderCheck PRIVATE ${YESDAW_SRC_DIR})
  target_include_directories(YesDawBundleRenderCheck SYSTEM PRIVATE ${choc_SOURCE_DIR})
  target_compile_definitions(YesDawBundleRenderCheck PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    YESDAW_WAV_FIXTURE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/sine_440_48k_mono.wav")
  target_link_libraries(YesDawBundleRenderCheck
    PRIVATE
      Catch2::Catch2WithMain
      sqlite3_amalgamation
      juce::juce_audio_formats
      juce::juce_recommended_config_flags)
  yesdaw_harden(YesDawBundleRenderCheck)
  catch_discover_tests(YesDawBundleRenderCheck)

  # H17 CP1: proves the self-check RENDER happy-path by generating a real bundle from the sine WAV
  # fixture (the committed .yesdaw fixtures have stub assets). Calls yesdaw::app::runSelfCheck from
  # src/app/SelfCheck.h directly. Mirrors YesDawBundleRenderCheck's link set.
  juce_add_console_app(YesDawSelfCheckTest PRODUCT_NAME "YesDawSelfCheckTest")
  target_sources(YesDawSelfCheckTest PRIVATE tests/selfcheck_tests.cpp)
  target_include_directories(YesDawSelfCheckTest PRIVATE ${YESDAW_SRC_DIR})
  target_include_directories(YesDawSelfCheckTest SYSTEM PRIVATE ${choc_SOURCE_DIR})
  target_include_directories(YesDawSelfCheckTest SYSTEM PRIVATE ${libebur128_SOURCE_DIR}/ebur128)
  target_compile_definitions(YesDawSelfCheckTest PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    YESDAW_WAV_FIXTURE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/sine_440_48k_mono.wav")
  target_link_libraries(YesDawSelfCheckTest
    PRIVATE
      Catch2::Catch2WithMain
      sqlite3_amalgamation
      juce::juce_audio_formats
      ebur128
      juce::juce_recommended_config_flags)
  yesdaw_harden(YesDawSelfCheckTest)
  catch_discover_tests(YesDawSelfCheckTest)
endif()

# Bless the golden after an INTENTIONAL DSP change (review the diff before committing):
#   cmake --build --preset ci --target bless-goldens   # path-free; targets the preset's build-ci/
add_custom_target(bless-goldens
  COMMAND $<TARGET_FILE:YesDawCheck> --emit-golden "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/sine_440_48k.csv"
  DEPENDS YesDawCheck
  VERBATIM
  COMMENT "Regenerating goldens from the current DSP")

# --- Hosting layering check (H3; ADR-0008 / ADR-0015) ----------------------------
# The worker executable is the only target in this checkpoint that may link JUCE's plugin-hosting module.
# The engine remains header-only/pure-C++ today, so the enforceable boundary is the set of pure engine test
# targets that compile and exercise engine code in CI, RTSan, and TSan.
set(YESDAW_ENGINE_LAYER_TARGETS
  YesDawCheck
  YesDawUiCheck
  YesDawUiActionCheck
  YesDawThemeAuditCheck
  YesDawWaveformCacheCheck
  YesDawEngineCheck
  YesDawTimeCheck
  YesDawEventCheck
  YesDawAutomationCheck
  YesDawFxAutomationCheck
  YesDawParamCheck
  YesDawEqCheck
  YesDawCompressorCheck
  YesDawFxDelayCheck
  YesDawReverbCheck
  YesDawLimiterCheck
  YesDawFxSuiteCheck
  YesDawMidiTimingCheck
  YesDawProjectCheck
  YesDawProjectHistoryEligibilityCheck
  YesDawPersistenceCheck
  YesDawGraphCheck
  YesDawBuilderCheck
  YesDawRuntimeCheck
  YesDawRuntimeAudioDriverCheck
  YesDawRenderCheck
  YesDawRecordingCheck
  YesDawReliabilityCheck
  YesDawOfflineRenderCheck
  YesDawPlaybackCheck
  YesDawClickQueryCacheCheck
  YesDawClickPositionCacheCheck
  YesDawSchedulerCheck
  YesDawLoudnessCheck
  YesDawDawprojectPrimitivesCheck
  YesDawDawprojectCheck
  YesDawTimeStretchCheck
  YesDawDeviceHotSwapCheck
  YesDawAccessibilityCheck
  YesDawDelayCheck
  YesDawFaderCheck
  YesDawPanCheck
  YesDawSumCheck
  YesDawMeterCheck
  YesDawMixerProjectionCheck
  YesDawMixerMutePolicyCheck
  YesDawSidechainCheck
  YesDawPluginIpcCheck
  YesDawPluginNodeCheck)

# ADR-0053: every target that compiles the app model (UiAppModel.h) gets the live loudness meter's library.
foreach(_target IN ITEMS
    YesDaw
    YesDawWaveformCacheCheck
    YesDawAppSmokeCheck
    YesDawUiInputCheck
    YesDawStateProbeCheck
    YesDawUiScreenshotCheck
    YesDawRecordingUxCheck
    YesDawShippedRecordCheck)
  if (TARGET ${_target})
    target_link_libraries(${_target} PRIVATE yesdaw_loudness)
  endif()
endforeach()

set(_yesdaw_hosting_violations)
foreach(_target IN LISTS YESDAW_ENGINE_LAYER_TARGETS)
  if (NOT TARGET ${_target})
    continue()
  endif()

  get_target_property(_links ${_target} LINK_LIBRARIES)
  if (NOT _links)
    set(_links)
  endif()

  foreach(_link IN LISTS _links)
    if (_link MATCHES "juce::juce_audio_processors|juce_audio_processors|AudioPluginFormatManager")
      list(APPEND _yesdaw_hosting_violations "${_target} -> ${_link}")
    endif()
  endforeach()
endforeach()

if (_yesdaw_hosting_violations)
  list(JOIN _yesdaw_hosting_violations "\n  " _yesdaw_hosting_violations_text)
  message(FATAL_ERROR "Engine-side targets must not link JUCE plugin hosting:\n  ${_yesdaw_hosting_violations_text}")
endif()

if (YESDAW_BUILD_APPS)
  get_target_property(_plugin_host_links YesDawPluginHost LINK_LIBRARIES)
  if (NOT _plugin_host_links MATCHES "juce::juce_audio_processors|juce_audio_processors")
    message(FATAL_ERROR "YesDawPluginHost must own the JUCE plugin-hosting module")
  endif()
endif()
