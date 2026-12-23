cmake_minimum_required(VERSION 3.24)
project(Spectr VERSION 1.0.15 LANGUAGES CXX)

# PROJECT_VERSION is Spectr's one product version. The plugin descriptor (what
# Settings > About, CLAP and VST3 report), every bundle's Info.plist, the AU
# component version integer and the installer's default VER all derive from
# it; Spectr-release-version fails if any of them disagree.
add_compile_definitions("SPECTR_PRODUCT_VERSION=\"${PROJECT_VERSION}\"")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The imported browser document owns its 1320 x 860 authored coordinate system.
# Pulp's fixed design viewport opens smaller and the browser scales that canvas
# into it. Keeping these concepts distinct makes AUv3's compile-time initial
# size agree with every adapter's runtime preferred size.
set(SPECTR_AUTHORED_WIDTH 1320)
set(SPECTR_AUTHORED_HEIGHT 860)
set(SPECTR_HOST_PREFERRED_WIDTH 990)
set(SPECTR_HOST_PREFERRED_HEIGHT 645)
set(SPECTR_HOST_MIN_WIDTH 792)
set(SPECTR_HOST_MIN_HEIGHT 516)
set(SPECTR_HOST_MAX_WIDTH 2640)
set(SPECTR_HOST_MAX_HEIGHT 1720)
foreach(_spectr_size_kind PREFERRED MIN MAX)
    math(EXPR _spectr_width_cross
         "${SPECTR_HOST_${_spectr_size_kind}_WIDTH} * ${SPECTR_AUTHORED_HEIGHT}")
    math(EXPR _spectr_height_cross
         "${SPECTR_HOST_${_spectr_size_kind}_HEIGHT} * ${SPECTR_AUTHORED_WIDTH}")
    if(NOT _spectr_width_cross EQUAL _spectr_height_cross)
        message(FATAL_ERROR
            "Spectr ${_spectr_size_kind} editor size must preserve the authored aspect")
    endif()
endforeach()

# The editor's own background is the materialized document's `:root { --bg }`.
# A plug-in host shows nothing but this colour until the document has mounted
# (view-first opening), so it is read from the document here rather than
# restated in C++, where a design change could leave the open frame stale.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.json"
     _spectr_document_json)
string(REGEX MATCH ":root[^{]*\\{[^}]*--bg:[ ]*#([0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F])"
       _spectr_document_bg "${_spectr_document_json}")
if(NOT CMAKE_MATCH_1)
    message(FATAL_ERROR
        "materialized-document.json has no `:root { --bg: #rrggbb }`; Spectr's "
        "editor background is read from it")
endif()
set(SPECTR_EDITOR_BACKGROUND_RGB "0x${CMAKE_MATCH_1}")
unset(_spectr_document_json)

# Build-time spectral profile seam. Balanced (8192/2048) is the product
# default. Live (1024/256) and Maximum (16384/4096) are alternate build
# profiles, not modes that can be switched dynamically at runtime. Separate
# build directories can benchmark them without changing source or pretending
# zoom creates FFT resolution.
set(SPECTR_FFT_SIZE 8192 CACHE STRING "Spectr WOLA FFT size")
set(SPECTR_ANALYSIS_HOP 2048 CACHE STRING "Spectr WOLA analysis hop")
set(_spectr_supported_fft_sizes 256 512 1024 2048 4096 8192 16384)
list(FIND _spectr_supported_fft_sizes "${SPECTR_FFT_SIZE}"
     _spectr_fft_size_index)
if(_spectr_fft_size_index EQUAL -1)
    message(FATAL_ERROR
        "SPECTR_FFT_SIZE=${SPECTR_FFT_SIZE} is unsupported; Pulp 0.801.0 "
        "requires a power of two from 256 through 16384")
endif()
math(EXPR _spectr_max_analysis_hop "${SPECTR_FFT_SIZE} / 2")
if(SPECTR_ANALYSIS_HOP LESS 1 OR
   SPECTR_ANALYSIS_HOP GREATER _spectr_max_analysis_hop)
    message(FATAL_ERROR
        "SPECTR_ANALYSIS_HOP=${SPECTR_ANALYSIS_HOP} is invalid for "
        "SPECTR_FFT_SIZE=${SPECTR_FFT_SIZE}; expected 1..${_spectr_max_analysis_hop}")
endif()
# SpectralFrameEngine uses a fixed-latency read cursor so host block boundaries
# cannot move the output. Its causal bound is one FFT frame plus one analysis
# hop (see SpectralFrameEngine::latency_samples()).
math(EXPR SPECTR_PROCESSING_LATENCY
     "${SPECTR_FFT_SIZE} + ${SPECTR_ANALYSIS_HOP}")

# The release matrix consumes platform-specific Pulp SDK packages. Their
# CMake package exports the supported API contract; pinning a numeric version
# here made a newer Windows ARM64EC SDK reject an otherwise compatible
# consumer while the macOS acceptance lane intentionally uses an older,
# known-good SDK. Keep the dependency contract at the package boundary and
# let each immutable SDK provenance pin select the tested implementation.
find_package(Pulp CONFIG REQUIRED)

# Product provenance is recomputed on every configure. Never preserve a SHA
# from a prior checkout in CMakeCache.txt: acceptance packages must identify
# the exact Spectr tree that produced them.
set(_spectr_source_git_sha "")
set(_spectr_source_git_dirty TRUE)
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_CURRENT_SOURCE_DIR}"
                rev-parse --show-toplevel
        RESULT_VARIABLE _spectr_git_root_result
        OUTPUT_VARIABLE _spectr_git_root
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    file(REAL_PATH "${CMAKE_CURRENT_SOURCE_DIR}" _spectr_source_root)
    if(_spectr_git_root_result EQUAL 0)
        file(REAL_PATH "${_spectr_git_root}" _spectr_git_root)
    endif()
endif()
if(GIT_FOUND AND _spectr_git_root_result EQUAL 0 AND
   _spectr_git_root STREQUAL _spectr_source_root)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_CURRENT_SOURCE_DIR}"
                rev-parse --verify HEAD
        RESULT_VARIABLE _spectr_git_sha_result
        OUTPUT_VARIABLE _spectr_source_git_sha
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    string(LENGTH "${_spectr_source_git_sha}" _spectr_source_git_sha_length)
    if(_spectr_git_sha_result EQUAL 0 AND
       _spectr_source_git_sha MATCHES "^[0-9a-f]+$" AND
       _spectr_source_git_sha_length EQUAL 40)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_CURRENT_SOURCE_DIR}"
                    status --porcelain --untracked-files=normal
            RESULT_VARIABLE _spectr_git_status_result
            OUTPUT_VARIABLE _spectr_git_status
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
        if(_spectr_git_status_result EQUAL 0 AND _spectr_git_status STREQUAL "")
            set(_spectr_source_git_dirty FALSE)
        endif()
    else()
        set(_spectr_source_git_sha "")
    endif()
endif()
set(SPECTR_SOURCE_GIT_SHA "${_spectr_source_git_sha}" CACHE INTERNAL
    "Exact Spectr source Git SHA recomputed at configure time" FORCE)
set(SPECTR_SOURCE_GIT_DIRTY "${_spectr_source_git_dirty}" CACHE INTERNAL
    "Whether the configured Spectr source tree is dirty or unverifiable" FORCE)

set(SPECTR_EXPECTED_PRODUCT_GIT_SHA "" CACHE STRING
    "Exact clean Spectr Git SHA required for an accepted Release build")
if(NOT SPECTR_EXPECTED_PRODUCT_GIT_SHA STREQUAL "")
    if(NOT CMAKE_BUILD_TYPE STREQUAL "Release")
        message(FATAL_ERROR
            "SPECTR_EXPECTED_PRODUCT_GIT_SHA admits Release builds only")
    endif()
    string(LENGTH "${SPECTR_EXPECTED_PRODUCT_GIT_SHA}"
           _spectr_expected_product_git_sha_length)
    if(NOT SPECTR_EXPECTED_PRODUCT_GIT_SHA MATCHES "^[0-9a-f]+$" OR
       NOT _spectr_expected_product_git_sha_length EQUAL 40)
        message(FATAL_ERROR
            "SPECTR_EXPECTED_PRODUCT_GIT_SHA must be one exact lowercase 40-character Git SHA")
    endif()
    if(NOT SPECTR_SOURCE_GIT_SHA STREQUAL SPECTR_EXPECTED_PRODUCT_GIT_SHA)
        message(FATAL_ERROR
            "Resolved Spectr source SHA is '${SPECTR_SOURCE_GIT_SHA}', expected "
            "'${SPECTR_EXPECTED_PRODUCT_GIT_SHA}'")
    endif()
    if(SPECTR_SOURCE_GIT_DIRTY)
        message(FATAL_ERROR
            "Accepted Spectr Release source is dirty or unverifiable")
    endif()
endif()

set(SPECTR_PULP_SDK_SOURCE_GIT_SHA_VALUE "")
if(DEFINED PULP_SDK_SOURCE_GIT_SHA)
    string(LENGTH "${PULP_SDK_SOURCE_GIT_SHA}"
           _spectr_pulp_sdk_source_git_sha_length)
    if(PULP_SDK_SOURCE_GIT_SHA MATCHES "^[0-9a-f]+$" AND
       _spectr_pulp_sdk_source_git_sha_length EQUAL 40)
        set(SPECTR_PULP_SDK_SOURCE_GIT_SHA_VALUE
            "${PULP_SDK_SOURCE_GIT_SHA}")
    endif()
endif()

# Native cutover candidates are admitted by immutable SDK provenance, not by
# whichever compatible Pulp package happens to be first on CMake's search path.
# The shipping/acceptance command passes the exact merged Pulp SHA here; normal
# source consumers may leave it empty when they do not need that stronger gate.
set(SPECTR_EXPECTED_PULP_SDK_SHA "" CACHE STRING
    "Exact source Git SHA required from the resolved Pulp SDK provenance")
if(NOT SPECTR_EXPECTED_PULP_SDK_SHA STREQUAL "")
    string(LENGTH "${SPECTR_EXPECTED_PULP_SDK_SHA}"
           _spectr_expected_pulp_sdk_sha_length)
    if(NOT SPECTR_EXPECTED_PULP_SDK_SHA MATCHES "^[0-9a-f]+$" OR
       NOT _spectr_expected_pulp_sdk_sha_length EQUAL 40)
        message(FATAL_ERROR
            "SPECTR_EXPECTED_PULP_SDK_SHA must be one exact lowercase 40-character Git SHA")
    endif()
    if(NOT DEFINED PULP_SDK_SOURCE_GIT_SHA OR
       NOT PULP_SDK_SOURCE_GIT_SHA STREQUAL SPECTR_EXPECTED_PULP_SDK_SHA)
        message(FATAL_ERROR
            "Resolved Pulp SDK source SHA is '${PULP_SDK_SOURCE_GIT_SHA}', expected "
            "'${SPECTR_EXPECTED_PULP_SDK_SHA}'; refusing an older or substituted SDK")
    endif()
endif()

# ── Core Spectr sources ────────────────────────────────────────────────
#
# Public headers live under include/spectr/.
# Implementation lives under src/.
# See planning/Spectr-V1-Build-Plan.md for the milestone sequence.

set(SPECTR_SOURCES
    src/spectr.cpp
    src/mask_renderer.cpp
    src/param_surface.cpp
    src/edit_engine.cpp
    src/editor_authority.cpp
    src/editor_bridge.cpp
    src/pattern.cpp
    src/preset_format.cpp
    src/snapshot.cpp
    src/level_controls.cpp
    src/ui/editor_view.cpp
)

set(SPECTR_HEADERS
    include/spectr/spectr.hpp
    include/spectr/mask_renderer.hpp
    include/spectr/param_surface.hpp
    include/spectr/band_state.hpp
    include/spectr/viewport.hpp
    include/spectr/edit_modes.hpp
    include/spectr/editor_authority.hpp
    include/spectr/editor_resize.hpp
    include/spectr/editor_bridge.hpp
    include/spectr/preset_format.hpp
    include/spectr/snapshot.hpp
    include/spectr/level_controls.hpp
    include/spectr/ui/editor_view.hpp
    include/spectr/vellum_editor.hpp
)

# Both editor packages mount the same materialized document and runtime.
# Vellum hosts the editor by default on Apple Silicon, the one platform the
# released Pulp SDK stages a Vellum SDK for (share/pulp/vellum-sdk/<version>).
# Every other platform keeps the legacy native editor until Vellum ships there.
# An SDK whose UI comes from Vellum (PULP_SDK_UI_FROM_VELLUM) has no Pulp view
# layer to host the legacy editor, so it needs the Vellum package on any
# platform.
set(_spectr_vellum_editor_default OFF)
if(PULP_SDK_UI_FROM_VELLUM OR (APPLE AND PULP_SDK_PLATFORM STREQUAL "darwin-arm64"))
    set(_spectr_vellum_editor_default ON)
endif()
option(SPECTR_VELLUM_EDITOR_PACKAGE
    "Host the existing materialized Spectr editor with Vellum"
    ${_spectr_vellum_editor_default})
if(PULP_SDK_UI_FROM_VELLUM AND NOT SPECTR_VELLUM_EDITOR_PACKAGE)
    message(FATAL_ERROR
        "The Pulp SDK serves its UI from Vellum (PULP_SDK_UI_FROM_VELLUM), which "
        "has no Pulp view to host the legacy editor; SPECTR_VELLUM_EDITOR_PACKAGE "
        "must be ON")
endif()
if(SPECTR_VELLUM_EDITOR_PACKAGE)
    find_package(Vellum CONFIG REQUIRED)
    if(NOT COMMAND pulp_add_vellum_editor_package)
        include("${Pulp_DIR}/PulpVellumEditorPackage.cmake")
    endif()
    if(NOT COMMAND pulp_add_vellum_editor_package OR NOT TARGET pulp::vellum)
        message(FATAL_ERROR
            "SPECTR_VELLUM_EDITOR_PACKAGE requires pulp::vellum and "
            "pulp_add_vellum_editor_package from the local SDK")
    endif()
    pulp_add_vellum_editor_package(SpectrVellumEditor
        VIEW_HEADER spectr/vellum_editor.hpp
        VIEW_TYPE spectr::vellum_editor::RootView
        VIEW_INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include")
endif()

# ── Native-editor N1 vertical slice ──────────────────────────────────
#
# This is a separate browser-free graph. NATIVE_UI selects Pulp's native
# scripted Skia/Dawn link floor, while this source list excludes editor_view.cpp
# and the HTML binary-data target. A native editor failure returns an empty GPU
# root rather than silently selecting AutoUi or the WebView baseline.
set(SPECTR_NATIVE_SOURCES
    src/spectr.cpp
    src/mask_renderer.cpp
    src/param_surface.cpp
    src/edit_engine.cpp
    src/editor_authority.cpp
    src/editor_bridge.cpp
    src/pattern.cpp
    src/preset_format.cpp
    src/snapshot.cpp
    src/level_controls.cpp
    src/ui/native_editor.cpp
)
if(APPLE)
    enable_language(OBJCXX)
    list(APPEND SPECTR_NATIVE_SOURCES src/ui/host_view_first_mouse_mac.mm)
endif()

# The legacy native view (Pulp::view-native) hosts the native editor and the
# fixtures that drive it. A Vellum-hosted build does not need it: the editor is
# the Vellum package, and a Pulp built with Vellum as its UI provider defines no
# Pulp::view-native at all. SPECTR_LEGACY_NATIVE_VIEW selects whether this build
# also compiles the legacy fixtures; it defaults to ON only while the resolved
# SDK still exports the target, so a Vellum build against a Vellum-only SDK
# configures without it. A non-Vellum build still requires the target and fails
# during configure rather than silently selecting a less capable surface.
if(TARGET Pulp::view-native)
    set(_spectr_legacy_native_view_default ON)
else()
    set(_spectr_legacy_native_view_default OFF)
endif()
option(SPECTR_LEGACY_NATIVE_VIEW
    "Build the legacy native-view editor fixtures (requires Pulp::view-native)"
    ${_spectr_legacy_native_view_default})
if(SPECTR_LEGACY_NATIVE_VIEW AND NOT TARGET Pulp::view-native)
    message(FATAL_ERROR
        "SPECTR_LEGACY_NATIVE_VIEW=ON but the resolved Pulp SDK exports no "
        "Pulp::view-native target; refusing the legacy view fallback")
endif()
if(SPECTR_LEGACY_NATIVE_VIEW)
    set(SPECTR_NATIVE_VIEW_TARGET Pulp::view-native)
elseif(SPECTR_VELLUM_EDITOR_PACKAGE)
    set(SPECTR_NATIVE_VIEW_TARGET)
    message(STATUS "Spectr: Vellum-hosted editor without the legacy native view")
else()
    message(FATAL_ERROR
        "Resolved Pulp SDK exports no Pulp::view-native target; refusing the legacy view fallback")
endif()

find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(_spectr_header_stage "${CMAKE_CURRENT_BINARY_DIR}/materialized-header")
# Keep the capture and its source provenance intact. Stage the actual embeddable
# header assets from it so all native formats use the same reviewed layout.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    native-ui/materialized/runtime.js
    native-ui/materialized/materialized-document.runtime.json
    tools/patch_materialized_header_chip_slot.py
    tools/patch_materialized_tracing_badge.py
    tools/stage_materialized_header.py)
execute_process(
    COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/stage_materialized_header.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized"
            "${_spectr_header_stage}"
    COMMAND_ERROR_IS_FATAL ANY)

set(SPECTR_NATIVE_ASSET_SOURCES
    "${_spectr_header_stage}/runtime.js"
    "${_spectr_header_stage}/materialized-document.runtime.json"
    native-ui/materialized/design.js
    # The help overlay's copy, deliberately its own asset rather than text
    # inside the materialized document. That document is a checked-in artifact
    # neither generator on main can rebuild, so copy living there would make
    # every wording change a surgical patch against an 800 KB single-line blob.
    # native_editor.cpp writes this beside the others and evaluates it after
    # design.js; it assigns one string to globalThis.SPECTR_HELP_TEXT.
    native-ui/materialized/help-content.js
)

# The materialized document is the source of truth for captured image assets.
# Enumerate its references at configure time so a new capture cannot silently
# ship an image that the native editor package does not mount.
execute_process(
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_materialized_native_assets.py
            "${_spectr_header_stage}/materialized-document.runtime.json"
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized
            --source ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/design.js
            --cmake
    RESULT_VARIABLE _spectr_native_asset_check
    OUTPUT_VARIABLE _spectr_native_asset_paths
    ERROR_VARIABLE _spectr_native_asset_error
    OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT _spectr_native_asset_check EQUAL 0)
    message(FATAL_ERROR
        "Materialized document references unavailable native assets:\n"
        "${_spectr_native_asset_error}${_spectr_native_asset_paths}")
endif()
string(REPLACE "\n" ";" _spectr_native_asset_paths "${_spectr_native_asset_paths}")
list(APPEND SPECTR_NATIVE_ASSET_SOURCES ${_spectr_native_asset_paths})

set(_spectr_embedded_file_entries "")
foreach(_spectr_asset IN LISTS SPECTR_NATIVE_ASSET_SOURCES)
    get_filename_component(_spectr_asset_name "${_spectr_asset}" NAME)
    string(MAKE_C_IDENTIFIER "${_spectr_asset_name}" _spectr_asset_symbol)
    get_filename_component(_spectr_asset_parent "${_spectr_asset}" DIRECTORY)
    if(_spectr_asset_parent STREQUAL _spectr_header_stage)
        set(_spectr_package_path "${_spectr_asset_name}")
    elseif(IS_ABSOLUTE "${_spectr_asset}")
        file(RELATIVE_PATH _spectr_package_path
            "${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized"
            "${_spectr_asset}")
    else()
        string(REPLACE "native-ui/materialized/" "" _spectr_package_path
            "${_spectr_asset}")
    endif()
    string(APPEND _spectr_embedded_file_entries
        "    EmbeddedFile{\"${_spectr_package_path}\", spectr_native::${_spectr_asset_symbol}, spectr_native::${_spectr_asset_symbol}_size},")
endforeach()
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/spectr_native_embedded_files.hpp.in
    ${CMAKE_CURRENT_BINARY_DIR}/spectr_native_embedded_files.hpp
    @ONLY)

# Fail closed before the native asset encoder can capture an incomplete
# materialized document.  These selectors are the stable product bridge used
# by native_shot and the shipping native editor; embedding a runtime without
# them produces a visually valid home frame that cannot satisfy interaction
# contracts.
add_test(NAME Spectr-reaper-production-audio-oracles
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_reaper_production_audio.py)
set_tests_properties(Spectr-reaper-production-audio-oracles PROPERTIES TIMEOUT 60)
add_test(NAME Spectr-reaper-loaded-binary-receipts
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_reaper_loaded_binary.py)
set_tests_properties(Spectr-reaper-loaded-binary-receipts PROPERTIES TIMEOUT 90)
add_test(NAME Spectr-materialized-static-grid-zindex
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_static_grid_zindex.py)
set_tests_properties(Spectr-materialized-static-grid-zindex PROPERTIES TIMEOUT 30)
add_test(NAME Spectr-materialized-pseudo-plane
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_pseudo_plane.py)
set_tests_properties(Spectr-materialized-pseudo-plane PROPERTIES TIMEOUT 30)
add_test(NAME Spectr-materialized-native-assets
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_materialized_native_assets.py
        "${_spectr_header_stage}/materialized-document.runtime.json"
        ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized
        --source ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/design.js
        --package-header ${CMAKE_CURRENT_BINARY_DIR}/spectr_native_embedded_files.hpp)
add_test(NAME Spectr-materialized-native-assets-negative-control
    COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_materialized_native_assets.py
        "${_spectr_header_stage}/materialized-document.runtime.json"
        ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized
        --source ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/design.js
        --package-header ${CMAKE_CURRENT_BINARY_DIR}/spectr_native_embedded_files.hpp
        --plant-missing)
set_tests_properties(Spectr-materialized-native-assets PROPERTIES TIMEOUT 30)
set_tests_properties(Spectr-materialized-native-assets-negative-control PROPERTIES
    TIMEOUT 30 WILL_FAIL TRUE)
execute_process(
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_materialized_native_markers.py
            "${_spectr_header_stage}/materialized-document.runtime.json"
    RESULT_VARIABLE _spectr_native_marker_check
    OUTPUT_VARIABLE _spectr_native_marker_output
    ERROR_VARIABLE _spectr_native_marker_error
)
if(NOT _spectr_native_marker_check EQUAL 0)
    message(FATAL_ERROR
        "Spectr native materialized runtime failed marker contract:\n"
        "${_spectr_native_marker_output}${_spectr_native_marker_error}")
endif()
foreach(_forbidden_native_asset
        resources/editor.html
        native-ui/materialized/editor.ir.json)
    list(FIND SPECTR_NATIVE_ASSET_SOURCES "${_forbidden_native_asset}"
         _forbidden_native_asset_index)
    if(NOT _forbidden_native_asset_index EQUAL -1)
        message(FATAL_ERROR
            "Shipping Spectr must not embed ${_forbidden_native_asset}")
    endif()
endforeach()

pulp_add_binary_data(spectr_native_assets
    SOURCES ${SPECTR_NATIVE_ASSET_SOURCES}
    NAMESPACE spectr_native
)

# Test-only perf fixtures, both read in Spectr::tick_native_analyzer_:
#   SPECTR_AUTOMATION_PERF_FIXTURE forces an extra host-automation projection
#     each tick to stress the live-state dispatch path under load.
#   SPECTR_GESTURE_PERF delivers one pointer sample per frame with the
#     modifiers a gesture actually carries. The window host's own pointer
#     drive synthesises every NSEvent with modifierFlags 0, so it can express
#     a band drag but never a Command-held marquee -- and marquee is a
#     separate branch of the editor's pointer handler, so without this it
#     cannot be measured at all.
# Default OFF so the literal env-var name and its branch are compiled out of
# every shipping and default test target; opt in explicitly
# (-DSPECTR_ENABLE_PERF_FIXTURES=ON) only for a dedicated perf-fixture build.
option(SPECTR_ENABLE_PERF_FIXTURES
       "Compile in the test-only perf fixtures (SPECTR_AUTOMATION_PERF_FIXTURE, SPECTR_GESTURE_PERF)" OFF)

option(SPECTR_BUILD_FORGE_ADAPTER
       "Expose an opt-in in-process Processor factory for Forge graph consumers" OFF)

# Test seams (include/spectr/test_seams.hpp): the SPECTR_* environment
# variables that load a script into the editor (SPECTR_EVAL), synthesise
# input, dump state, tune Auto Gain, or plant a defect so a negative control
# can prove its measurement sees it. They are compiled out unless this is ON:
# a release build reads no SPECTR_* variable and carries none of their names.
# Test executables that compile Spectr's sources themselves (Spectr-test and
# the shared-spectral fixtures) always have them. Configure ON for the test
# build the full ctest runs in; package.sh refuses a build with it ON.
option(SPECTR_ENABLE_TEST_SEAMS
       "Compile the SPECTR_* test seams into the plug-in, standalone and probe targets (never for a release)" OFF)
if(SPECTR_ENABLE_PERF_FIXTURES AND NOT SPECTR_ENABLE_TEST_SEAMS)
    message(FATAL_ERROR "SPECTR_ENABLE_PERF_FIXTURES reads its fixtures through the test "
        "seams; configure with -DSPECTR_ENABLE_TEST_SEAMS=ON as well")
endif()

set(_spectr_shared_renderer_default OFF)
if(APPLE AND NOT CMAKE_SYSTEM_NAME MATCHES "^(iOS|tvOS|watchOS)$")
    set(_spectr_shared_renderer_default ON)
endif()
option(SPECTR_EXPERIMENTAL_SHARED_RENDERER
       "Enable the shared GPU linear renderer in native Spectr (adds fixed geometry latency)"
       ${_spectr_shared_renderer_default})

set(_spectr_tracking_gpu_supported FALSE)
if(APPLE AND PULP_SDK_PLATFORM STREQUAL "darwin-arm64" AND PULP_SDK_UI_FROM_VELLUM
   AND PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO AND PULP_GPU_AUDIO_SHARED_CONVOLVER_ENABLED
   AND TARGET Pulp::gpu-audio)
    set(_spectr_tracking_gpu_supported TRUE)
endif()
option(SPECTR_EXPERIMENTAL_TRACKING_GPU
       "Offer the minimum-phase Tracking GPU convolver on Apple Silicon"
       ${_spectr_tracking_gpu_supported})
if(SPECTR_EXPERIMENTAL_TRACKING_GPU AND NOT _spectr_tracking_gpu_supported)
    message(FATAL_ERROR
        "SPECTR_EXPERIMENTAL_TRACKING_GPU=ON requires an Apple Silicon Pulp SDK "
        "with Vellum-owned UI, Dawn shared I/O and the shared convolver.")
endif()
set(_spectr_tracking_gpu ${SPECTR_EXPERIMENTAL_TRACKING_GPU})

option(SPECTR_SHARED_PRODUCT_ACCEPTANCE
       "Build default-off actual-processor shared renderer acceptance diagnostics" OFF)
if(SPECTR_SHARED_PRODUCT_ACCEPTANCE AND NOT SPECTR_EXPERIMENTAL_SHARED_RENDERER)
    message(FATAL_ERROR "Shared product acceptance requires experimental shared renderer")
endif()

option(SPECTR_SHARED_NATIVE_HOST_PROBE
       "Build diagnostic-only CLAP shared renderer export and binary host test" OFF)
if(SPECTR_SHARED_NATIVE_HOST_PROBE AND NOT SPECTR_SHARED_PRODUCT_ACCEPTANCE)
    message(FATAL_ERROR "Shared native host probe requires shared product acceptance")
endif()

option(SPECTR_SHARED_SPECTRAL_FIXTURE
       "Build opt-in real shared spectral callback/worker consumer (new SDK required)" OFF)

option(SPECTR_GPU_AUDIO_PERF_FIXTURE
       "Register opt-in staged GPU STFT baseline and lifecycle receipt checks" OFF)

function(spectr_configure_native_target target)
    if(_spectr_tracking_gpu)
        get_target_property(_tracking_sources ${target} SOURCES)
        if("${_tracking_sources}" MATCHES "mask_renderer\\.cpp")
            target_compile_definitions(${target} PRIVATE SPECTR_EXPERIMENTAL_TRACKING_GPU=1)
            target_sources(${target} PRIVATE src/experimental/tracking_gpu_convolver.cpp)
            target_link_libraries(${target} PUBLIC Pulp::gpu-audio)
        endif()
    endif()
    if(SPECTR_EXPERIMENTAL_SHARED_RENDERER)
        if(NOT TARGET Pulp::gpu-audio)
            message(FATAL_ERROR "Experimental shared renderer requires Pulp::gpu-audio")
        endif()
        get_target_property(_spectr_target_sources ${target} SOURCES)
        if("${_spectr_target_sources}" MATCHES "mask_renderer\\.cpp")
            target_sources(${target} PRIVATE
                src/experimental/shared_spectral_bridge.cpp
                src/experimental/shared_spectral_partition_adapter.cpp
                src/experimental/shared_spectral_renderer.cpp)
            target_compile_definitions(${target} PRIVATE
                SPECTR_EXPERIMENTAL_SHARED_RENDERER=1 SPECTR_ENABLE_EFFECTIVE_FRAME_OBSERVER=1)
            target_link_libraries(${target} PUBLIC Pulp::gpu-audio)
        endif()
    endif()
    if(SPECTR_SHARED_PRODUCT_ACCEPTANCE)
        target_compile_definitions(${target} PRIVATE SPECTR_SHARED_PRODUCT_ACCEPTANCE=1)
    endif()
    target_include_directories(${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_BINARY_DIR}
    )
    target_compile_definitions(${target} PRIVATE
        SPECTR_NATIVE_EDITOR=1
        $<$<BOOL:${SPECTR_ENABLE_PERF_FIXTURES}>:SPECTR_ENABLE_PERF_FIXTURES=1>
        $<$<BOOL:${SPECTR_ENABLE_TEST_SEAMS}>:SPECTR_ENABLE_TEST_SEAMS=1>
        SPECTR_AUTHORED_DESIGN_W=${SPECTR_AUTHORED_WIDTH}
        SPECTR_AUTHORED_DESIGN_H=${SPECTR_AUTHORED_HEIGHT}
        SPECTR_HOST_PREFERRED_W=${SPECTR_HOST_PREFERRED_WIDTH}
        SPECTR_HOST_PREFERRED_H=${SPECTR_HOST_PREFERRED_HEIGHT}
        SPECTR_HOST_MIN_W=${SPECTR_HOST_MIN_WIDTH}
        SPECTR_HOST_MIN_H=${SPECTR_HOST_MIN_HEIGHT}
        SPECTR_HOST_MAX_W=${SPECTR_HOST_MAX_WIDTH}
        SPECTR_HOST_MAX_H=${SPECTR_HOST_MAX_HEIGHT}
        SPECTR_EDITOR_BACKGROUND_RGB=${SPECTR_EDITOR_BACKGROUND_RGB}
        SPECTR_FFT_SIZE=${SPECTR_FFT_SIZE}
        SPECTR_ANALYSIS_HOP=${SPECTR_ANALYSIS_HOP}
        SPECTR_PULP_SDK_SOURCE_GIT_SHA="${SPECTR_PULP_SDK_SOURCE_GIT_SHA_VALUE}"
        SPECTR_PULP_SDK_PROVENANCE_EXACT=$<BOOL:${SPECTR_PULP_SDK_SOURCE_GIT_SHA_VALUE}>
        SPECTR_PRODUCT_GIT_SHA="${SPECTR_SOURCE_GIT_SHA}"
        SPECTR_PRODUCT_GIT_DIRTY=$<BOOL:${SPECTR_SOURCE_GIT_DIRTY}>
    )
endfunction()

option(SPECTR_NATIVE_PREVIEW_IDENTITY
       "Build the native editor with a collision-free local preview identity" OFF)
set(SPECTR_DEV_IDENTITY "" CACHE STRING
    "Suffix for a side-by-side development identity (e.g. Freeze -> \"Spectr Freeze Dev\", com.pulp.spectr.freeze-dev, AU SpFz). Empty builds the shipping identity.")
set(SPECTR_DEV_AU_SUBTYPE "" CACHE STRING
    "Optional 4-char AU subtype override for SPECTR_DEV_IDENTITY")
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/SpectrIdentity.cmake)
spectr_resolve_identity(_spectr_id "${SPECTR_NATIVE_PREVIEW_IDENTITY}"
    "${SPECTR_DEV_IDENTITY}" "${SPECTR_DEV_AU_SUBTYPE}")
set(SPECTR_NATIVE_PLUGIN_TARGET "${_spectr_id_TARGET}")
set(SPECTR_NATIVE_PLUGIN_NAME "${_spectr_id_NAME}")
set(SPECTR_NATIVE_BUNDLE_ID "${_spectr_id_BUNDLE_ID}")
set(SPECTR_NATIVE_PLUGIN_CODE "${_spectr_id_PLUGIN_CODE}")
set(SPECTR_NATIVE_MANUFACTURER_CODE "${_spectr_id_MFR_CODE}")
if(_spectr_id_KIND STREQUAL "dev")
    list(JOIN _spectr_id_VST3_UID "-" _spectr_id_VST3_UID_TEXT)
    message(STATUS "Spectr: DEVELOPMENT identity '${SPECTR_NATIVE_PLUGIN_NAME}' "
        "(${SPECTR_NATIVE_BUNDLE_ID}, AU aufx ${SPECTR_NATIVE_PLUGIN_CODE} "
        "${SPECTR_NATIVE_MANUFACTURER_CODE}, VST3 ${_spectr_id_VST3_UID_TEXT})")
endif()
set(SPECTR_NATIVE_CORE_TARGET "${SPECTR_NATIVE_PLUGIN_TARGET}_Core")
set(SPECTR_NATIVE_STANDALONE_TARGET "${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone")
set(SPECTR_NATIVE_VST3_TARGET "${SPECTR_NATIVE_PLUGIN_TARGET}_VST3")
set(SPECTR_NATIVE_AU_TARGET "${SPECTR_NATIVE_PLUGIN_TARGET}_AU")
set(SPECTR_NATIVE_CLAP_TARGET "${SPECTR_NATIVE_PLUGIN_TARGET}_CLAP")
set(SPECTR_NATIVE_AAX_TARGET "${SPECTR_NATIVE_PLUGIN_TARGET}AAXHeadless_AAX")

# AAX ships the same native editor as the other desktop formats by default.
# Keep the processor-only lane available as an explicit escape hatch for
# diagnosis, but never select it implicitly: a headless artifact opens in Pro
# Tools with an empty editor container and can be mistaken for a broken GUI.
option(SPECTR_AAX_HEADLESS
    "Build a processor-only AAX artifact (no custom EffectGUI)" OFF)
# AAX itself is off unless a developer opts in with -DPULP_ENABLE_AAX=ON and
# their own out-of-tree Avid SDK (docs/aax.md). cmake/SpectrAAX.cmake decides
# which artifact that builds and refuses combinations that cannot work.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/SpectrAAX.cmake)
spectr_aax_platform(_spectr_aax_platform)
spectr_resolve_aax(_spectr_aax "${PULP_ENABLE_AAX}" "${PULP_HAS_AAX}"
    "${SPECTR_AAX_HEADLESS}" "${_spectr_aax_platform}")
if(_spectr_aax_ERROR)
    message(FATAL_ERROR "Spectr: ${_spectr_aax_ERROR}")
endif()
message(STATUS "Spectr: AAX ${_spectr_aax_MODE}")
set(_spectr_native_formats VST3 AU CLAP Standalone)
if(_spectr_aax_MODE STREQUAL "native")
    list(APPEND _spectr_native_formats AAX)
    set(SPECTR_NATIVE_AAX_TARGET "${SPECTR_NATIVE_PLUGIN_TARGET}_AAX")
endif()

set(_spectr_native_ui_args NATIVE_UI)
if(SPECTR_VELLUM_EDITOR_PACKAGE)
    set(_spectr_native_ui_args UI SpectrVellumEditor)
endif()
pulp_add_plugin(${SPECTR_NATIVE_PLUGIN_TARGET}
    ${_spectr_native_ui_args}
    FORMATS ${_spectr_native_formats}
    SOURCES ${SPECTR_NATIVE_SOURCES}
    PROCESSOR_FACTORY spectr::create_spectr
    PLUGIN_NAME "${SPECTR_NATIVE_PLUGIN_NAME}"
    BUNDLE_ID "${SPECTR_NATIVE_BUNDLE_ID}"
    MANUFACTURER "Pulp"
    PLUGIN_CODE "${SPECTR_NATIVE_PLUGIN_CODE}"
    MANUFACTURER_CODE "${SPECTR_NATIVE_MANUFACTURER_CODE}"
    AAX_PRODUCT_CODE "Spct"
    AAX_NATIVE_CODE "Spct"
    VERSION "${PROJECT_VERSION}"
    CATEGORY Effect
    DESIGN_WIDTH ${SPECTR_AUTHORED_WIDTH}
    DESIGN_HEIGHT ${SPECTR_AUTHORED_HEIGHT}
    DESIGN_MIN_WIDTH ${SPECTR_HOST_MIN_WIDTH}
    DESIGN_MIN_HEIGHT ${SPECTR_HOST_MIN_HEIGHT}
    DESIGN_MAX_WIDTH ${SPECTR_HOST_MAX_WIDTH}
    DESIGN_MAX_HEIGHT ${SPECTR_HOST_MAX_HEIGHT})
if(SPECTR_VELLUM_EDITOR_PACKAGE)
    foreach(_spectr_vellum_format_target
            ${SPECTR_NATIVE_CORE_TARGET}
            ${SPECTR_NATIVE_STANDALONE_TARGET}
            ${SPECTR_NATIVE_VST3_TARGET}
            ${SPECTR_NATIVE_AU_TARGET}
            ${SPECTR_NATIVE_CLAP_TARGET})
        if(TARGET ${_spectr_vellum_format_target})
            target_compile_options(${_spectr_vellum_format_target} PRIVATE
                "-include${CMAKE_CURRENT_SOURCE_DIR}/include/spectr/vellum_editor_prelude.hpp")
        endif()
    endforeach()
endif()
target_link_libraries(${SPECTR_NATIVE_CORE_TARGET} PUBLIC
    ${SPECTR_NATIVE_VIEW_TARGET} spectr_native_assets)
if(SPECTR_VELLUM_EDITOR_PACKAGE)
    # Build-time QuickJS bytecode for the three scripts an editor open
    # evaluates (the same files Spectr::editor_prewarm() hands the prewarm
    # worker). A fresh process registers the blobs and skips the parse; a blob
    # is used only for the exact source it was compiled from, so a changed
    # script compiles from source as before.
    vellum_add_js_bytecode(spectr_js_bytecode
        SOURCES
            "${_spectr_header_stage}/runtime.js"
            native-ui/materialized/design.js
            native-ui/materialized/help-content.js
        NAMESPACE spectr_bytecode
        WIDGET_BRIDGE_SCRIPT)
    # Only the shipping core registers the blobs; test targets that compile
    # the native sources directly do not need the generated data.
    target_sources(${SPECTR_NATIVE_CORE_TARGET} PRIVATE src/ui/native_editor_bytecode.cpp)
    target_compile_definitions(${SPECTR_NATIVE_CORE_TARGET} PRIVATE SPECTR_EMBED_BYTECODE=1)
    target_link_libraries(${SPECTR_NATIVE_CORE_TARGET} PUBLIC spectr_js_bytecode)
endif()
if(SPECTR_VELLUM_EDITOR_PACKAGE)
    # The processor sources retain the legacy bridge helpers for the default
    # editor contract even while the package factory owns the opt-in editor.
    # An SDK whose UI comes from Vellum serves the bridge helpers from
    # Pulp::editor-bridge, the A/B snapshot from the Vellum components package
    # and the visualization types from the data plane. Its Pulp::view is the
    # whole Vellum view umbrella (importer and script engine included), whose
    # dylibs the editor package does not stage into the bundle, so the core
    # links only what it uses.
    if(PULP_SDK_UI_FROM_VELLUM)
        target_link_libraries(${SPECTR_NATIVE_CORE_TARGET} PUBLIC
            Pulp::editor-bridge Pulp::vellum-audio Pulp::vellum-components Pulp::dataplane)
    else()
        target_link_libraries(${SPECTR_NATIVE_CORE_TARGET} PUBLIC Pulp::view Pulp::vellum-audio)
    endif()
    target_sources(${SPECTR_NATIVE_CORE_TARGET} PRIVATE
        src/ui/vellum_editor_app_updates.cpp)
    target_compile_definitions(${SPECTR_NATIVE_CORE_TARGET} PUBLIC
        SPECTR_VELLUM_EDITOR_PACKAGE=1)
endif()
foreach(_spectr_native_target
        ${SPECTR_NATIVE_CORE_TARGET}
        ${SPECTR_NATIVE_STANDALONE_TARGET}
        ${SPECTR_NATIVE_VST3_TARGET}
        ${SPECTR_NATIVE_AU_TARGET}
        ${SPECTR_NATIVE_CLAP_TARGET})
    if(TARGET ${_spectr_native_target})
        spectr_configure_native_target(${_spectr_native_target})
        if(SPECTR_NATIVE_PREVIEW_IDENTITY)
            target_compile_definitions(${_spectr_native_target} PRIVATE
                SPECTR_NATIVE_PREVIEW_IDENTITY=1)
        endif()
        if(_spectr_id_KIND STREQUAL "dev")
            list(GET _spectr_id_VST3_UID 0 _spectr_uid0)
            list(GET _spectr_id_VST3_UID 1 _spectr_uid1)
            list(GET _spectr_id_VST3_UID 2 _spectr_uid2)
            list(GET _spectr_id_VST3_UID 3 _spectr_uid3)
            target_compile_definitions(${_spectr_native_target} PRIVATE
                SPECTR_DEV_IDENTITY=1
                SPECTR_DEV_PLUGIN_NAME="${SPECTR_NATIVE_PLUGIN_NAME}"
                SPECTR_DEV_BUNDLE_ID="${SPECTR_NATIVE_BUNDLE_ID}"
                SPECTR_DEV_AU_CLASS=${_spectr_id_AU_CLASS}
                SPECTR_DEV_VST3_UID0=0x${_spectr_uid0}
                SPECTR_DEV_VST3_UID1=0x${_spectr_uid1}
                SPECTR_DEV_VST3_UID2=0x${_spectr_uid2}
                SPECTR_DEV_VST3_UID3=0x${_spectr_uid3})
        endif()
    endif()
endforeach()

# The generated Pulp CLAP wrapper is the shipping entry point; Spectr's
# standalone clap_entry.cpp is reserved for the shared-host probe.  Add the
# release version anchor to the real CLAP target so the binary-level release
# check covers the artifact that ships.
if(TARGET ${SPECTR_NATIVE_CLAP_TARGET})
    target_sources(${SPECTR_NATIVE_CLAP_TARGET} PRIVATE
        src/clap_product_version_anchor.cpp)
    if(APPLE)
        target_link_options(${SPECTR_NATIVE_CLAP_TARGET} PRIVATE
            "LINKER:-u,_spectr_product_version_anchor")
    elseif(WIN32)
        target_link_options(${SPECTR_NATIVE_CLAP_TARGET} PRIVATE
            "/INCLUDE:spectr_product_version_anchor")
    endif()
endif()

# The generated AAX wrapper is compiled as its own translation unit. Keep the
# product headers reachable there just as they are for the native core.
if(TARGET ${SPECTR_NATIVE_AAX_TARGET})
    target_include_directories(${SPECTR_NATIVE_AAX_TARGET} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_definitions(${SPECTR_NATIVE_AAX_TARGET} PRIVATE
        SPECTR_AUTHORED_DESIGN_W=${SPECTR_AUTHORED_WIDTH}
        SPECTR_AUTHORED_DESIGN_H=${SPECTR_AUTHORED_HEIGHT}
        SPECTR_HOST_PREFERRED_W=${SPECTR_HOST_PREFERRED_WIDTH}
        SPECTR_HOST_PREFERRED_H=${SPECTR_HOST_PREFERRED_HEIGHT}
        SPECTR_HOST_MIN_W=${SPECTR_HOST_MIN_WIDTH}
        SPECTR_HOST_MIN_H=${SPECTR_HOST_MIN_HEIGHT}
        SPECTR_HOST_MAX_W=${SPECTR_HOST_MAX_WIDTH}
        SPECTR_HOST_MAX_H=${SPECTR_HOST_MAX_HEIGHT})
endif()

# The explicit headless lane remains available for isolating processor load
# problems. Shipping/default AAX is generated above with NATIVE_UI so its entry
# point can register PULP_AAX_PLUGIN_WITH_GUI and Pro Tools can create the
# editor. This is deliberately conditional because the headless target must
# not share the native view stack.
if(_spectr_aax_MODE STREQUAL "headless")
set(SPECTR_AAX_SOURCES
    src/spectr.cpp
    src/mask_renderer.cpp
    src/param_surface.cpp
    src/edit_engine.cpp
    src/editor_authority.cpp
    src/pattern.cpp
    src/preset_format.cpp
    src/snapshot.cpp
    src/level_controls.cpp)
set(SPECTR_AAX_TARGET "${SPECTR_NATIVE_PLUGIN_TARGET}AAXHeadless")
pulp_add_plugin(${SPECTR_AAX_TARGET}
    AAX_HEADLESS
    FORMATS AAX
    SOURCES ${SPECTR_AAX_SOURCES}
    PROCESSOR_FACTORY spectr::create_spectr
    PLUGIN_NAME "${SPECTR_NATIVE_PLUGIN_NAME}"
    BUNDLE_ID "${SPECTR_NATIVE_BUNDLE_ID}.aax"
    MANUFACTURER "Pulp"
    MANUFACTURER_CODE "${SPECTR_NATIVE_MANUFACTURER_CODE}"
    AAX_PRODUCT_CODE "Spct"
    AAX_NATIVE_CODE "Spct"
    VERSION "${PROJECT_VERSION}"
    CATEGORY Effect)
if(TARGET ${SPECTR_AAX_TARGET}_AAX)
    target_include_directories(${SPECTR_AAX_TARGET}_AAX PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_definitions(${SPECTR_AAX_TARGET}_AAX PRIVATE
        SPECTR_AAX_HEADLESS=1
        SPECTR_PRODUCT_VERSION="${PROJECT_VERSION}"
        SPECTR_AUTHORED_DESIGN_W=${SPECTR_AUTHORED_WIDTH}
        SPECTR_AUTHORED_DESIGN_H=${SPECTR_AUTHORED_HEIGHT}
        SPECTR_HOST_PREFERRED_W=${SPECTR_HOST_PREFERRED_WIDTH}
        SPECTR_HOST_PREFERRED_H=${SPECTR_HOST_PREFERRED_HEIGHT}
        SPECTR_HOST_MIN_W=${SPECTR_HOST_MIN_WIDTH}
        SPECTR_HOST_MIN_H=${SPECTR_HOST_MIN_HEIGHT}
        SPECTR_HOST_MAX_W=${SPECTR_HOST_MAX_WIDTH}
        SPECTR_HOST_MAX_H=${SPECTR_HOST_MAX_HEIGHT}
        SPECTR_EDITOR_BACKGROUND_RGB=${SPECTR_EDITOR_BACKGROUND_RGB}
        SPECTR_FFT_SIZE=${SPECTR_FFT_SIZE}
        SPECTR_ANALYSIS_HOP=${SPECTR_ANALYSIS_HOP})
endif()
if(TARGET ${SPECTR_AAX_TARGET}_Core)
    target_include_directories(${SPECTR_AAX_TARGET}_Core PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_definitions(${SPECTR_AAX_TARGET}_Core PRIVATE
        SPECTR_AAX_HEADLESS=1
        SPECTR_PRODUCT_VERSION="${PROJECT_VERSION}"
        SPECTR_AUTHORED_DESIGN_W=${SPECTR_AUTHORED_WIDTH}
        SPECTR_AUTHORED_DESIGN_H=${SPECTR_AUTHORED_HEIGHT}
        SPECTR_HOST_PREFERRED_W=${SPECTR_HOST_PREFERRED_WIDTH}
        SPECTR_HOST_PREFERRED_H=${SPECTR_HOST_PREFERRED_HEIGHT}
        SPECTR_HOST_MIN_W=${SPECTR_HOST_MIN_WIDTH}
        SPECTR_HOST_MIN_H=${SPECTR_HOST_MIN_HEIGHT}
        SPECTR_HOST_MAX_W=${SPECTR_HOST_MAX_WIDTH}
        SPECTR_HOST_MAX_H=${SPECTR_HOST_MAX_HEIGHT}
        SPECTR_EDITOR_BACKGROUND_RGB=${SPECTR_EDITOR_BACKGROUND_RGB}
        SPECTR_FFT_SIZE=${SPECTR_FFT_SIZE}
        SPECTR_ANALYSIS_HOP=${SPECTR_ANALYSIS_HOP})
endif()
endif()

if(SPECTR_BUILD_FORGE_ADAPTER)
    # The adapter is deliberately an interface target over Spectr's existing
    # Processor core. Forge consumes the same product implementation and
    # control authority; no second DSP or provider registry is introduced.
    add_library(Spectr_ForgeAdapter INTERFACE)
    add_library(Spectr::ForgeAdapter ALIAS Spectr_ForgeAdapter)
    target_include_directories(Spectr_ForgeAdapter INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}/include")
    # Spectr's public Processor type has a build contract: the editor-enabled
    # class layout and its geometry/version constants must match the owner core
    # object linked below. Export those definitions through the consumer seam
    # so Forge (and any other in-process host) cannot compile a mismatched
    # header view by including <spectr/forge_adapter.hpp> alone.
    target_compile_definitions(Spectr_ForgeAdapter INTERFACE
        SPECTR_PRODUCT_VERSION="${PROJECT_VERSION}"
        SPECTR_NATIVE_EDITOR=1
        SPECTR_AUTHORED_DESIGN_W=${SPECTR_AUTHORED_WIDTH}
        SPECTR_AUTHORED_DESIGN_H=${SPECTR_AUTHORED_HEIGHT}
        SPECTR_HOST_PREFERRED_W=${SPECTR_HOST_PREFERRED_WIDTH}
        SPECTR_HOST_PREFERRED_H=${SPECTR_HOST_PREFERRED_HEIGHT}
        SPECTR_HOST_MIN_W=${SPECTR_HOST_MIN_WIDTH}
        SPECTR_HOST_MIN_H=${SPECTR_HOST_MIN_HEIGHT}
        SPECTR_HOST_MAX_W=${SPECTR_HOST_MAX_WIDTH}
        SPECTR_HOST_MAX_H=${SPECTR_HOST_MAX_HEIGHT}
        SPECTR_EDITOR_BACKGROUND_RGB=${SPECTR_EDITOR_BACKGROUND_RGB}
        SPECTR_FFT_SIZE=${SPECTR_FFT_SIZE}
        SPECTR_ANALYSIS_HOP=${SPECTR_ANALYSIS_HOP}
        $<$<BOOL:${SPECTR_SHARED_PRODUCT_ACCEPTANCE}>:SPECTR_SHARED_PRODUCT_ACCEPTANCE=1>
        $<$<BOOL:${SPECTR_EXPERIMENTAL_SHARED_RENDERER}>:SPECTR_EXPERIMENTAL_SHARED_RENDERER=1>)
    # pulp_add_plugin exposes the product implementation as an OBJECT target;
    # an interface link alone does not carry those objects to a downstream
    # executable.  Publish the exact owner objects through the adapter so a
    # Forge GraphNode consumer receives the same Processor implementation as
    # Spectr's format wrappers.
    target_sources(Spectr_ForgeAdapter INTERFACE
        $<TARGET_OBJECTS:${SPECTR_NATIVE_CORE_TARGET}>)
    target_link_libraries(Spectr_ForgeAdapter INTERFACE
        "${SPECTR_NATIVE_CORE_TARGET}")
endif()

# ── Product icon ───────────────────────────────────────────────────────
# Spectr's own five-bar spectrum mark, on the dark ground the editor chrome
# already uses. tools/icon/generate_icon.py rebuilds every asset from the
# logo geometry; resources/icon/spectr-icon.svg is the vector source.
#
# The icon is attached to all four macOS bundles. The plugin formats carry
# it for artifact completeness, not for display: measured on macOS 26,
# CFBundleIconFile is inert on a non-.app bundle. A .vst3/.component/.clap
# that declares the key and ships the .icns still draws Finder's generic
# bundle icon, and third-party plugins that declare it (Roland's, and
# others in /Library/Audio/Plug-Ins) draw generic too. The only mechanism
# that does render is a custom Finder icon -- an `Icon\r` resource fork
# plus a com.apple.FinderInfo xattr on the bundle directory -- which
# `codesign --strict` rejects as "resource fork, Finder information, or
# similar detritus not allowed". Spectr ships signed and notarized, so that
# route is deliberately not taken. Nothing here promises a visible icon;
# it puts the asset where Apple documents it belongs.
#
# No DAW reads the key either -- including AVAudioUnitComponent.icon, the
# one plausible host-side route, which returns a generic image for every
# component that declares it. The mechanism that does put artwork in a host
# is the VST3 Snapshots convention: a PNG under Contents/Resources/Snapshots
# named for the processor's class UID, which Cubase and Nuendo consume.
# Spectr ships none yet; that is the path to take if branding is wanted.
#
# The committed .icns is attached directly rather than through
# pulp_app_icon(). That helper takes a single 1024 PNG and downscales it
# with sips, whose Lanczos kernel overshoots on the tile edge: at 16px it
# rings the border with bright halos and smears the five bars into one
# blob. resources/icon/Spectr.icns instead carries a render laid out on
# each size's own pixel grid. Both mechanisms are stock CMake bundle
# wiring; this one just supplies the finished asset.
if(APPLE)
    set_source_files_properties(resources/icon/Spectr.icns PROPERTIES
        MACOSX_PACKAGE_LOCATION Resources)
    foreach(_spectr_icon_target
            ${SPECTR_NATIVE_STANDALONE_TARGET}
            ${SPECTR_NATIVE_VST3_TARGET}
            ${SPECTR_NATIVE_AU_TARGET}
            ${SPECTR_NATIVE_CLAP_TARGET})
        if(TARGET ${_spectr_icon_target})
            target_sources(${_spectr_icon_target} PRIVATE
                resources/icon/Spectr.icns)
            set_target_properties(${_spectr_icon_target} PROPERTIES
                MACOSX_BUNDLE_ICON_FILE "Spectr.icns")
        endif()
    endforeach()
endif()

# ── In-app updates (Sparkle 2) ─────────────────────────────────────────
# Spectr.app only; see cmake/SpectrSparkle.cmake and docs/updates.md.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/SpectrSparkle.cmake)
spectr_configure_sparkle(${SPECTR_NATIVE_STANDALONE_TARGET} "${_spectr_id_KIND}")

foreach(_forbidden_native_source
        src/ui/editor_view.cpp
        resources/editor.html)
    list(FIND SPECTR_NATIVE_SOURCES "${_forbidden_native_source}"
         _forbidden_native_source_index)
    if(NOT _forbidden_native_source_index EQUAL -1)
        message(FATAL_ERROR
            "Shipping Spectr must not compile ${_forbidden_native_source}")
    endif()
endforeach()

# ── Source-preserving editor asset ─────────────────────────────────────
# The reviewed Release 1 HTML remains available as an explicit, independently
# buildable oracle. It is never part of the default shipping artifact graph.
option(SPECTR_BUILD_WEBVIEW_REFERENCE
       "Build the frozen WebView comparison artifacts" OFF)
pulp_add_binary_data(spectr_editor_assets
    SOURCES resources/editor.html
    NAMESPACE spectr_editor
)

# ── Tests ──────────────────────────────────────────────────────────────
# Test executables and their negative-control registrations are only part of
# the seam-enabled validation build.  Release/consumer builds must not require
# developer-only SDK targets such as Pulp::audio-analysis.
if(SPECTR_ENABLE_TEST_SEAMS)

include(FetchContent)
FetchContent_Declare(Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.7.1
)
FetchContent_MakeAvailable(Catch2)
include(CTest)

# Plugin identity: the shipping identifiers are pinned and a dev identity
# (SPECTR_DEV_IDENTITY) changes every one a host keys on. Pure CMake, so it
# runs in every configuration regardless of which identity this tree builds.
add_test(NAME Spectr-plugin-identity
    COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_SOURCE_DIR}/test/identity_check.cmake)

# AAX stays optional: off by default, and enabling it without a usable
# developer-supplied SDK fails with a message that says what to do. The first
# test exercises cmake/SpectrAAX.cmake directly; the second configures scratch
# projects against this build's real Pulp SDK package, with no AAX SDK present.
add_test(NAME Spectr-aax-option
    COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_SOURCE_DIR}/test/aax_option_test.cmake)
add_test(NAME Spectr-aax-configure
    COMMAND ${CMAKE_COMMAND}
        -DSPECTR_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
        -DPULP_DIR_UNDER_TEST=${Pulp_DIR}
        -DSCRATCH=${CMAKE_CURRENT_BINARY_DIR}/aax-configure-test
        -P ${CMAKE_CURRENT_SOURCE_DIR}/test/aax_configure_test.cmake)
list(APPEND CMAKE_MODULE_PATH ${catch2_SOURCE_DIR}/extras)
include(Catch)

# Does the resolved Pulp SDK actually ship the WebView editor path? A cutover SDK
# is built with PULP_BUILD_WEBVIEW=OFF, which removes EditorBridge::attach_webview,
# WebViewPanel::create and the embedded-resource fetcher. Link them anyway and the
# test binaries fail with undefined arm64 symbols while the shipping plugin targets
# — which build from SPECTR_NATIVE_SOURCES — stay green, so the breakage looks like
# a product failure when it is only the legacy test graph.
set(SPECTR_SDK_HAS_WEBVIEW OFF)
set(SPECTR_SDK_HAS_DESIGN_IMPORT OFF)
if(TARGET Pulp::view)
    get_target_property(_spectr_pulp_view_defs Pulp::view INTERFACE_COMPILE_DEFINITIONS)
    if(_spectr_pulp_view_defs MATCHES "PULP_BUILD_WEBVIEW=1")
        set(SPECTR_SDK_HAS_WEBVIEW ON)
    endif()
    if(_spectr_pulp_view_defs MATCHES "PULP_HAS_DESIGN_IMPORT=1")
        set(SPECTR_SDK_HAS_DESIGN_IMPORT ON)
    endif()
    unset(_spectr_pulp_view_defs)
endif()

if(SPECTR_SDK_HAS_WEBVIEW)
    set(SPECTR_TEST_SOURCES ${SPECTR_SOURCES})
    set(SPECTR_TEST_WEBVIEW_CASES test/test_editor_bridge.cpp)
    # spectr_native_assets is an embedded-data object library, not the native
    # editor implementation, so it links on a WebView SDK too. The materialized
    # document/runtime.js contract cases read those blobs and nothing else; gate
    # them on the blobs being present, never on which editor path the SDK ships,
    # or they silently compile out on exactly the SDK the acceptance gate uses.
    set(SPECTR_TEST_ASSET_TARGET spectr_native_assets spectr_editor_assets)
else()
    # Browser-free SDK: use the same source list the shipping plugins use and drop
    # the one case that exercises the WebView editor directly.
    set(SPECTR_TEST_SOURCES ${SPECTR_NATIVE_SOURCES})
    set(SPECTR_TEST_WEBVIEW_CASES)
    # The native source list carries native_editor.cpp, whose generated JS/document
    # blobs live in spectr_native_assets. Keep spectr_editor_assets linked too: the
    # import-fidelity cases compare the native render against editor.html, and that
    # is a TEST FIXTURE. N5 forbids editor.html inside a shipping bundle, not inside
    # a test binary, so dropping it here would delete the browser-oracle coverage
    # this cutover depends on while proving nothing about the product.
    set(SPECTR_TEST_ASSET_TARGET spectr_native_assets spectr_editor_assets)
endif()

# Source-copy test targets compile the native editor themselves rather than
# linking the product core. Keep their UI contract identical to the product so
# a Vellum-only SDK selects the Vellum headers and view-free bridge libraries.
set(_spectr_test_ui_libraries Pulp::format Pulp::audio-analysis)
set(_spectr_test_ui_definitions)
if(SPECTR_VELLUM_EDITOR_PACKAGE)
    list(APPEND _spectr_test_ui_definitions SPECTR_VELLUM_EDITOR_PACKAGE=1)
    if(PULP_SDK_UI_FROM_VELLUM)
        list(APPEND _spectr_test_ui_libraries
            Pulp::editor-bridge Pulp::vellum-audio Pulp::vellum-components Pulp::dataplane)
    else()
        list(APPEND _spectr_test_ui_libraries Pulp::view Pulp::vellum-audio)
    endif()
else()
    list(APPEND _spectr_test_ui_libraries Pulp::view)
endif()

# A Vellum-mode SDK ships no definition of add_app_update_handlers()
# (pulp-format-view is empty there). A test target that compiles
# editor_bridge.cpp also needs Spectr's own Vellum answer, as the products do.
function(spectr_add_vellum_app_updates target)
    if(PULP_SDK_UI_FROM_VELLUM)
        target_sources(${target} PRIVATE src/ui/vellum_editor_app_updates.cpp)
    endif()
endfunction()

add_executable(Spectr-test
    test/test_spectr.cpp
    test/test_modulation_routing.cpp
    test/test_modulation_freeze.cpp
    test/test_band_state.cpp
    test/test_viewport.cpp
    test/test_analyzer_bridge.cpp
    test/test_m4_state.cpp
    test/test_edit_engine.cpp
    test/test_editor_resize.cpp
    test/test_pattern.cpp
    ${SPECTR_TEST_WEBVIEW_CASES}
    test/test_preset.cpp
    test/test_snapshot.cpp
    test/test_param_surface.cpp
    test/test_param_macro.cpp
    test/test_mode_bridge.cpp
    test/test_mask_renderer.cpp
    test/test_tracking_transition.cpp
    test/test_tracking_transition_sweep.cpp
    test/test_render_mode.cpp
    test/test_audio_glitches.cpp
    test/test_freeze.cpp
    test/test_freeze_length.cpp
    test/test_embedded_package_identity.cpp
    test/test_freeze_click.cpp
    test/test_freeze_level.cpp
    test/test_level_controls.cpp
    test/test_auto_gain_v2.cpp
    test/test_auto_gain_v2_transients.cpp
    ${SPECTR_TEST_SOURCES}
)
spectr_add_vellum_app_updates(Spectr-test)
if(SPECTR_SDK_HAS_DESIGN_IMPORT)
    # Import-fidelity exercises pulp::view::parse_claude_bundle, which is
    # intentionally absent from the normal browser-free SDK. Keep the cases
    # in the design-import lane instead of allowing an SDK capability mismatch
    # to make every Windows audio build fail at link time.
    target_sources(Spectr-test PRIVATE test/test_import_fidelity.cpp)
endif()
target_link_libraries(Spectr-test PRIVATE
    ${_spectr_test_ui_libraries}
    Catch2::Catch2WithMain
    ${SPECTR_TEST_ASSET_TARGET}
)
target_include_directories(Spectr-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_definitions(Spectr-test PRIVATE
    $<$<NOT:$<BOOL:${SPECTR_SDK_HAS_WEBVIEW}>>:SPECTR_NATIVE_EDITOR=1>
    ${_spectr_test_ui_definitions}
    # A test binary, never shipped: its negative controls need the plants.
    SPECTR_ENABLE_TEST_SEAMS=1
    SPECTR_NATIVE_ASSETS=1
    SPECTR_AUTHORED_DESIGN_W=${SPECTR_AUTHORED_WIDTH}
    SPECTR_AUTHORED_DESIGN_H=${SPECTR_AUTHORED_HEIGHT}
    SPECTR_HOST_PREFERRED_W=${SPECTR_HOST_PREFERRED_WIDTH}
    SPECTR_HOST_PREFERRED_H=${SPECTR_HOST_PREFERRED_HEIGHT}
    SPECTR_HOST_MIN_W=${SPECTR_HOST_MIN_WIDTH}
    SPECTR_HOST_MIN_H=${SPECTR_HOST_MIN_HEIGHT}
    SPECTR_HOST_MAX_W=${SPECTR_HOST_MAX_WIDTH}
    SPECTR_HOST_MAX_H=${SPECTR_HOST_MAX_HEIGHT}
    SPECTR_EDITOR_BACKGROUND_RGB=${SPECTR_EDITOR_BACKGROUND_RGB}
    PULP_PLUGIN_DESIGN_W=${SPECTR_HOST_PREFERRED_WIDTH}
    PULP_PLUGIN_DESIGN_H=${SPECTR_HOST_PREFERRED_HEIGHT}
    PULP_PLUGIN_DESIGN_MIN_W=${SPECTR_HOST_MIN_WIDTH}
    PULP_PLUGIN_DESIGN_MIN_H=${SPECTR_HOST_MIN_HEIGHT}
    PULP_PLUGIN_DESIGN_MAX_W=${SPECTR_HOST_MAX_WIDTH}
    PULP_PLUGIN_DESIGN_MAX_H=${SPECTR_HOST_MAX_HEIGHT}
    SPECTR_FFT_SIZE=${SPECTR_FFT_SIZE}
    SPECTR_ANALYSIS_HOP=${SPECTR_ANALYSIS_HOP}
    SPECTR_PULP_SDK_SOURCE_GIT_SHA="${SPECTR_PULP_SDK_SOURCE_GIT_SHA_VALUE}"
    SPECTR_PULP_SDK_PROVENANCE_EXACT=$<BOOL:${SPECTR_PULP_SDK_SOURCE_GIT_SHA_VALUE}>
    SPECTR_PRODUCT_GIT_SHA="${SPECTR_SOURCE_GIT_SHA}"
    SPECTR_PRODUCT_GIT_DIRTY=$<BOOL:${SPECTR_SOURCE_GIT_DIRTY}>
)
catch_discover_tests(Spectr-test)

if(SPECTR_BUILD_FORGE_ADAPTER)
    add_executable(Spectr-forge-adapter-test test/test_forge_adapter.cpp)
    target_link_libraries(Spectr-forge-adapter-test PRIVATE
        Spectr::ForgeAdapter Catch2::Catch2WithMain Pulp::host)
    # pulp_add_plugin exposes the product core as an OBJECT target.  The
    # adapter test is a standalone executable, so include those objects
    # explicitly instead of relying on the format wrappers to pull them in.
    target_sources(Spectr-forge-adapter-test PRIVATE
        $<TARGET_OBJECTS:${SPECTR_NATIVE_CORE_TARGET}>)
    target_include_directories(Spectr-forge-adapter-test PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_compile_definitions(Spectr-forge-adapter-test PRIVATE
        SPECTR_AUTHORED_DESIGN_W=${SPECTR_AUTHORED_WIDTH}
        SPECTR_AUTHORED_DESIGN_H=${SPECTR_AUTHORED_HEIGHT}
        SPECTR_HOST_PREFERRED_W=${SPECTR_HOST_PREFERRED_WIDTH}
        SPECTR_HOST_PREFERRED_H=${SPECTR_HOST_PREFERRED_HEIGHT}
        SPECTR_HOST_MIN_W=${SPECTR_HOST_MIN_WIDTH}
        SPECTR_HOST_MIN_H=${SPECTR_HOST_MIN_HEIGHT}
        SPECTR_HOST_MAX_W=${SPECTR_HOST_MAX_WIDTH}
        SPECTR_HOST_MAX_H=${SPECTR_HOST_MAX_HEIGHT})
    catch_discover_tests(Spectr-forge-adapter-test)
endif()
# The stream-start case with the framework's full-overlap stream start turned
# off (SpectralFrameEngineConfig::full_overlap_stream_start = false): the
# measurement must reject it, or it could not see the fade it exists to catch.
add_test(NAME Spectr-stream-start-negative-control
    COMMAND Spectr-test "The first samples of a stream reach the output at full level")
set_tests_properties(Spectr-stream-start-negative-control PROPERTIES
    ENVIRONMENT SPECTR_PLANT_NO_FULL_OVERLAP=1 WILL_FAIL TRUE TIMEOUT 120)
# A Latency switch with the warm-up and crossfade removed -- the cut it used to
# be. The dropout and click measurement must reject it.
add_test(NAME Spectr-render-switch-negative-control
    COMMAND Spectr-test "A Latency switch neither drops out nor clicks in either direction")
set_tests_properties(Spectr-render-switch-negative-control PROPERTIES
    ENVIRONMENT SPECTR_PLANT_HARD_RENDER_SWITCH=1 WILL_FAIL TRUE TIMEOUT 300)
# The 32-sample deadline gate with a planted per-hop burst: it must fail.
add_test(NAME Spectr-deadline-negative-control
    COMMAND Spectr-test "Tracking keeps every callback inside a 32-sample deadline at 48 kHz")
set_tests_properties(Spectr-deadline-negative-control PROPERTIES
    ENVIRONMENT SPECTR_PLANT_CALLBACK_BURST=150000 WILL_FAIL TRUE TIMEOUT 300)
add_test(NAME Spectr-deadline-96k-negative-control
    COMMAND Spectr-test "Both modes keep every callback inside a 32-sample deadline at 96 kHz")
set_tests_properties(Spectr-deadline-96k-negative-control PROPERTIES
    ENVIRONMENT SPECTR_PLANT_CALLBACK_BURST=120000 WILL_FAIL TRUE TIMEOUT 300)

# Trace categories: a PULP_TRACE_* category the SDK never declared compiles in
# the shipping build (the macros are no-ops there) and breaks the first traced
# build. Checked against the SDK's own declared list, with a planted control.
find_package(Python3 QUIET COMPONENTS Interpreter)
get_filename_component(_spectr_pulp_trace_header
    "${Pulp_DIR}/../../../include/pulp/runtime/trace.hpp" ABSOLUTE)
if(Python3_Interpreter_FOUND AND EXISTS "${_spectr_pulp_trace_header}")
    add_test(NAME Spectr-trace-categories
        COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_trace_categories.py
            --trace-header "${_spectr_pulp_trace_header}")
    add_test(NAME Spectr-trace-categories-control
        COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_trace_categories.py
            --trace-header "${_spectr_pulp_trace_header}" --self-test)
    set_tests_properties(Spectr-trace-categories Spectr-trace-categories-control
        PROPERTIES TIMEOUT 60)
endif()

# The product-independent loudness-compensation unit behind Auto Gain v2
# (include/spectr/upstream/loudness_compensation.hpp). Its tests link Pulp and
# Catch2 only -- no Spectr target -- so the header and this file move upstream
# together. Its own executable because it counts allocations with a global
# operator new.
add_executable(Spectr-loudness-compensation-test test/test_loudness_compensation.cpp)
target_link_libraries(Spectr-loudness-compensation-test PRIVATE
    Pulp::signal Catch2::Catch2WithMain)
target_include_directories(Spectr-loudness-compensation-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
catch_discover_tests(Spectr-loudness-compensation-test)

# Auto Gain v1 vs v2 corpus sweep: ADVISORY, not a test. Driven by
# tools/autogain_corpus_report.py, which builds the license-clean corpus
# (quality-lab corpus.py provenance), runs this, and writes the report.
# Built exactly as Spectr-test is (same sources, assets and build contract),
# so the Spectr it renders is the one the gates measure.
add_executable(Spectr-autogain-sweep EXCLUDE_FROM_ALL
    tools/autogain_sweep.cpp ${SPECTR_TEST_SOURCES})
spectr_add_vellum_app_updates(Spectr-autogain-sweep)
target_link_libraries(Spectr-autogain-sweep PRIVATE
    ${_spectr_test_ui_libraries} ${SPECTR_TEST_ASSET_TARGET})
target_include_directories(Spectr-autogain-sweep PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/test)
get_target_property(_spectr_sweep_defs Spectr-test COMPILE_DEFINITIONS)
target_compile_definitions(Spectr-autogain-sweep PRIVATE ${_spectr_sweep_defs})

if(SPECTR_SHARED_PRODUCT_ACCEPTANCE)
    add_executable(Spectr-shared-product-acceptance EXCLUDE_FROM_ALL
        test/test_shared_product_acceptance.cpp ${SPECTR_NATIVE_SOURCES})
    spectr_add_vellum_app_updates(Spectr-shared-product-acceptance)
    target_link_libraries(Spectr-shared-product-acceptance PRIVATE
        ${_spectr_test_ui_libraries} Catch2::Catch2WithMain spectr_native_assets)
    target_compile_definitions(Spectr-shared-product-acceptance PRIVATE
        ${_spectr_test_ui_definitions})
    spectr_configure_native_target(Spectr-shared-product-acceptance)
    target_compile_definitions(Spectr-shared-product-acceptance PRIVATE SPECTR_NATIVE_ASSETS=1)
    add_test(NAME Spectr-shared-product-acceptance COMMAND Spectr-shared-product-acceptance)
    set_tests_properties(Spectr-shared-product-acceptance PROPERTIES TIMEOUT 300 RESOURCE_LOCK pulp_gpu)
    # The latency matrix with the reported figure planted one sample wrong:
    # the measurement must reject it.
    add_test(NAME Spectr-shared-latency-matrix-negative-control
        COMMAND Spectr-shared-product-acceptance "[latency-matrix]")
    set_tests_properties(Spectr-shared-latency-matrix-negative-control PROPERTIES
        ENVIRONMENT SPECTR_LATENCY_PLANT_OFFSET=1 WILL_FAIL TRUE TIMEOUT 300 RESOURCE_LOCK pulp_gpu)
endif()


# Opt-in offline STFT baseline and receipt validation. Neither establishes
# shared-memory execution or realtime deadlines. The executable is excluded
# from the default build and must be built explicitly before running its test.
if(SPECTR_GPU_AUDIO_PERF_FIXTURE)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(NOT Python3_Interpreter_FOUND)
        message(FATAL_ERROR
            "SPECTR_GPU_AUDIO_PERF_FIXTURE requires a Python3 interpreter")
    endif()
    add_executable(Spectr-gpu-stft-baseline EXCLUDE_FROM_ALL
        test/gpu_stft_baseline.cpp)
    target_link_libraries(Spectr-gpu-stft-baseline PRIVATE Pulp::gpu-audio)
    add_test(NAME Spectr-gpu-stft-baseline COMMAND Spectr-gpu-stft-baseline)
    add_test(NAME Spectr-gpu-stft-rejection-controls
        COMMAND Spectr-gpu-stft-baseline --rejection-controls)
    set_tests_properties(Spectr-gpu-stft-baseline PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 60)
    add_test(NAME Spectr-gpu-audio-contention-contract
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_gpu_audio_contention_trace.py)
    set_tests_properties(Spectr-gpu-audio-contention-contract PROPERTIES
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        TIMEOUT 30)
endif()

if(SPECTR_SHARED_SPECTRAL_FIXTURE)
    add_library(SpectrSharedSpectralBridge STATIC EXCLUDE_FROM_ALL
        src/experimental/shared_spectral_bridge.cpp
        src/experimental/shared_spectral_partition_adapter.cpp
        src/experimental/shared_spectral_renderer.cpp src/mask_renderer.cpp)
    target_include_directories(SpectrSharedSpectralBridge PUBLIC include)
    target_compile_definitions(SpectrSharedSpectralBridge PRIVATE SPECTR_ENABLE_EFFECTIVE_FRAME_OBSERVER=1)
    target_compile_definitions(SpectrSharedSpectralBridge PUBLIC SPECTR_ENABLE_TEST_SEAMS=1)
    target_link_libraries(SpectrSharedSpectralBridge PUBLIC Pulp::gpu-audio Pulp::format)
    add_executable(Spectr-shared-spectral-fixture EXCLUDE_FROM_ALL
        test/test_shared_spectral_fixture.cpp)
    target_link_libraries(Spectr-shared-spectral-fixture PRIVATE SpectrSharedSpectralBridge)
    add_test(NAME Spectr-shared-spectral-fixture COMMAND Spectr-shared-spectral-fixture)
    set_tests_properties(Spectr-shared-spectral-fixture PROPERTIES TIMEOUT 60 RESOURCE_LOCK pulp_gpu)
    add_executable(Spectr-shared-spectral-partitions EXCLUDE_FROM_ALL
        test/test_shared_spectral_partitions.cpp)
    target_link_libraries(Spectr-shared-spectral-partitions PRIVATE
        SpectrSharedSpectralBridge Pulp::audio-analysis)
    add_test(NAME Spectr-shared-spectral-partitions COMMAND Spectr-shared-spectral-partitions)
    set_tests_properties(Spectr-shared-spectral-partitions PROPERTIES TIMEOUT 120 RESOURCE_LOCK pulp_gpu)
    add_executable(Spectr-shared-spectral-controls EXCLUDE_FROM_ALL test/test_shared_spectral_controls.cpp)
    target_link_libraries(Spectr-shared-spectral-controls PRIVATE SpectrSharedSpectralBridge Pulp::audio-analysis)
    add_test(NAME Spectr-shared-spectral-controls COMMAND Spectr-shared-spectral-controls)
    set_tests_properties(Spectr-shared-spectral-controls PROPERTIES TIMEOUT 180 RESOURCE_LOCK pulp_gpu)
    add_executable(Spectr-shared-spectral-renderer EXCLUDE_FROM_ALL test/test_shared_spectral_renderer.cpp)
    target_link_libraries(Spectr-shared-spectral-renderer PRIVATE SpectrSharedSpectralBridge Pulp::audio-analysis)
    add_test(NAME Spectr-shared-spectral-renderer COMMAND Spectr-shared-spectral-renderer)
    set_tests_properties(Spectr-shared-spectral-renderer PROPERTIES TIMEOUT 180 RESOURCE_LOCK pulp_gpu)
    add_executable(Spectr-shared-spectral-scaling EXCLUDE_FROM_ALL test/test_shared_spectral_scaling.cpp)
    target_link_libraries(Spectr-shared-spectral-scaling PRIVATE SpectrSharedSpectralBridge Pulp::audio-analysis)
    add_test(NAME Spectr-shared-spectral-scaling COMMAND Spectr-shared-spectral-scaling)
    set_tests_properties(Spectr-shared-spectral-scaling PROPERTIES TIMEOUT 180 RESOURCE_LOCK pulp_gpu)
    add_executable(Spectr-shared-spectral-layers EXCLUDE_FROM_ALL test/test_shared_spectral_layers.cpp)
    target_link_libraries(Spectr-shared-spectral-layers PRIVATE SpectrSharedSpectralBridge Pulp::audio-analysis)
    add_test(NAME Spectr-shared-spectral-layers COMMAND Spectr-shared-spectral-layers)
    set_tests_properties(Spectr-shared-spectral-layers PROPERTIES TIMEOUT 180 RESOURCE_LOCK pulp_gpu)
    # Freeze's held wet source through the shared renderer, against the CPU
    # linear-phase renderer. The plant installs no source on the shared
    # renderer and must fail.
    # Report-only: where and why the shared renderer falls back to its CPU
    # path in a paced session (steady, transport reset, CPU load, late host).
    add_executable(Spectr-shared-spectral-fallback-trace EXCLUDE_FROM_ALL test/test_shared_spectral_fallbacks.cpp)
    target_link_libraries(Spectr-shared-spectral-fallback-trace PRIVATE SpectrSharedSpectralBridge)
    add_executable(Spectr-shared-spectral-freeze EXCLUDE_FROM_ALL test/test_shared_spectral_freeze.cpp)
    target_link_libraries(Spectr-shared-spectral-freeze PRIVATE SpectrSharedSpectralBridge Pulp::audio-analysis)
    add_test(NAME Spectr-shared-spectral-freeze COMMAND Spectr-shared-spectral-freeze)
    add_test(NAME Spectr-shared-spectral-freeze-negative-control COMMAND Spectr-shared-spectral-freeze)
    set_tests_properties(Spectr-shared-spectral-freeze-negative-control PROPERTIES
        ENVIRONMENT SPECTR_FREEZE_PLANT_DROP_SOURCE=1 WILL_FAIL TRUE)
    set_tests_properties(Spectr-shared-spectral-freeze Spectr-shared-spectral-freeze-negative-control
        PROPERTIES TIMEOUT 240 RESOURCE_LOCK pulp_gpu)
    add_executable(Spectr-shared-spectral-mix EXCLUDE_FROM_ALL test/test_shared_spectral_mix.cpp)
    target_link_libraries(Spectr-shared-spectral-mix PRIVATE SpectrSharedSpectralBridge Pulp::audio-analysis)
    add_test(NAME Spectr-shared-spectral-mix COMMAND Spectr-shared-spectral-mix)
    set_tests_properties(Spectr-shared-spectral-mix PROPERTIES TIMEOUT 180 RESOURCE_LOCK pulp_gpu)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME Spectr-shared-spectral-host-inventory
            COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/test/test_shared_spectral_host_inventory.py)
        add_test(NAME Spectr-shared-spectral-trace-validator
            COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/test/test_shared_spectral_trace_accounting.py)
    endif()
    add_executable(Spectr-shared-spectral-trace-accounting EXCLUDE_FROM_ALL test/test_shared_spectral_trace_accounting.cpp)
    target_link_libraries(Spectr-shared-spectral-trace-accounting PRIVATE SpectrSharedSpectralBridge Pulp::audio-analysis)
    add_test(NAME Spectr-shared-spectral-trace-accounting COMMAND Spectr-shared-spectral-trace-accounting)
    set_tests_properties(Spectr-shared-spectral-trace-accounting PROPERTIES TIMEOUT 60)
    add_executable(Spectr-shared-spectral-reset EXCLUDE_FROM_ALL test/test_shared_spectral_reset.cpp)
    target_link_libraries(Spectr-shared-spectral-reset PRIVATE SpectrSharedSpectralBridge Pulp::audio-analysis)
    add_test(NAME Spectr-shared-spectral-reset COMMAND Spectr-shared-spectral-reset)
    set_tests_properties(Spectr-shared-spectral-reset PROPERTIES TIMEOUT 180 RESOURCE_LOCK pulp_gpu)

endif()

# The recall rule's negative controls.
#
# "A project saved before the mode existed reopens in Mixing" is the contract
# that makes this feature safe to ship, and a contract nobody has watched
# reject the defect it forbids is not a contract. SPECTR_RENDER_MODE_PLANT
# reinstates exactly that defect in the product -- absence resolving to some
# other mode instead of the authored one -- and the two cases below invert
# their own verdict when they see the plant, so each row is green only when
# the contract OBSERVES the defect.
#
# The inversion lives inside the binary rather than in WILL_FAIL because
# WILL_FAIL accepts any non-zero exit: a usage error, a missing symbol, or a
# filter that matches nothing would all have satisfied it while proving
# nothing. Verified by hand before registering: unplanted the case exits 0
# with 9 assertions, planted it exits 0 with 3 (the inverted branch), and a
# filter matching no case exits 2 rather than 0 -- so a renamed test fails
# this row instead of silently passing it.
add_test(NAME Spectr-render-mode-migration-negative-control
    COMMAND ${CMAKE_COMMAND} -E env
        SPECTR_RENDER_MODE_PLANT=migration-adopts-other-mode
        $<TARGET_FILE:Spectr-test>
        "A project authored before the render mode existed reopens Mixing")
set_tests_properties(Spectr-render-mode-migration-negative-control PROPERTIES
    TIMEOUT 120)

# The same plant against the unplanted contract, so the pair proves the rule
# holds AND can be broken. Without this row the one above could be green
# because the contract is inert rather than because the plant was caught.
add_test(NAME Spectr-render-mode-migration-holds
    COMMAND $<TARGET_FILE:Spectr-test>
        "A project authored before the render mode existed reopens Mixing")
set_tests_properties(Spectr-render-mode-migration-holds PROPERTIES
    TIMEOUT 120)

# ── Tracking transition shaping: six gates, each with its inversion ────────
#
# Each plant substitutes a DEFECT into the subject of one gate and requires the
# gate to reject it. The inversion lives inside the binary rather than in
# WILL_FAIL, which accepts any non-zero exit: a usage error, a missing symbol,
# or a filter matching nothing would all satisfy WILL_FAIL while measuring
# nothing.
#
# SPECTR_TRANSITION_PLANT_REQUIRED closes the mirror of that hole. Without it a
# plant row is vacuously green the moment its plant variable is stripped or
# misspelled -- `planted()` returns false, the ORDINARY path runs, and the row
# exits 0 having proved nothing. With it, the test refuses to pass unless its
# plant actually arrived. Verified: stripping or mistyping the plant on any of
# the six rows exits 42 rather than 0, and a filter matching no case exits 2.
#
# Verified in BOTH directions before registering. With its defect removed each
# row exits 42 with exactly one failed assertion, so none of them is an
# inversion that cannot fail; a filter matching no case exits 2 rather than 0,
# so a renamed test reddens these rows instead of silently passing them.
#
# The plants, and what each would let through if it were absent:
#   brick-wall         the design that shipped before this change, as its own
#                      committed measured numbers. Its three rules are asserted
#                      SEPARATELY, because one REQUIRE_FALSE over the
#                      conjunction is a single assertion that whichever rule
#                      happened to trip would satisfy, leaving the other two
#                      undemonstrated.
#   narrow-regression  a real 5 dB regression injected into band 6 -- the
#                      clamped regime, where shaping can change a band without
#                      room to deepen it, and the only place this change is
#                      known to cost anything.
#   roomy-band         swaps the field for one whose bands have room, proving
#                      the "left exactly as drawn" comparison can observe a
#                      difference at all.
#   eq-drift           adds 1 dB to the drawn reference, proving the ordinary-EQ
#                      gate observes a drift rather than agreeing with whatever
#                      it measured.
#   detection-floor-clamped
#                      an instrument that bottoms out at -75 dB -- above the
#                      -80 dB depth gate -- proving the detection-floor control
#                      rejects a path that cannot see past the line it guards.
#   whole-bin-edges    places every band edge on a whole design bin, through the
#                      shaping function's OWN quantum argument rather than a
#                      rounding step written beside it, so the control is the
#                      product at a different argument. That is the placement
#                      this design replaced, and it reads 6.96 Hz of peak
#                      frequency modulation against 1.24 Hz for sub-bin
#                      placement, so the gate is not merely passing on a number
#                      it cannot move.
#   symmetric-kept     substitutes the surviving kept-band widths the SYMMETRIC
#                      placement actually measured through this same renderer,
#                      proving the kept-width gate rejects the placement it was
#                      written to replace rather than restating today's build.
# The depth rule's OTHER control: the instrument, not the design.
#
# "Tracking realises a drawn null at the design floor" asserts a supremum at or
# under -80 dB, which is worth nothing unless the path can report a number under
# -80 dB at all. The case proves that by drawing a ladder of depths and showing
# the reading follows the drawing down to a floor with margin under the gate.
# SPECTR_TRANSITION_PLANT=detection-floor-clamped substitutes the exact defect
# that control forbids -- an instrument that bottoms out at -75 dB, above the
# gate -- and the row is green only when both halves of the control reject it.
#
# It is a separate row from brick-wall because the two plant different things:
# brick-wall replaces the DESIGN and proves the three product rules can fail;
# this replaces the INSTRUMENT and proves those rules are reading something.
add_test(NAME Spectr-tracking-transition-detection-floor-negative-control
    COMMAND ${CMAKE_COMMAND} -E env
        SPECTR_TRANSITION_PLANT=detection-floor-clamped
        SPECTR_TRANSITION_PLANT_REQUIRED=1
        $<TARGET_FILE:Spectr-test>
        "Tracking realises a drawn null at the design floor")
set_tests_properties(Spectr-tracking-transition-detection-floor-negative-control
    PROPERTIES TIMEOUT 300)

add_test(NAME Spectr-tracking-transition-depth-negative-control
    COMMAND ${CMAKE_COMMAND} -E env
        SPECTR_TRANSITION_PLANT=brick-wall
        SPECTR_TRANSITION_PLANT_REQUIRED=1
        $<TARGET_FILE:Spectr-test>
        "Tracking realises a drawn null at the design floor")
set_tests_properties(Spectr-tracking-transition-depth-negative-control
    PROPERTIES TIMEOUT 300)

# The kept-side rule's negative control.
#
# This is the rule the shaping change shipped WITHOUT, and its absence is the
# whole reason a kept band could lose a third of its width with four gates
# green. So its control matters more than most: SPECTR_TRANSITION_PLANT=
# symmetric-kept substitutes the surviving widths the SYMMETRIC placement
# actually measured through this same renderer at c9e9c3e, and the row is green
# only when the rule rejects them.
#
# It cannot be replaced by the depth rows above. Coverage reads 100 % on a
# configuration whose kept band measures 18 % of its drawn width, because it
# only ever looks inside the band being REMOVED -- so every existing row here
# would stay green while the defect this rule guards returned in full.
add_test(NAME Spectr-tracking-transition-kept-negative-control
    COMMAND ${CMAKE_COMMAND} -E env
        SPECTR_TRANSITION_PLANT=symmetric-kept
        SPECTR_TRANSITION_PLANT_REQUIRED=1
        $<TARGET_FILE:Spectr-test>
        "A kept band comes back the width it was drawn")
set_tests_properties(Spectr-tracking-transition-kept-negative-control
    PROPERTIES TIMEOUT 300)

add_test(NAME Spectr-tracking-transition-regression-negative-control
    COMMAND ${CMAKE_COMMAND} -E env
        SPECTR_TRANSITION_PLANT=narrow-regression
        SPECTR_TRANSITION_PLANT_REQUIRED=1
        $<TARGET_FILE:Spectr-test>
        "No band is left worse than the unshaped design it replaced")
set_tests_properties(Spectr-tracking-transition-regression-negative-control
    PROPERTIES TIMEOUT 300)

add_test(NAME Spectr-tracking-transition-narrow-band-negative-control
    COMMAND ${CMAKE_COMMAND} -E env
        SPECTR_TRANSITION_PLANT=roomy-band
        SPECTR_TRANSITION_PLANT_REQUIRED=1
        $<TARGET_FILE:Spectr-test>
        "A band with no room for a transition is left exactly as drawn")
set_tests_properties(Spectr-tracking-transition-narrow-band-negative-control
    PROPERTIES TIMEOUT 300)

add_test(NAME Spectr-tracking-transition-eq-negative-control
    COMMAND ${CMAKE_COMMAND} -E env
        SPECTR_TRANSITION_PLANT=eq-drift
        SPECTR_TRANSITION_PLANT_REQUIRED=1
        $<TARGET_FILE:Spectr-test>
        "Transition shaping leaves an ordinary EQ curve where it was drawn")
set_tests_properties(Spectr-tracking-transition-eq-negative-control
    PROPERTIES TIMEOUT 300)

add_test(NAME Spectr-tracking-drag-glide-negative-control
    COMMAND ${CMAKE_COMMAND} -E env
        SPECTR_TRANSITION_PLANT=whole-bin-edges
        SPECTR_TRANSITION_PLANT_REQUIRED=1
        $<TARGET_FILE:Spectr-test>
        "A viewport drag moves Tracking's phase as a glide rather than a staircase")
set_tests_properties(Spectr-tracking-drag-glide-negative-control
    PROPERTIES TIMEOUT 300)

# The swap-handoff rules' negative controls.
#
# Tracking replaces an impulse response underneath running audio on every
# redesign, and what that costs is decided by whether the incoming response
# inherits the convolver's input delay line or starts from silence. The
# shipping renderer crossfades, and that is only safe because the convolver
# renders both sides of the fade against ONE retained history.
# SPECTR_SWAP_PLANT=history-reset drops that history at the swap site, which is
# the defect the rule forbids and the one form of it the current convolver can
# still be made to produce. Both rows below invert their own verdict when they
# see the plant, so each is green only when its rule OBSERVES the defect.
#
# Deliberately only two history-reset rows. The third swap rule, on the
# boundary step a discrete change makes, is NOT registered here: it measures
# the size of a single discrete step, and restarting the history does not
# inflate that -- planted, it scores 1.38 against its own 2.5 gate -- so a
# control row for it would be vacuously green. That rule carries an
# instrument control of its own instead.
#
# The fourth swap rule has its own plant. A drag's fade must span the gap
# between publishes; SPECTR_SWAP_PLANT=fixed-fade holds every swap at the
# floor fade whatever the gap, which is the configuration that shipped before
# the fade followed the gap, and the row is green only when the rule reads the
# 3x larger fast excursion that configuration produces.
add_test(NAME Spectr-swap-unchanged-mask-negative-control
    COMMAND ${CMAKE_COMMAND} -E env
        SPECTR_SWAP_PLANT=history-reset
        SPECTR_SWAP_PLANT_REQUIRED=1
        $<TARGET_FILE:Spectr-test>
        "A redesign that changes nothing changes no sample")
set_tests_properties(Spectr-swap-unchanged-mask-negative-control
    PROPERTIES TIMEOUT 300)

add_test(NAME Spectr-swap-gesture-artifact-negative-control
    COMMAND ${CMAKE_COMMAND} -E env
        SPECTR_SWAP_PLANT=history-reset
        SPECTR_SWAP_PLANT_REQUIRED=1
        $<TARGET_FILE:Spectr-test>
        "A gesture costs no more artifact than the other mode")
set_tests_properties(Spectr-swap-gesture-artifact-negative-control
    PROPERTIES TIMEOUT 300)

add_test(NAME Spectr-swap-fixed-fade-negative-control
    COMMAND ${CMAKE_COMMAND} -E env
        SPECTR_SWAP_PLANT=fixed-fade
        SPECTR_SWAP_PLANT_REQUIRED=1
        $<TARGET_FILE:Spectr-test>
        "A drag's fade spans the gap between publishes")
set_tests_properties(Spectr-swap-fixed-fade-negative-control
    PROPERTIES TIMEOUT 300)

# Routing-lane smoothness. The gate passes on the shipping binary; with
# SPECTR_MODULATION_PLANT=route-step (destinations and amounts switch in one
# block, as they did before the route ramp) the same tests must fail, so the
# gate is proven able to see a step.
add_test(NAME Spectr-route-smoothness-negative-control
    COMMAND ${CMAKE_COMMAND} -E env
        SPECTR_MODULATION_PLANT=route-step
        $<TARGET_FILE:Spectr-test>
        "routing lanes automate smoothly*" "viewport routes automate smoothly")
set_tests_properties(Spectr-route-smoothness-negative-control
    PROPERTIES WILL_FAIL TRUE TIMEOUT 300)

# Level controls (test/test_level_controls.cpp). Each row re-creates the
# defect its gate exists to catch and must be caught by THAT gate: the pass
# expression names the failed assertion, so a crash or an unrelated failure
# does not read as a working control.
add_test(NAME Spectr-level-intensity-ignored-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=intensity-ignored
        $<TARGET_FILE:Spectr-test> "Intensity 50 % turns a +12 dB shape into +6.0 dB")
set_tests_properties(Spectr-level-intensity-ignored-negative-control PROPERTIES
    TIMEOUT 300
    PASS_REGULAR_EXPRESSION "CHECK\\( half == Approx\\(6\\.0\\)")
add_test(NAME Spectr-level-intensity-step-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=intensity-step
        $<TARGET_FILE:Spectr-test> "An Intensity jump ramps: no block moves more than the LFO yardstick")
set_tests_properties(Spectr-level-intensity-step-negative-control PROPERTIES
    TIMEOUT 300
    PASS_REGULAR_EXPRESSION "CHECK\\( worst <= kGateDbPerBlock \\)")
add_test(NAME Spectr-level-autogain-follow-output-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=autogain-follow-output
        $<TARGET_FILE:Spectr-test> "Auto Gain does not pump: a static shape is a constant gain")
set_tests_properties(Spectr-level-autogain-follow-output-negative-control PROPERTIES
    TIMEOUT 300
    PASS_REGULAR_EXPRESSION "CHECK\\( spread <= 0\\.01 \\)")
# Auto Gain v2 (test/test_auto_gain_v2.cpp). Ignoring the material's
# spectrum must fail the accuracy gate; dropping the smoothing and the slew
# limit (each frame replaces the estimate) must fail the pumping gate.
add_test(NAME Spectr-level-autogain-v2-unweighted-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=autogain-v2-unweighted
        $<TARGET_FILE:Spectr-test> "Auto Gain v2 holds narrow material where v1 misses")
set_tests_properties(Spectr-level-autogain-v2-unweighted-negative-control PROPERTIES
    TIMEOUT 300
    PASS_REGULAR_EXPRESSION "CHECK\\( p95 <= 1\\.5 \\)")
add_test(NAME Spectr-level-autogain-v2-no-smoothing-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=autogain-v2-no-smoothing
        $<TARGET_FILE:Spectr-test> "Auto Gain v2 does not pump on steady material")
set_tests_properties(Spectr-level-autogain-v2-no-smoothing-negative-control PROPERTIES
    TIMEOUT 300
    PASS_REGULAR_EXPRESSION "CHECK\\( worst_spread <= 0\\.5 \\)")
# Auto Gain v2 transients (test/test_auto_gain_v2_transients.cpp): the first
# v2 forgot the material at every locate, and followed a change of material or
# a Freeze release only at 6 dB/s behind a 3 s average. Each re-creation must
# fail the gate it motivated.
add_test(NAME Spectr-level-autogain-v2-reset-on-seek-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=autogain-v2-reset-on-seek
        $<TARGET_FILE:Spectr-test> "Auto Gain v2 keeps its level across a locate")
set_tests_properties(Spectr-level-autogain-v2-reset-on-seek-negative-control PROPERTIES
    TIMEOUT 300
    PASS_REGULAR_EXPRESSION "CHECK\\( worst\\.momentary <= kMomentaryGate \\)")
add_test(NAME Spectr-level-autogain-v2-stale-on-change-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=autogain-v2-stale-on-change
        $<TARGET_FILE:Spectr-test> "Auto Gain v2 follows a change of material to quieter and louder")
set_tests_properties(Spectr-level-autogain-v2-stale-on-change-negative-control PROPERTIES
    TIMEOUT 300
    PASS_REGULAR_EXPRESSION "CHECK\\( worst\\.t1db <= kChangeT1dbGate \\)")
add_test(NAME Spectr-level-autogain-v2-stale-freeze-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=autogain-v2-stale-on-change
        $<TARGET_FILE:Spectr-test> "Auto Gain v2 follows a Freeze engage and release")
set_tests_properties(Spectr-level-autogain-v2-stale-freeze-negative-control PROPERTIES
    TIMEOUT 300
    PASS_REGULAR_EXPRESSION "CHECK\\( release\\.t1db <= kChangeT1dbGate \\)")
# Auto Gain v2, third round: each fix's defect re-created must fail its gate.
add_test(NAME Spectr-level-autogain-v2-reprepare-reset-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=autogain-v2-reprepare-reset
        $<TARGET_FILE:Spectr-test> "A host re-prepare keeps Auto Gain's level")
set_tests_properties(Spectr-level-autogain-v2-reprepare-reset-negative-control PROPERTIES
    TIMEOUT 300 PASS_REGULAR_EXPRESSION "CHECK\\( worst_t1db <= 0\\.05 \\)")
add_test(NAME Spectr-level-autogain-v2-restore-as-warm-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=autogain-v2-restore-as-warm
        $<TARGET_FILE:Spectr-test> "A restored estimate on different material converges no slower than a cold start")
set_tests_properties(Spectr-level-autogain-v2-restore-as-warm-negative-control PROPERTIES
    TIMEOUT 300 PASS_REGULAR_EXPRESSION "CHECK\\( worst_extra <= 0\\.0 \\)")
add_test(NAME Spectr-level-autogain-v2-legacy-toggle-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=autogain-v2-legacy-composed-only
        $<TARGET_FILE:Spectr-test> "A session that saved AUTO on before v2 keeps v1 until AUTO is toggled")
set_tests_properties(Spectr-level-autogain-v2-legacy-toggle-negative-control PROPERTIES
    TIMEOUT 300 PASS_REGULAR_EXPRESSION "CHECK\\( f->auto_gain_model\\(\\) == AutoGainModel::material_v2 \\)")
add_test(NAME Spectr-level-autogain-v2-short-persistence-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=autogain-v2-short-persistence
        $<TARGET_FILE:Spectr-test> "Auto Gain v2 does not pump on sparse or alternating or decaying material")
set_tests_properties(Spectr-level-autogain-v2-short-persistence-negative-control PROPERTIES
    TIMEOUT 600 PASS_REGULAR_EXPRESSION "CHECK\\( worst_excess <= 0\\.25 \\)")
# Auto Gain v2, fourth round.
add_test(NAME Spectr-level-autogain-v2-no-drop-path-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=autogain-v2-no-drop-path
        $<TARGET_FILE:Spectr-test> "Auto Gain v2 follows a quieter section after a loud one")
set_tests_properties(Spectr-level-autogain-v2-no-drop-path-negative-control PROPERTIES
    TIMEOUT 300 PASS_REGULAR_EXPRESSION "CHECK\\( worst_t1db <= 2\\.0 \\)")
add_test(NAME Spectr-level-autogain-v2-detect-only-when-on-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=autogain-v2-detect-only-when-on
        $<TARGET_FILE:Spectr-test> "Switching AUTO on after the material changed while it was off")
set_tests_properties(Spectr-level-autogain-v2-detect-only-when-on-negative-control PROPERTIES
    TIMEOUT 300 PASS_REGULAR_EXPRESSION "CHECK\\( worst <= kChangeT1dbGate \\)")
add_test(NAME Spectr-level-autogain-v2-restore-fixed-fade-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_LEVEL_PLANT=autogain-v2-restore-fixed-fade
        $<TARGET_FILE:Spectr-test> "Reopening a project on the same material holds its level")
set_tests_properties(Spectr-level-autogain-v2-restore-fixed-fade-negative-control PROPERTIES
    TIMEOUT 300 PASS_REGULAR_EXPRESSION "CHECK\\( worst <= 2\\.0 \\)")
# The Output LFO destination lands once per block (no ramp): its smoothness
# gate must catch the per-block zipper.
add_test(NAME Spectr-level-target-step-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_MODULATION_PLANT=level-target-step
        $<TARGET_FILE:Spectr-test> "Level targets are smooth: a running LFO and a switch at the crest")
set_tests_properties(Spectr-level-target-step-negative-control PROPERTIES
    TIMEOUT 300
    PASS_REGULAR_EXPRESSION "CHECK\\( worst <= kOutputGateDbPerMs \\)")

# The LFO sampling gates (test/test_modulation_freeze.cpp, [lfo-alias]). With
# every destination reading one phase per block and Output ramping between
# block ends (SPECTR_MODULATION_PLANT=lfo-point-sample: the read that folded a
# fast LFO), a spectral target above the block Nyquist must fail the no-fold
# gate and the Output target must fail its audio-rate gate, so each gate is
# proven able to see the fold it exists to catch.
add_test(NAME Spectr-lfo-alias-spectral-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_MODULATION_PLANT=lfo-point-sample
        $<TARGET_FILE:Spectr-test> "a spectral target reads the LFO's block mean*")
set_tests_properties(Spectr-lfo-alias-spectral-negative-control PROPERTIES
    TIMEOUT 900
    PASS_REGULAR_EXPRESSION "CHECK\\( run\\.report\\.residual_db < control\\.report\\.residual_db \\+ 3\\.0 \\)")
add_test(NAME Spectr-lfo-alias-output-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_MODULATION_PLANT=lfo-point-sample
        $<TARGET_FILE:Spectr-test> "the Output target follows a fast LFO at audio rate*")
set_tests_properties(Spectr-lfo-alias-output-negative-control PROPERTIES
    TIMEOUT 900
    PASS_REGULAR_EXPRESSION "CHECK\\( run\\.report\\.sideband_db - run\\.report\\.residual_db > 20\\.0 \\)")

find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME Spectr-level-help-pins
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/level_help_pins.py)
    add_test(NAME Spectr-level-help-pins-negative-control
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/level_help_pins.py --plant)
    set_tests_properties(Spectr-level-help-pins-negative-control PROPERTIES WILL_FAIL TRUE)
endif()
find_program(SPECTR_NODE_EXECUTABLE node)
if(SPECTR_NODE_EXECUTABLE)
    add_test(NAME Spectr-parity-state-canonical-node
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_parity_state_canonical.mjs)
    set_tests_properties(Spectr-parity-state-canonical-node PROPERTIES TIMEOUT 30)
endif()

set(_spectr_reference_core ${SPECTR_NATIVE_CORE_TARGET})
if(SPECTR_VELLUM_EDITOR_PACKAGE)
    if(SPECTR_LEGACY_NATIVE_VIEW)
        # These reference fixtures exercise the Pulp ViewBridge and its
        # screenshot APIs. Build the same sources with the reference backend.
        add_library(Spectr-pulp-reference-core OBJECT ${SPECTR_NATIVE_SOURCES})
        target_include_directories(Spectr-pulp-reference-core PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}")
        target_link_libraries(Spectr-pulp-reference-core PUBLIC
            Pulp::format ${SPECTR_NATIVE_VIEW_TARGET} spectr_native_assets)
        spectr_configure_native_target(Spectr-pulp-reference-core)
        set(_spectr_reference_core Spectr-pulp-reference-core)
    endif()

    add_executable(Spectr-vellum-editor-test
        test/test_editor_open.cpp
        test/test_vellum_editor_model.cpp
        test/test_vellum_editor_gpu.cpp
        test/test_vellum_audio_display.cpp
        test/test_vellum_app_updates.cpp
        test/test_vellum_header_layout.cpp)
    target_link_libraries(Spectr-vellum-editor-test PRIVATE
        ${SPECTR_NATIVE_CORE_TARGET} SpectrVellumEditor Catch2::Catch2WithMain)
    spectr_configure_native_target(Spectr-vellum-editor-test)
    target_include_directories(Spectr-vellum-editor-test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    if(APPLE)
        set_source_files_properties(test/test_vellum_editor_gpu.cpp PROPERTIES LANGUAGE OBJCXX)
        target_link_libraries(Spectr-vellum-editor-test PRIVATE
            "-framework Metal" "-framework ImageIO" "-framework CoreGraphics")
    endif()
    catch_discover_tests(Spectr-vellum-editor-test TEST_PREFIX "Vellum: "
        PROPERTIES RESOURCE_LOCK spectr_native_materialized_editor SKIP_RETURN_CODE 4)
endif()

if(SPECTR_LEGACY_NATIVE_VIEW)
add_executable(Spectr-native-n1-test
    test/test_native_n1.cpp
    test/test_native_state_parity.cpp
    test/test_editor_open.cpp
)
target_link_libraries(Spectr-native-n1-test PRIVATE
    ${_spectr_reference_core} Catch2::Catch2WithMain
)
spectr_configure_native_target(Spectr-native-n1-test)
# Both cases mount the same heavyweight native materialized editor runtime.
# Keep them mutually exclusive so a CPU-starved frame pump cannot make the
# shorter interaction case observe an event before its host-state response.
catch_discover_tests(Spectr-native-n1-test
    PROPERTIES RESOURCE_LOCK spectr_native_materialized_editor)

# Clicks through the REAL plug-in host NSView and AppKit's event routing. The n1
# rig asks the view tree directly, so it cannot see a press AppKit withholds
# before the tree is consulted (a click into a non-key editor window). Needs a
# window server; it SKIPs rather than passes without one.
if(APPLE)
    add_executable(Spectr-native-host-click-test test/test_native_host_click.mm)
    target_link_libraries(Spectr-native-host-click-test PRIVATE
        ${_spectr_reference_core} Catch2::Catch2WithMain "-framework AppKit")
    spectr_configure_native_target(Spectr-native-host-click-test)
    catch_discover_tests(Spectr-native-host-click-test
        PROPERTIES RESOURCE_LOCK spectr_native_materialized_editor
                   SKIP_RETURN_CODE 4)
endif()
endif()

# The product icon must actually arrive in all four shipped bundles. The
# CMake wiring above is not evidence: CFBundleIconFile is substituted at
# generate time and the .icns is copied by a bundle rule, so either half can
# silently stop happening while the source still reads correctly. This
# inspects the built bundles.
#
# Exit 3 (no bundles built) is deliberately NOT a pass -- CTest fails it --
# so the check cannot go quiet by measuring nothing. Its own negative
# controls are registered beside it: each plants a defect and is required to
# come back RED, which is what keeps this from passing vacuously.
#
# Bundles exist only on Apple, and the detector needs an interpreter; absent
# either, the gate is not registered and the configure log says so, rather
# than being registered as something that trivially succeeds.
find_package(Python3 QUIET COMPONENTS Interpreter)
if(APPLE AND Python3_Interpreter_FOUND)
    add_test(NAME Spectr-bundle-icons
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/bundle_icon_invariants.py
            --build-dir ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(Spectr-bundle-icons PROPERTIES TIMEOUT 60)

    foreach(_spectr_icon_plant strip-key strip-icns)
        add_test(NAME Spectr-bundle-icons-control-${_spectr_icon_plant}
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/bundle_icon_invariants.py
                --build-dir ${CMAKE_CURRENT_BINARY_DIR}
                --plant ${_spectr_icon_plant})
        set_tests_properties(Spectr-bundle-icons-control-${_spectr_icon_plant}
            PROPERTIES TIMEOUT 60)
    endforeach()
else()
    message(STATUS
        "Spectr: Spectr-bundle-icons not registered (needs APPLE + Python3)")
endif()

# Headless capture of the SHIPPING native editor. The browser design source
# carries no Settings > MODULATION group -- the native patch layer injects it --
# so a browser screenshot cannot review that surface. This mounts the real
# materialized runtime through Processor::create_view() and rasterises it with
# Skia (offscreen Dawn+Skia by default, CPU Skia raster on request).
if(SPECTR_LEGACY_NATIVE_VIEW)
add_executable(Spectr-native-shot
    tools/native_shot.cpp
)
target_link_libraries(Spectr-native-shot PRIVATE
    ${_spectr_reference_core}
)
spectr_configure_native_target(Spectr-native-shot)
if(Python3_Interpreter_FOUND)
    add_custom_command(TARGET Spectr-native-shot POST_BUILD
        COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/write_binary_digest.py
            --binary=$<TARGET_FILE:Spectr-native-shot>
            --output=${CMAKE_CURRENT_BINARY_DIR}/Spectr-native-shot.sha256
        BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/Spectr-native-shot.sha256
        VERBATIM)
endif()
endif()

# The joined parity receipt is intentionally a small, dependency-light
# contract test. It proves the comparator can accept an exact same-state
# capture and reject a one-pixel planted mutation before any production
# browser/native verdict is trusted.
if(Python3_Interpreter_FOUND)
    add_test(NAME Spectr-parity-receipt-comparator
        COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_compare_parity_receipts.py)
    add_test(NAME Spectr-materialized-parity-join-boundary
        COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_join_materialized_runtime_parity.py)
    add_test(NAME Spectr-native-parity-receipt-harness
        COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_run_native_parity_capture.py)
    add_test(NAME Spectr-parity-state-canonical
        COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_parity_state_canonical.py)
    add_test(NAME Spectr-parity-authority-manifest
        COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_parity_authority_manifest.py)
    add_test(NAME Spectr-analyzer-fixture-conformance
        COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_analyzer_fixture_conformance.py)
    set_tests_properties(Spectr-parity-receipt-comparator PROPERTIES
        TIMEOUT 30 SKIP_RETURN_CODE 77)
    set_tests_properties(Spectr-materialized-parity-join-boundary PROPERTIES
        TIMEOUT 30 SKIP_RETURN_CODE 77)
    set_tests_properties(Spectr-native-parity-receipt-harness PROPERTIES
        TIMEOUT 30 SKIP_RETURN_CODE 77)
    set_tests_properties(Spectr-parity-state-canonical PROPERTIES TIMEOUT 30)
    add_test(NAME Spectr-parity-authority-manifest-negative-control
        COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_parity_authority_manifest.py
            --expect-missing-authority)
    set_tests_properties(Spectr-parity-authority-manifest PROPERTIES TIMEOUT 30)
    set_tests_properties(Spectr-parity-authority-manifest-negative-control
        PROPERTIES TIMEOUT 30)
    set_tests_properties(Spectr-analyzer-fixture-conformance PROPERTIES
        TIMEOUT 120 SKIP_RETURN_CODE 77)
endif()

# Registered so the shipping native surface is actually captured by CI, not
# merely buildable. This binary's whole point is the offscreen Dawn+Skia GPU
# path (its default backend), so on a host without GPU capture it MUST
# degrade to a loud, CTest-recognized SKIP (exit 77, matched by
# SKIP_RETURN_CODE below) rather than a bare FAIL indistinguishable from a
# real regression -- and CTest reports a SKIP as "Not Run", never "Passed",
# so a SKIP can never be misread as a PASS.
# These cases drive the legacy native view through Spectr-native-shot.
if(SPECTR_LEGACY_NATIVE_VIEW)
add_test(NAME Spectr-native-shot
    COMMAND $<TARGET_FILE:Spectr-native-shot>
        --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-native-shots)
set_tests_properties(Spectr-native-shot PROPERTIES
    TIMEOUT 180
    SKIP_RETURN_CODE 77
    # Shares the lock with Spectr-native-n1-test: both mount the same
    # heavyweight native materialized editor runtime and must not race.
    RESOURCE_LOCK spectr_native_materialized_editor)

add_test(NAME Spectr-analyzer-stalled-ui
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_ANALYZER_STALLED_UI=1
        $<TARGET_FILE:Spectr-native-shot> --backend=skia
        --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-analyzer-stalled-ui)
set_tests_properties(Spectr-analyzer-stalled-ui PROPERTIES
    TIMEOUT 120
    RESOURCE_LOCK spectr_native_materialized_editor)

# Exercise the same shipping binary through its deterministic analyzer seam so
# CI proves response acceptance and rendered plot content on the production
# Skia/Dawn path. The Python receipt wrapper adds provenance and a stable CTest
# receipt; this row ensures the native semantic gate itself cannot silently
# disappear from the configured test graph.
if(Python3_Interpreter_FOUND)
    add_test(NAME Spectr-native-parity-deterministic
        COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_native_parity_ctest.py
            --binary=$<TARGET_FILE:Spectr-native-shot>
            --fixture=${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/spectr-parity-analyzer-v1.json
            --fixture-sha256=68987ed2f756a919ef7e7476f538c53a9702ab141bcfa2790341e4e2ec5c33f8
            --binary-sha256-file=${CMAKE_CURRENT_BINARY_DIR}/Spectr-native-shot.sha256
            --output=${CMAKE_CURRENT_BINARY_DIR}/spectr-native-parity-deterministic)
    set_tests_properties(Spectr-native-parity-deterministic PROPERTIES
        TIMEOUT 180
        SKIP_RETURN_CODE 77
        RESOURCE_LOCK spectr_native_materialized_editor)
endif()

# Canvas ownership is a distinct contract from the general native capture and
# from the hit-target detector.  The ownership probe is nested under
# SPECTR_HIT_PROBE, so keep both switches in this dedicated CTest invocation;
# setting only SPECTR_CANVAS_OWNERSHIP_PROBE would silently skip the probe.
# This test is selected by the M5 acceptance pattern list, making the
# owner-map/hidden-relay/native-dispatch checks a required gate rather than an
# opt-in instrument somebody has to remember to run by hand.
add_test(NAME Spectr-native-canvas-ownership
    COMMAND ${CMAKE_COMMAND} -E env
        SPECTR_HIT_PROBE=1
        SPECTR_CANVAS_OWNERSHIP_PROBE=1
        $<TARGET_FILE:Spectr-native-shot>
        --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-native-canvas-ownership
        --backend=skia)
set_tests_properties(Spectr-native-canvas-ownership PROPERTIES
    TIMEOUT 300
    # This row is required by M5 acceptance, so an unmeasured/unsupported
    # result must fail CTest instead of being normalized to "Not Run".
    RESOURCE_LOCK spectr_native_materialized_editor)
# The CPU/GPU chip through the host hit test: in Tracking a press shows the
# "Mixing only" notice and changes nothing in the processor (no renderer
# built, mode, GPU choice and latency unchanged, Settings' GPU choice inert);
# in Mixing it switches to GPU and the shared renderer delivers.
if(SPECTR_EXPERIMENTAL_SHARED_RENDERER)
    add_test(NAME Spectr-native-gpu-status
        COMMAND $<TARGET_FILE:Spectr-native-shot> --backend=skia
            --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-native-gpu-status)
    set_tests_properties(Spectr-native-gpu-status PROPERTIES
        ENVIRONMENT "SPECTR_GPU_STATUS_PROBE=1;PULP_AUDIO_DEVICE=null"
        TIMEOUT 240 SKIP_RETURN_CODE 77
        RESOURCE_LOCK "spectr_native_materialized_editor;pulp_gpu")
endif()

# The menus whose key hints follow the keyboard policy (EDIT MODE, ANALYZER,
# SHORTCUTS), captured as a plug-in -- where the plain-key shortcuts go to the
# DAW and the hints are hidden -- and as the standalone, with the EDIT MODE
# rows measured in each. Hiding the key badge once reflowed every EDIT MODE
# row into three columns in a plug-in only. Exit: 0 laid out, 1 a row is
# broken, 3 a menu never opened (never a pass).
foreach(_spectr_menu_context hosted standalone)
    if(_spectr_menu_context STREQUAL "hosted")
        set(_spectr_menu_hosted 1)
    else()
        set(_spectr_menu_hosted 0)
    endif()
    add_test(NAME Spectr-menu-shots-${_spectr_menu_context}
        COMMAND ${CMAKE_COMMAND} -E env SPECTR_MENU_SHOTS=1
            SPECTR_EDITOR_HOSTED=${_spectr_menu_hosted}
            $<TARGET_FILE:Spectr-native-shot>
            --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-menu-shots-${_spectr_menu_context}
            --backend=skia)
    set_tests_properties(Spectr-menu-shots-${_spectr_menu_context} PROPERTIES
        TIMEOUT 300
        SKIP_RETURN_CODE 77
        RESOURCE_LOCK spectr_native_materialized_editor)
endforeach()

# Resize reachability (COR-4, editor half): sweeps host sizes through the
# shipping resize path and asserts every hit-test leaf stays inside the design
# viewport. Two stages -- capture, then a snapshot detector -- so the exit codes
# stay distinguishable: 0 pass, 1 a control left the viewport, 3 the premise is
# unproven (the resize path never reached the runtime, or a capture is
# missing), 77 no GPU capture on this host. 3 and 77 must never read as a pass.
# Needs a Python interpreter for the detector; without one the gate is not
# silently dropped, it is simply not registered and the configure log says so.
find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME Spectr-resize-reachability
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_resize_reachability.sh
            $<TARGET_FILE:Spectr-native-shot>
            ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_BINARY_DIR}/spectr-resize-reachability)
    set_tests_properties(Spectr-resize-reachability PROPERTIES
        TIMEOUT 600
        SKIP_RETURN_CODE 77
        RESOURCE_LOCK spectr_native_materialized_editor)
else()
    message(STATUS
        "Spectr: no Python3 interpreter -- Spectr-resize-reachability not registered")
endif()

# The band context menu's UNMUTE must give the band back the level it carried
# at mute time. Muting stashes that level; the click path, the SHIFT+DRAG mute
# brush and the `m` group toggle all read it back, and the menu flattened to
# 0 dB instead -- so the same gesture kept or destroyed the user's level
# depending only on which surface issued it.
#
# The assertion is on the LEVEL, in dB, read off the band field the DSP
# consumes -- NOT on the muted flag, which toggled correctly throughout and
# would have passed while the bug was fully present.
#
# Exit: 0 restored, 1 the level was lost, 3 the premise is unproven (the level
# never reached the band, or the menu never opened), 77 no view carries a
# context-menu handler under the pinned SDK, so the menu cannot be opened at
# all. 3 and 77 must never read as a pass; CTest reports 77 as "Not Run".
add_test(NAME Spectr-band-menu-unmute-restores
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_BAND_MENU_UNMUTE=1
        $<TARGET_FILE:Spectr-native-shot>
        --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-band-menu-unmute
        --backend=skia)
set_tests_properties(Spectr-band-menu-unmute-restores PROPERTIES
    TIMEOUT 300
    SKIP_RETURN_CODE 77
    RESOURCE_LOCK spectr_native_materialized_editor)

# Its negative control. Unmutes through the real menu, then overwrites the
# restored level with the 0 dB the defect produced, and REQUIRES the drift
# comparison to catch it. The inversion lives inside the binary rather than in
# WILL_FAIL, because WILL_FAIL accepts any non-zero exit -- a usage error or an
# unproven premise would satisfy it while measuring nothing.
add_test(NAME Spectr-band-menu-unmute-restores-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_BAND_MENU_UNMUTE=1
        SPECTR_BAND_MENU_UNMUTE_PLANT=1
        $<TARGET_FILE:Spectr-native-shot>
        --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-band-menu-unmute-negctl
        --backend=skia)
set_tests_properties(Spectr-band-menu-unmute-restores-negative-control
    PROPERTIES
        TIMEOUT 300
        SKIP_RETURN_CODE 77
        RESOURCE_LOCK spectr_native_materialized_editor)

# THE OUTPUT READOUT'S BALLISTICS, ON THE SHIPPING NATIVE SURFACE.
#
# The number holds and falls; the overload gets a hold of its own and goes out
# by itself, and the `OVER latch` row in the FEEDBACK settings group restores
# the hold-until-cleared reading. Both contracts are asserted here, each in the
# mode that owns it, with the mode selected by activating that settings row --
# so a row the panel cannot present, or one wired to nothing, fails this test
# rather than being discovered by somebody who wanted the setting.
#
# The JS suite beside this proves the arithmetic in a vm. A vm cannot say
# whether this runtime pumps the frame callback the fall rides on, whether the
# glyphs land where the arithmetic says, or whether a HOST-OWNED press at the
# chip's painted centre reaches the control -- and this cluster has already
# shipped twice with a control that was fully visible and completely dead
# (painted under the top bar's zIndex, and hit slop reaching across its
# neighbour). So this row drives the real editor in real wall-clock time and
# reads the chip out of the view tree.
#
# It carries its own controls, because each failure mode here looks like a
# defect in the readout: a frame-callback census (a queue that is never
# drained makes a correct fall look frozen), the hit owner over the header gap
# (an open modal dims the header and the captures photograph nothing), the
# chip's presence, and a negative press in the empty gap that must leave the
# latched chip standing.
#
# Exit: 0 pass, 1 a finding, 3 the premise is unproven -- the loop never
# sampled inside the 800 ms glance interval, so whether the transient was
# readable was never measured. 3 must never read as a pass.
add_test(NAME Spectr-native-output-meter-ballistics
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_METER_SHOT=1
        $<TARGET_FILE:Spectr-native-shot>
        --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-native-output-meter
        --backend=skia)
set_tests_properties(Spectr-native-output-meter-ballistics PROPERTIES
    TIMEOUT 300
    RESOURCE_LOCK spectr_native_materialized_editor)

# Its two RED arms, one per contract. Each plants the OTHER mode -- through the
# real `OVER latch` settings row, leaving every control live -- while its arm's
# contract is asserted unchanged, and requires the gate to redden THAT arm and
# only that arm.
#
# Both halves are load-bearing. An assertion that cannot fail proves nothing
# when it is green; an assertion that reddens whichever mode the surface is in
# is not telling the modes apart, and a probe that cannot tell a mode from a
# defect reports its own staleness as a product bug the moment a default moves.
#
# The inversion lives inside the binary rather than in WILL_FAIL, which accepts
# any non-zero exit -- the exit-3 "premise unproven" path, a usage error, a
# missing asset -- and would pass while measuring nothing.
add_test(NAME Spectr-native-output-meter-ballistics-autoclear-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_METER_SHOT=1
        SPECTR_METER_SHOT_PLANT=auto
        $<TARGET_FILE:Spectr-native-shot>
        --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-native-output-meter-negctl-auto
        --backend=skia)
set_tests_properties(Spectr-native-output-meter-ballistics-autoclear-negative-control
    PROPERTIES
        TIMEOUT 300
        RESOURCE_LOCK spectr_native_materialized_editor)

add_test(NAME Spectr-native-output-meter-ballistics-latch-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_METER_SHOT=1
        SPECTR_METER_SHOT_PLANT=latch
        $<TARGET_FILE:Spectr-native-shot>
        --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-native-output-meter-negctl-latch
        --backend=skia)
set_tests_properties(Spectr-native-output-meter-ballistics-latch-negative-control
    PROPERTIES
        TIMEOUT 300
        RESOURCE_LOCK spectr_native_materialized_editor)

# PRESET OPERATIONS. Every action the preset manager offers, driven in the real
# native editor and judged by a count or an identity taken before and after.
#
# Exit codes: 0 pass, 1 a finding, 3 the premise is unproven (the manager never
# opened, no action resolved, the row counter cannot move). 3 must never read as
# a pass.
add_test(NAME Spectr-preset-operations
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_PRESET_OPS=1
        $<TARGET_FILE:Spectr-native-shot>
        --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-preset-operations
        --backend=skia)
set_tests_properties(Spectr-preset-operations PROPERTIES
    TIMEOUT 300
    SKIP_RETURN_CODE 77
    RESOURCE_LOCK spectr_native_materialized_editor)

# Its RED arm. Collapses the delete confirmation's own DELETE to the 0x0 box an
# unreachable control paints -- NATIVELY, because a JS style write is reverted
# by the next React commit and a gate that went green because its plant was
# undone is worse than no plant -- and requires the gate to notice. The
# inversion lives in the binary rather than in WILL_FAIL, which accepts any
# non-zero exit: the exit-3 "premise unproven" path would satisfy it while
# measuring nothing.
add_test(NAME Spectr-preset-operations-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_PRESET_OPS=1
        SPECTR_PRESET_OPS_PLANT=1
        $<TARGET_FILE:Spectr-native-shot>
        --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-preset-operations-negctl
        --backend=skia)
set_tests_properties(Spectr-preset-operations-negative-control PROPERTIES
    TIMEOUT 300
    SKIP_RETURN_CODE 77
    RESOURCE_LOCK spectr_native_materialized_editor)

# The band context menu must not eat the keyboard, and must dismiss the way
# every other overlay in this editor dismisses.
#
# Both behaviours are long-standing code that only became observable when the
# SDK pin reached v0.854.1 and a right-click first reached the menu's handler.
# Neither was a regression, and neither was visible to the probe that already
# aimed here: SPECTR_BAND_MENU_RELAYOUT reads the menu's row COUNT and its
# group HEADER NAMES, and both are correct while the menu is unusable.
#
# What is asserted, and what each would read if the defect were maximal:
#   - a shortcut pressed with the menu open reaches the app (the edit-mode
#     PARAMETER moves, read natively off the store rather than scraped from
#     the runtime). Defect: it stays where the control put it.
#   - that shortcut also dismisses the menu, matching the row printing the
#     same letter. Defect: the menu stays.
#   - Escape UNMOUNTS the menu. The framework's return value reads `overlay`
#     in both states -- it was dismissing the slot correctly all along -- so
#     the unmount is the assertion. Defect: slot dismissed, menu still there,
#     which is precisely what a DAW shows, because a plugin host consumes
#     Escape in the shared policy and never fans it out to script.
#   - an outside press dismisses, asked of the same shared policy the hosts
#     consult rather than a replica of it.
#   - Settings, a real typing surface, STILL blocks the same key. The guard
#     was narrowed, not removed, and without this a change that deleted it
#     outright would pass everything above.
#
# Exit: 0 all hold, 1 an invariant is violated, 3 the premise is unproven
# (the key path is dead with nothing open, or the menu would not open), 77 no
# view carries a context-menu handler under the pinned SDK. 3 and 77 must
# never read as a pass; CTest reports 77 as "Not Run".
add_test(NAME Spectr-band-menu-keyboard-and-dismissal
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_BAND_MENU_KEYS=1
        $<TARGET_FILE:Spectr-native-shot>
        --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-band-menu-keys
        --backend=skia)
set_tests_properties(Spectr-band-menu-keyboard-and-dismissal PROPERTIES
    TIMEOUT 300
    SKIP_RETURN_CODE 77
    RESOURCE_LOCK spectr_native_materialized_editor)

# Its negative control, planted in the PRODUCT rather than in the comparison.
# It strips the one attribute the shortcut guard's exemption keys on, so the
# real guard runs against the real menu and returns exactly what it returned
# before the fix; the run then REQUIRES the shortcut to be blocked. A gate
# that still saw the key land would not be wired to the thing it covers.
#
# The inversion lives inside the binary rather than in WILL_FAIL, which would
# accept a usage error or an unproven premise as if it had caught the defect.
add_test(NAME Spectr-band-menu-keyboard-and-dismissal-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_BAND_MENU_KEYS=1
        SPECTR_BAND_MENU_KEYS_PLANT=1
        $<TARGET_FILE:Spectr-native-shot>
        --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-band-menu-keys-negctl
        --backend=skia)
set_tests_properties(Spectr-band-menu-keyboard-and-dismissal-negative-control
    PROPERTIES
        TIMEOUT 300
        SKIP_RETURN_CODE 77
        RESOURCE_LOCK spectr_native_materialized_editor)

# Every row of the band context menu, driven in the SHIPPING STANDALONE
# through the platform host's own press sequence.
#
# This is the gate that is actually about the product. The offscreen one below
# is faster and sweeps band counts, but it drives a rig; this one launches
# build/Spectr.app, opens the menu with a real context press, and presses each
# row at the painted centre of that row's own label -- where the words the user
# is reading actually are.
#
# Two things in the driver are load-bearing, and getting either wrong invents a
# defect the product does not have:
#   * a press inside the active overlay is routed by
#     route_press_to_active_overlay and delivered with bubble=FALSE. A driver
#     that hit-tests directly bubbles the press into the spectrum surface the
#     menu is mounted inside, the surface claims the pointer, and every row
#     reads inert. (`View::simulate_click` does exactly that, which is how an
#     earlier revision of this lane "found" and "fixed" a defect that was not
#     there.)
#   * the click is fired by mouseUp's MouseUpHost::fire_click. A
#     default-constructed host fires nothing.
#
# Every row is judged on TWO separate assertions -- the effect it promises
# (band gains and mute flags from the processor's own field, the edit-mode
# parameter, the viewport in Hz) and whether the menu CLOSED -- because they
# fail separately. A press that closes the menu while firing a different row's
# action and a press that fires nothing and leaves the menu up are different
# bugs, and collapsing them into one pass is how this surface stayed green
# while being unusable.
#
# Repeated opens and resizes with a selection must keep every enabled row
# reachable. History and macro actions are judged from the processor's state,
# including one-step gesture undo and the largest assigned-macro menu.
#
# Runs headless and asserts the run reported opening no audio device.
find_package(Python3 QUIET COMPONENTS Interpreter)
if(APPLE AND Python3_Interpreter_FOUND)
add_test(NAME Spectr-materialized-native-services-sync
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/sync_materialized_native_services.py --check)
add_test(NAME Spectr-standalone-band-menu-rows
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/menu_scenario_check.py
        --binary ${CMAKE_CURRENT_BINARY_DIR}/Spectr.app/Contents/MacOS/Spectr
        --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-standalone-band-menu)
set_tests_properties(Spectr-standalone-band-menu-rows PROPERTIES
    TIMEOUT 900
    RESOURCE_LOCK spectr_native_materialized_editor)
add_test(NAME Spectr-standalone-band-menu-64
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/menu_scenario_check.py
        --binary ${CMAKE_CURRENT_BINARY_DIR}/Spectr.app/Contents/MacOS/Spectr
        --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-standalone-band-menu-64
        --bands64)
set_tests_properties(Spectr-standalone-band-menu-64 PROPERTIES
    TIMEOUT 900
    RESOURCE_LOCK spectr_native_materialized_editor)
# Keyboard, hover and outside-press navigation through the band menu and its
# submenus, through both the standalone and the plugin-editor key paths. Its
# negative control skips every key step and requires every key-driven
# assertion to fail; the in-DAW control (an arrow with no menu open reaches the
# host) is asserted inside the main run.
add_test(NAME Spectr-standalone-band-menu-keyboard
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/menu_scenario_check.py
        --binary ${CMAKE_CURRENT_BINARY_DIR}/Spectr.app/Contents/MacOS/Spectr
        --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-standalone-band-menu-keyboard
        --keyboard)
set_tests_properties(Spectr-standalone-band-menu-keyboard PROPERTIES
    TIMEOUT 900
    RESOURCE_LOCK spectr_native_materialized_editor)
# The Freeze LENGTH control driven through the standalone's own host routes:
# click, hover, arrows, Return, Escape, the Custom length editor's keys and
# fields, Apply / Cancel, and the checked custom row, each read back from the
# control and from the processor.
add_test(NAME Spectr-standalone-freeze-length
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/length_scenario_check.py
        --binary ${CMAKE_CURRENT_BINARY_DIR}/Spectr.app/Contents/MacOS/Spectr
        --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-standalone-freeze-length)
set_tests_properties(Spectr-standalone-freeze-length PROPERTIES
    TIMEOUT 900
    RESOURCE_LOCK spectr_native_materialized_editor)
# A two-finger trackpad scroll over Settings carries a sideways component;
# the panel must scroll vertically and never move sideways. The vertical half
# is the positive control that the wheel reached the panel at all.
add_test(NAME Spectr-standalone-settings-wheel
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/menu_scenario_check.py
        --binary ${CMAKE_CURRENT_BINARY_DIR}/Spectr.app/Contents/MacOS/Spectr
        --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-standalone-settings-wheel
        --settings-wheel)
set_tests_properties(Spectr-standalone-settings-wheel PROPERTIES
    TIMEOUT 900
    RESOURCE_LOCK spectr_native_materialized_editor)
# Each modulation look moves the painted bands the way it claims to, driven by
# injected modulation frames with the look chosen through its Settings chip.
add_test(NAME Spectr-standalone-modulation-looks
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/modulation_looks_check.py
        --app ${CMAKE_CURRENT_BINARY_DIR}/Spectr.app/Contents/MacOS/Spectr
        --out-dir ${CMAKE_CURRENT_BINARY_DIR}/spectr-modulation-looks)
set_tests_properties(Spectr-standalone-modulation-looks PROPERTIES
    TIMEOUT 900
    RESOURCE_LOCK spectr_native_materialized_editor)
# A running LFO holds still under a band being drawn (Settings > Hold while
# editing, default on) and resumes on release. The same run with the setting
# off is the control that the frames reach the editor at all.
add_test(NAME Spectr-standalone-modulation-hold-while-editing
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/modulation_hold_check.py
        --app ${CMAKE_CURRENT_BINARY_DIR}/Spectr.app/Contents/MacOS/Spectr
        --out-dir ${CMAKE_CURRENT_BINARY_DIR}/spectr-modulation-hold)
set_tests_properties(Spectr-standalone-modulation-hold-while-editing PROPERTIES
    TIMEOUT 900
    RESOURCE_LOCK spectr_native_materialized_editor)
add_test(NAME Spectr-standalone-band-menu-keyboard-negative-control
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/menu_scenario_check.py
        --binary ${CMAKE_CURRENT_BINARY_DIR}/Spectr.app/Contents/MacOS/Spectr
        --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-standalone-band-menu-keyboard-negctl
        --keyboard --plant-no-keys)
set_tests_properties(Spectr-standalone-band-menu-keyboard-negative-control
    PROPERTIES
        TIMEOUT 900
        RESOURCE_LOCK spectr_native_materialized_editor)

# Its negative control: every measured row press becomes a no-op wait and
# nothing else changes -- the menu still opens, the arrangement drags still
# run, the geometry is still read. Green only when NO press-driven assertion
# still passes. Escape and the outside press are excluded because this control
# cannot neuter them; they carry their own mounted-before/unmounted-after
# control inside the main run.
add_test(NAME Spectr-standalone-band-menu-rows-negative-control
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/menu_scenario_check.py
        --binary ${CMAKE_CURRENT_BINARY_DIR}/Spectr.app/Contents/MacOS/Spectr
        --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-standalone-band-menu-negctl
        --plant-no-press)
set_tests_properties(Spectr-standalone-band-menu-rows-negative-control
    PROPERTIES
        TIMEOUT 900
        RESOURCE_LOCK spectr_native_materialized_editor)

# The harness's own refusal guards, replayed over two RECORDED runs: the
# 2026-09-19 run whose menu never opened, and a healthy one.
#
# The plant control above proves the row assertions can fail. It cannot prove
# anything about a run where the instrument itself was dead -- and that is the
# failure that actually cost a session: a JS exception killed the editor, no
# context press ever mounted the menu, and the check reported 42 failing
# assertions that read as product defects. Nothing in the suite could tell
# that apart from 42 real ones.
#
# Needs no binary: it drives the pure guard over committed artifacts, so it is
# fast and cannot be skipped by a machine that cannot launch the app.
add_test(NAME Spectr-menu-scenario-refusal-guards
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_menu_scenario_check.py)
set_tests_properties(Spectr-menu-scenario-refusal-guards PROPERTIES TIMEOUT 120)
else()
    message(STATUS "Spectr: Spectr-standalone-band-menu-rows not registered "
                   "(needs APPLE + Python3)")
endif()

# Every row of the band context menu, driven by a press at the pixels its own
# label occupies, and judged on the STATE it claims to change.
#
# The distinction from every gate that came before it is load-bearing. All of
# them drive this menu through `rig.activate(selector)`, which resolves a row by
# CSS selector and never consults `hit_test` -- so they were green while a real
# press on a row did nothing at all. Measured on this menu, with the row's rect
# taken from the live view tree:
#
#   row->on_click()                      -> the band changed  (handler fine)
#   rig.activate("[data-spectr-band-action=…]") -> the band changed  (seam fine)
#   root.simulate_click(row centre)      -> NOTHING            (the press is not)
#
# The menu is a DOM child of the spectrum surface, whose pointer handler starts
# a band drag and takes pointer capture, so a press on a row bubbled into it and
# the click was never resolved on the button.
#
# What is asserted, per row, and what each would read if the row were inert:
#   - the band field the DSP consumes (gain_db / muted), not the menu
#   - the edit-mode HOST PARAMETER, read off the store
#   - the processor's viewport, in Hz
#   - the editor's own selection, and the group-mute shortcut reaching it
# Each press also prints WHICH view owns the point it was aimed at, so a state
# change is attributable to that row rather than to a neighbour stacked on it.
#
# Every enabled row must also be reachable at its painted centre, with and
# without a selection. Disabled history actions are intentionally inert.
#
# Exit: 0 all covered rows did what they say, 1 a row did not (or an enabled row
# is unreachable), 3 a premise could not be arranged, 77 no view carries a context-menu
# handler under the pinned SDK. 3 and 77 must never read as a pass.
add_test(NAME Spectr-band-menu-items-do-what-they-say
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_BAND_MENU_ITEMS=1
        $<TARGET_FILE:Spectr-native-shot>
        --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-band-menu-items
        --backend=skia)
set_tests_properties(Spectr-band-menu-items-do-what-they-say PROPERTIES
    TIMEOUT 900
    SKIP_RETURN_CODE 77
    RESOURCE_LOCK spectr_native_materialized_editor)

# Its negative control. Every MEASURED press is skipped and nothing else
# changes: the arrangement still runs, the menu still opens, every row is still
# resolved and its rect still printed. The run is green only when NO row
# assertion still reads PASS -- an assertion that survives its own item being
# inert cannot see the defect it claims to cover, and that is precisely how
# this menu stayed green through a press path that never worked.
#
# The inversion lives inside the binary rather than in WILL_FAIL, which would
# accept a usage error or an unproven premise as if it had caught the defect.
add_test(NAME Spectr-band-menu-items-negative-control
    COMMAND ${CMAKE_COMMAND} -E env SPECTR_BAND_MENU_ITEMS=1
        SPECTR_BAND_MENU_ITEMS_PLANT=nopress
        $<TARGET_FILE:Spectr-native-shot>
        --out=${CMAKE_CURRENT_BINARY_DIR}/spectr-band-menu-items-negctl
        --backend=skia)
set_tests_properties(Spectr-band-menu-items-negative-control PROPERTIES
    TIMEOUT 900
    SKIP_RETURN_CODE 77
    RESOURCE_LOCK spectr_native_materialized_editor)
endif()

# Status overlay (section 5): the overlay must sit where the design puts it,
# track a live drag, and then dismiss itself. The last of those is a TIME
# property and the first is a PIXEL property, so this gate drives the shipping
# standalone through a scripted band drag and reads both -- a layout receipt
# alone cannot see a box that is painted in the wrong place, and a single
# screenshot cannot see one that never goes away. The runner refuses a verdict
# unless its drag and probe drivers left liveness markers, because an overlay
# that was never raised is pixel-identical to one that dismissed correctly.
# Exit: 0 pass, 1 an invariant is violated, 3 the premise is unproven, 77 no
# GPU editor on this host. 3 and 77 must never read as a pass.
if(Python3_Interpreter_FOUND AND TARGET ${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone)
    add_test(NAME Spectr-status-overlay
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_status_overlay.sh
            $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_BINARY_DIR}/spectr-status-overlay)
    set_tests_properties(Spectr-status-overlay PROPERTIES
        TIMEOUT 300
        SKIP_RETURN_CODE 77
        RESOURCE_LOCK spectr_native_materialized_editor)
else()
    message(STATUS
        "Spectr: Spectr-status-overlay not registered (needs Python3 and the standalone)")
endif()

# Painted-frame cadence during a scripted drag. The interaction gate scores the
# duration of `frame` trace slices, so a stall that swallows whole vsyncs leaves
# no slice behind and reads as fast; this measures the wall-clock gap between
# painted frames instead. Timings drift with host load, so the gate is a RATIO
# against an idle control captured in the same invocation, never an absolute
# millisecond figure. The probe refuses a verdict unless the gesture capture
# diverges from the idle capture, because a driver that moved nothing produces a
# clean fast run that is indistinguishable from a pass.
#
# The press and release gaps are reported per run and deliberately excluded from
# the gated figure: a single expensive transition handler and a drag that cannot
# hold its frame rate are different defects, and one threshold cannot hold both.
#
# Exit: 0 pass, 1 the ratio is exceeded, 3 the premise is unproven, 77 no
# runnable editor. 3 and 77 must never read as a pass.
if(Python3_Interpreter_FOUND)
    add_test(NAME Spectr-frame-cadence-selftest
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/frame_cadence_probe.py --self-test)
    set_tests_properties(Spectr-frame-cadence-selftest PROPERTIES TIMEOUT 60)
endif()

# The dropdown detector measures whichever checkout --root names. A default
# pointing at another checkout makes a bare run report a verdict about code
# that is not under test -- and a PASS describing a foreign tree is
# indistinguishable from a PASS describing this one. This asserts the default
# is this checkout and that the marker gate rejects a foreign root.
if(Python3_Interpreter_FOUND)
    add_test(NAME Spectr-menu-dropdown-detector-root-selftest
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/menu_dropdown_affordances.py
            --self-test)
    set_tests_properties(Spectr-menu-dropdown-detector-root-selftest
        PROPERTIES TIMEOUT 60)
endif()

# The dropdown affordances themselves, driven through Pulp's popup handler:
# Escape dismisses, each ArrowDown moves exactly one row, Return closes, and an
# outside press dismisses. Stepping is circular, so the assertion is
# (i + 1) % count -- a raw delta of 1 would score a correct wrap as a skip.
if(Python3_Interpreter_FOUND AND TARGET ${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone)
    add_test(NAME Spectr-menu-dropdown-affordances
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/menu_dropdown_affordances.py
            --root ${CMAKE_CURRENT_SOURCE_DIR}
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-dropdown-affordances)
    set_tests_properties(Spectr-menu-dropdown-affordances PROPERTIES
        TIMEOUT 600
        RESOURCE_LOCK spectr_native_materialized_editor)

    # This detector spent a release reporting two FAILs against a healthy app
    # because it dispatched keys the popup handler had no state to act on. A
    # repaired measurement has to be shown catching the defect it claims to
    # watch for, so this injects a second keyboard owner -- which double-steps
    # the cursor, the user-reported symptom exactly -- and REQUIRES the arrow
    # assertion to catch it. It fails if the measurement goes green.
    add_test(NAME Spectr-menu-dropdown-affordances-negative-control
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/menu_dropdown_affordances.py
            --root ${CMAKE_CURRENT_SOURCE_DIR}
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-dropdown-affordances-negctl
            --negative-control)
    set_tests_properties(Spectr-menu-dropdown-affordances-negative-control
        PROPERTIES
            TIMEOUT 600
            RESOURCE_LOCK spectr_native_materialized_editor)

    # The Escape half needs its own control, because the double-owner above
    # cannot produce a failing Escape: Escape is idempotent, so the injected
    # owner re-applying it changes nothing and that run says nothing either
    # way. This plants the guard that actually shipped -- a document keydown
    # listener keyed on the PAINTED cursor rather than on popup ownership,
    # which consumed the key before `document.dispatchEvent` could offer it to
    # the popup owner -- and REQUIRES the Escape assertion to catch it.
    add_test(NAME Spectr-menu-dropdown-affordances-negative-control-escape
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/menu_dropdown_affordances.py
            --root ${CMAKE_CURRENT_SOURCE_DIR}
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-dropdown-affordances-negctl-escape
            --negative-control stale-ownership-sentinel)
    set_tests_properties(Spectr-menu-dropdown-affordances-negative-control-escape
        PROPERTIES
            TIMEOUT 600
            RESOURCE_LOCK spectr_native_materialized_editor)
endif()

# The rail and native key path must change the processor's render mode.
if(Python3_Interpreter_FOUND AND TARGET ${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone)
    add_test(NAME Spectr-latency-rail-effect
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/latency_rail_effect.py
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --out-dir ${CMAKE_CURRENT_BINARY_DIR}/spectr-latency-rail-effect)
    set_tests_properties(Spectr-latency-rail-effect PROPERTIES
        TIMEOUT 600 RESOURCE_LOCK spectr_native_materialized_editor)
    add_test(NAME Spectr-latency-rail-effect-disabled-write-control
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/latency_rail_effect.py
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --out-dir ${CMAKE_CURRENT_BINARY_DIR}/spectr-latency-rail-disabled
            --negative-control)
    set_tests_properties(Spectr-latency-rail-effect-disabled-write-control PROPERTIES
        TIMEOUT 600 RESOURCE_LOCK spectr_native_materialized_editor)
endif()

# A group gain drag moves every selected band's LEVEL and no band's MUTE.
#
# Reported by the user: select all, Shift-drag a few bands to mute them, drag
# the selection up, and the muted bands unmute and come back. Mute and gain are
# separate axes -- a muted band keeps the level it will return to -- so the
# offset has to land UNDERNEATH the mute.
#
# This is the one gate in the suite that could see it. A band silently unmuted
# at the level the drag moved it to draws EXACTLY the bar of a band still muted
# with its stashed level moved, so every capture, pixel diff and layout row in
# this file passes on both; only `muted[]` beside `gain_db[]` separates them.
# All four gestures are driven by real press, including the Shift-held brush
# and the Command-held marquee.
if(Python3_Interpreter_FOUND AND TARGET ${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone)
    add_test(NAME Spectr-group-drag-preserves-mute
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/group_drag_preserves_mute.py
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-group-drag-preserves-mute)
    set_tests_properties(Spectr-group-drag-preserves-mute PROPERTIES
        TIMEOUT 600
        RESOURCE_LOCK spectr_native_materialized_editor)

    # The reported defect, planted back into the shipping asset: the group
    # branch routed through the DRAW commit, which reads a finite gain over a
    # muted band as "unmute it". The inversion lives in the app rather than in
    # WILL_FAIL because WILL_FAIL accepts any non-zero exit, so an unproven
    # premise would satisfy it while measuring nothing.
    add_test(NAME Spectr-group-drag-preserves-mute-negative-control-unmute
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/group_drag_preserves_mute.py
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-group-drag-negctl-unmute
            --negative-control unmute)
    set_tests_properties(Spectr-group-drag-preserves-mute-negative-control-unmute
        PROPERTIES
            TIMEOUT 600
            RESOURCE_LOCK spectr_native_materialized_editor)

    # The OTHER wrong answer, and the reason the mute assertion alone is not
    # enough: hold the mute and discard the offset, so the muted members stay
    # silent and stay put while the rest of the selection moves. A muted band
    # draws no bar, so there is nothing on screen to be in the wrong place --
    # this is invisible to every capture-based row in the suite, and it is what
    # the draw path does with `unmuteOnDraw` off.
    add_test(NAME Spectr-group-drag-preserves-mute-negative-control-freeze
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/group_drag_preserves_mute.py
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-group-drag-negctl-freeze
            --negative-control freeze)
    set_tests_properties(Spectr-group-drag-preserves-mute-negative-control-freeze
        PROPERTIES
            TIMEOUT 600
            RESOURCE_LOCK spectr_native_materialized_editor)
endif()

# Arrow stepping in a dropdown must move exactly one row. The affordance test
# above asserts a destination (three ArrowDowns then Return land on a named
# caption), which a handler that steps two rows can also satisfy; this reads the
# highlight index after every press instead. The self-test needs no binary.
if(Python3_Interpreter_FOUND)
    add_test(NAME Spectr-menu-arrow-step-selftest
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/menu_arrow_step_exactly_one.py
            --self-test)
    set_tests_properties(Spectr-menu-arrow-step-selftest PROPERTIES TIMEOUT 60)
endif()

if(Python3_Interpreter_FOUND AND TARGET ${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone)
    add_test(NAME Spectr-menu-arrow-step
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/menu_arrow_step_exactly_one.py
            --root ${CMAKE_CURRENT_SOURCE_DIR}
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-arrowstep)
    set_tests_properties(Spectr-menu-arrow-step PROPERTIES
        TIMEOUT 300
        RESOURCE_LOCK spectr_native_materialized_editor)

    # A gate nobody has watched fail is not a gate. This injects the second
    # keyboard owner that was deliberately removed from this app and REQUIRES
    # the assertion above to catch it; it fails if the measurement goes green.
    add_test(NAME Spectr-menu-arrow-step-negative-control
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/menu_arrow_step_exactly_one.py
            --root ${CMAKE_CURRENT_SOURCE_DIR}
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-arrowstep-negctl
            --negative-control)
    set_tests_properties(Spectr-menu-arrow-step-negative-control PROPERTIES
        TIMEOUT 300
        RESOURCE_LOCK spectr_native_materialized_editor)

    # The other half of the same detector, and the one the paint readings
    # exist for: an owner that paints its keyboard cursor the instant the
    # popup opens, before the user has asked for one. While the dropdowns did
    # that, "Pulp owns this popup" and "a row is highlighted" were the same
    # reading, which is how three ownership guards in the shipping document
    # came to be keyed on the highlight. Planted so the "nothing is painted at
    # a pointer open" assertion is one somebody has watched fail.
    add_test(NAME Spectr-menu-arrow-step-negative-control-eager-cursor
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/menu_arrow_step_exactly_one.py
            --root ${CMAKE_CURRENT_SOURCE_DIR}
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --out ${CMAKE_CURRENT_BINARY_DIR}/spectr-arrowstep-negctl-eager
            --negative-control eager-cursor)
    set_tests_properties(Spectr-menu-arrow-step-negative-control-eager-cursor
        PROPERTIES
            TIMEOUT 300
            RESOURCE_LOCK spectr_native_materialized_editor)
endif()

if(Python3_Interpreter_FOUND AND TARGET ${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone)
    # Band drawing holds its cadence today (gesture p95 sits at or below the idle
    # control), so this ratio is a real floor rather than a rubber stamp.
    add_test(NAME Spectr-band-drag-cadence
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/frame_cadence_probe.py
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --mode bands --runs 2
            --max-sustained-p95-ratio 1.35
            --json ${CMAKE_CURRENT_BINARY_DIR}/spectr-cadence-bands.json)
    set_tests_properties(Spectr-band-drag-cadence PROPERTIES
        TIMEOUT 300
        SKIP_RETURN_CODE 77
        RESOURCE_LOCK spectr_native_materialized_editor)

    # Minimap dragging does NOT hold its cadence -- the sustained p95 runs at
    # roughly twice the idle control, and the cost is charged natively after the
    # processing-state message returns rather than in the script handlers. No
    # threshold is attached: the gesture's cost is load-sensitive in a way the
    # idle control is not, so the ratio was observed swinging between 1.8 and 2.9
    # on one host within ten minutes, and a gate that noisy reports the machine
    # rather than the code. This case records the figures and still fails when the
    # premise is unproven, which keeps the instrument honest until the native cost
    # is fixed and a real threshold can be set.
    add_test(NAME Spectr-minimap-drag-cadence-report
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/frame_cadence_probe.py
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --mode minimap --runs 2
            --json ${CMAKE_CURRENT_BINARY_DIR}/spectr-cadence-minimap.json)
    set_tests_properties(Spectr-minimap-drag-cadence-report PROPERTIES
        TIMEOUT 300
        SKIP_RETURN_CODE 77
        RESOURCE_LOCK spectr_native_materialized_editor)
else()
    message(STATUS
        "Spectr: frame-cadence gates not registered (needs Python3 and the standalone)")
endif()

add_executable(Spectr-editor-authority-test
    test/test_editor_authority.cpp
)
target_link_libraries(Spectr-editor-authority-test PRIVATE
    ${SPECTR_NATIVE_CORE_TARGET} Catch2::Catch2WithMain
)
spectr_configure_native_target(Spectr-editor-authority-test)
catch_discover_tests(Spectr-editor-authority-test)

# Real Chromium oracle for the imported adapter's native analyzer and input
# policy. This runs the authored bundle with a mock Pulp bridge and proves
# native analyzer data, finite hydration/reopen, mute gestures, and shortcut
# ownership through the actual React event handlers.
find_program(SPECTR_NODE_EXECUTABLE NAMES node)
find_program(SPECTR_CHROME_EXECUTABLE
    NAMES "Google Chrome" google-chrome chromium chromium-browser
    PATHS "/Applications/Google Chrome.app/Contents/MacOS")

if(SPECTR_NODE_EXECUTABLE)
    add_test(NAME Spectr-materialized-provenance
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_provenance.mjs)
    set_tests_properties(Spectr-materialized-provenance PROPERTIES TIMEOUT 60)
endif()

# Node-only, deliberately outside the Chrome-gated block below: this executes
# the shipped reattach ladder out of the materialized document directly, so it
# still runs on a host with no Chrome -- where every other oracle silently
# vanishes.
#
# What it guards: the ladder's wrappers must return what the React callback
# returned. A handler stops a press from reaching the nodes behind it by
# returning a propagation marker, and Settings depends on that -- its panel
# calls stopPropagation so a press inside never reaches the scrim, whose
# "pressed outside" handler closes it. Wrappers that dropped the value shipped
# the #1 user-reported defect: Settings closed on a tap that landed inside it,
# and toggles appeared to vanish because the panel closed instead of the toggle
# flipping.
if(SPECTR_NODE_EXECUTABLE)
    # A backtick inside one of resources/editor.html's String.raw patch
    # templates ends the template early, the adapter stops compiling and every
    # browser oracle fails as an unexplained mount timeout. This browserless
    # check names the line instead, and carries its own negative control.
    add_test(NAME Spectr-editor-html-raw-templates
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_editor_html_raw_templates.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/resources/editor.html)
    set_tests_properties(Spectr-editor-html-raw-templates PROPERTIES TIMEOUT 30)
    add_test(NAME Spectr-gpu-audio-status-ui
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_gpu_audio_status_ui.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/resources/editor.html)
    set_tests_properties(Spectr-gpu-audio-status-ui PROPERTIES TIMEOUT 30)
    add_test(NAME Spectr-gpu-audio-materialized-ui
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_gpu_audio_materialized_ui.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-gpu-audio-materialized-ui PROPERTIES TIMEOUT 30)
    add_test(NAME Spectr-tracking-gpu-source-ui
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_tracking_gpu_ui.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/resources/editor.html)
    set_tests_properties(Spectr-tracking-gpu-source-ui PROPERTIES TIMEOUT 30)
    add_test(NAME Spectr-tracking-gpu-materialized-ui
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_tracking_gpu_ui.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-tracking-gpu-materialized-ui PROPERTIES TIMEOUT 30)
    add_test(NAME Spectr-materialized-propagation
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_propagation.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-propagation PROPERTIES TIMEOUT 30)
    # The negative control. --plant-swallow reinstates the value-dropping
    # wrappers -- the exact pre-fix code -- and --expect-fail inverts the
    # verdict, so this row is green only when the suite REJECTS them. The
    # inversion lives in the script rather than in WILL_FAIL because WILL_FAIL
    # accepts any non-zero exit: a missing module, a usage error, or a broken
    # JSON read all satisfied it, and the control read green while proving
    # nothing. With --expect-fail those cases exit non-zero and fail the row.
    add_test(NAME Spectr-materialized-propagation-negative-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_propagation.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-swallow --expect-fail)
    set_tests_properties(Spectr-materialized-propagation-negative-control PROPERTIES
        TIMEOUT 30)

    # The window an LFO moves is drawn, paint only: the modulation-frame
    # parser accepts the optional drawn window, renderAll paints one pass
    # through it and restores the user's window, and nothing writes it into
    # the live view a publication reads. One plant removes the restore, which
    # is the defect that would turn an LFO sweep into a user viewport edit.
    add_test(NAME Spectr-materialized-modulated-viewport
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_modulated_viewport.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-modulated-viewport PROPERTIES TIMEOUT 30)
    add_test(NAME Spectr-materialized-modulated-viewport-control-no-restore
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_modulated_viewport.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-restore --expect-fail)
    set_tests_properties(Spectr-materialized-modulated-viewport-control-no-restore
        PROPERTIES TIMEOUT 30)

    # The Latency control: does it exist, does it mount, and does changing it
    # say the right thing on the wire. The mode was saved, recalled and
    # migrated three PRs before anything could set it, so the risk here is
    # reachability rather than correctness of the mode itself.
    add_test(NAME Spectr-materialized-latency-mode
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_latency_mode.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-latency-mode PROPERTIES TIMEOUT 30)

    # Four plants, because each is a DIFFERENT wrong implementation and one
    # plant that trips everything cannot show which check is load bearing.
    # --plant-index and --plant-post-index look redundant and are not: the
    # first breaks the chip labels and fails the label assertion before ever
    # reaching the wire check, so only the second can prove that the control
    # sends a TOKEN rather than a position. --plant-truthiness is the one that
    # matters most in practice: hydrating on truthiness instead of presence
    # makes the control reset itself on the next automation frame, which no
    # single-frame test would ever see. --expect-fail lives in the script
    # rather than in WILL_FAIL because WILL_FAIL accepts any non-zero exit, so
    # a usage error or a missing document would read green while proving
    # nothing.
    foreach(_latency_plant index post-index no-notify uneven-hint
            truthiness typed-label)
        add_test(NAME Spectr-materialized-latency-mode-control-${_latency_plant}
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_latency_mode.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant-${_latency_plant} --expect-fail)
        set_tests_properties(Spectr-materialized-latency-mode-control-${_latency_plant}
            PROPERTIES TIMEOUT 30)
    endforeach()

    # The BOTTOM-BAR half of the same control. `SpectrLatencyRail` is a
    # different component from the Settings group above -- its own reader, its
    # own formatter, its own press path -- and nothing executed any of them
    # until this suite existed. It also holds the property neither component
    # can hold alone: the two surfaces share one store, and a writer that
    # updates it without waking its listeners leaves the OTHER surface naming
    # the mode it used to be in. The rail is the surface that loses, because it
    # keeps no state of its own and re-renders only when woken.
    add_test(NAME Spectr-materialized-latency-rail
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_latency_rail.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-latency-rail PROPERTIES TIMEOUT 30)

    # Seven plants, each a different wrong implementation. --plant-top-level-ms
    # is the subtle one: the payload carries a top-level `ms` beside the
    # per-option figures, and they disagree the instant the mode is switched
    # optimistically, so a chip reading it shows the OLD latency next to the
    # NEW label -- right at rest and wrong exactly when the user pressed it.
    # --plant-settings-no-notify is the defect this suite actually found in the
    # shipping document, and --plant-toggle-no-notify is its mirror image, so
    # the two surfaces are held in BOTH directions rather than one.
    foreach(_latency_rail_plant top-level-ms typed-ms post-index no-subscribe
            toggle-no-notify settings-no-notify render-unhydrated)
        add_test(NAME Spectr-materialized-latency-rail-control-${_latency_rail_plant}
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_latency_rail.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant-${_latency_rail_plant} --expect-fail)
        set_tests_properties(Spectr-materialized-latency-rail-control-${_latency_rail_plant}
            PROPERTIES TIMEOUT 30)
    endforeach()

    # A child's AUTHORED index must be its NATIVE index, including for a
    # subtree that mounts late into a parent that kept its other children.
    # Every native createX APPENDS, so the renderer has to move a non-last
    # child into place with insertChild right after creating it. The vendored
    # runtime.js predated Pulp #8272 and dropped attach()'s computed index at
    # materialize(), so a re-opened dropdown remounted its rows AFTER the
    # siblings that stayed and every caption separated from the description it
    # labels -- the reported "dropdown gets messed up" after a preset apply or
    # a snapshot recall re-renders the overlay subtree.
    #
    # This runs the artifact's OWN attach/materialize/materializeUnder against
    # a recording bridge that appends like the native factory, and asserts the
    # resulting native order. It deliberately does NOT grep for insertChild:
    # the artifact already carried that identifier in insertBefore's
    # same-parent REORDER branch, which predates #8272 and says nothing about
    # whether the MOUNT path is wired.
    add_test(NAME Spectr-materialized-insert-index
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_insert_index.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/runtime.js)
    set_tests_properties(Spectr-materialized-insert-index PROPERTIES TIMEOUT 30)

    # Three negative controls, because each is a DIFFERENT wrong implementation
    # and a single plant that trips everything cannot show which check is load
    # bearing. --plant-drop-index is the exact defect that shipped;
    # --plant-append-only is the plausible half-fix that threads the index but
    # never emits the call, and is the reason the assertion is on resulting
    # native order rather than on call arity; --plant-queue-order restores
    # queue-order draining of a deferred parent, which only the third scenario
    # can see. --expect-fail lives in the script rather than WILL_FAIL because
    # WILL_FAIL accepts any non-zero exit, so a usage error or a missing file
    # would read green while proving nothing.
    add_test(NAME Spectr-materialized-insert-index-control-drop-index
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_insert_index.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/runtime.js
            --plant-drop-index --expect-fail)
    set_tests_properties(Spectr-materialized-insert-index-control-drop-index
        PROPERTIES TIMEOUT 30)

    add_test(NAME Spectr-materialized-insert-index-control-append-only
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_insert_index.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/runtime.js
            --plant-append-only --expect-fail)
    set_tests_properties(Spectr-materialized-insert-index-control-append-only
        PROPERTIES TIMEOUT 30)

    add_test(NAME Spectr-materialized-insert-index-control-queue-order
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_insert_index.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/runtime.js
            --plant-queue-order --expect-fail)
    set_tests_properties(Spectr-materialized-insert-index-control-queue-order
        PROPERTIES TIMEOUT 30)

    # The modulation display, MEASURED rather than asserted. This drives the
    # shipped rAF `draw` and `applyModulationFrame` out of the materialized
    # document against a known producer and requires the painted peak-to-peak
    # to match the published peak-to-peak, then mounts the real
    # SpectrModulationSettings against a mock bridge and requires it to follow
    # a native live-state frame. Both were user-visible: the rAF smoother was
    # pulling every painted sample back toward the unmodulated value on every
    # frame (a rate-independent ~29% of the true excursion lost), and the
    # settings panel read its nine LFO scalars exactly once, at mount, so a
    # host automating them animated the overlay while the panel stayed pinned.
    add_test(NAME Spectr-materialized-modulation
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_modulation.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-modulation PROPERTIES TIMEOUT 60)
    # Negative controls, one per contract. Each reinstates the exact pre-fix
    # line and inverts the verdict, so the row is green only when the suite
    # REJECTS it. As above the inversion lives in the script, not in WILL_FAIL,
    # because WILL_FAIL accepts any non-zero exit -- including the ones that
    # mean the control never ran.
    add_test(NAME Spectr-materialized-modulation-smoothing-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_modulation.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-smoothing --expect-fail)
    set_tests_properties(Spectr-materialized-modulation-smoothing-control PROPERTIES
        TIMEOUT 60)
    add_test(NAME Spectr-materialized-modulation-oneshot-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_modulation.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-oneshot --expect-fail)
    set_tests_properties(Spectr-materialized-modulation-oneshot-control PROPERTIES
        TIMEOUT 60)

    # The morph slider's precondition, made legible. Morph interpolates the
    # band field between snapshot A and snapshot B, so with either slot empty
    # it has no endpoints. That was always ENFORCED -- `disabled` forwards to
    # View::setEnabled(false), the pointer handlers return early, and
    # bank.setMorph re-checks its own mirror -- but never EXPLAINED: the
    # control had no visible name and its disabled state was carried by
    # opacity alone, so a user who had not captured both slots saw a dim
    # unlabelled track that ignored them ("i can't figure out how to see the
    # morph slider actually morph"). This suite executes the shipped
    # MorphSlider and requires a caption naming the MISSING slot while one is
    # empty, readable rather than sharing the control's dim, and -- the scope
    # control -- that the gate still refuses a pointer commit when disabled
    # and still accepts one when enabled, including after a slot is cleared on
    # a live component.
    #
    # WHERE that caption goes is the second half, and the first attempt got it
    # wrong: it was painted across the inside of the 90x16 groove, so a
    # half-configured control read as `A ---- SET B ---- B` -- guidance that
    # reads as a rendering fault ("it seems like a bug the way it's displayed
    # I like the intent"). The Pulp Design System settles it: a disabled
    # control is OPACITY ONLY with no instructional text on it, and guidance
    # goes in a mono/10px/faint caption beside it. So the caption is now a
    # sibling BELOW the row, and the suite requires that it is not a
    # descendant of the track.
    #
    # It stays absolutely positioned, on both axes and for two different
    # reasons. Horizontally the transport row has no spare width, and an
    # earlier attempt that added flex siblings crushed that track to 39.5px.
    # Vertically an in-flow caption would grow the control's box from 20 to
    # ~35px, and the bar centres its items -- so the track would ride 7.5px
    # off the centreline its 26px button neighbours sit on, then JUMP BACK
    # DOWN the moment the second slot was captured and the caption unmounted.
    add_test(NAME Spectr-materialized-morph-affordance
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_morph_affordance.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-morph-affordance PROPERTIES TIMEOUT 60)
    # Negative controls, one per half of the fix. Each reinstates the exact
    # pre-fix text and inverts the verdict, so the row is green only when the
    # suite REJECTS it. As above the inversion lives in the script, not in
    # WILL_FAIL, because WILL_FAIL accepts any non-zero exit -- including the
    # ones that mean the control never ran.
    add_test(NAME Spectr-materialized-morph-affordance-dim-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_morph_affordance.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-wrapper-dim --expect-fail)
    set_tests_properties(Spectr-materialized-morph-affordance-dim-control PROPERTIES
        TIMEOUT 60)
    add_test(NAME Spectr-materialized-morph-affordance-hint-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_morph_affordance.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-nohint --expect-fail)
    set_tests_properties(Spectr-materialized-morph-affordance-hint-control PROPERTIES
        TIMEOUT 60)
    # The reported defect itself, verbatim: the sentence back inside the
    # groove. A suite that cannot reject this does not cover the bug.
    add_test(NAME Spectr-materialized-morph-affordance-groove-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_morph_affordance.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-hint-in-track --expect-fail)
    set_tests_properties(Spectr-materialized-morph-affordance-groove-control PROPERTIES
        TIMEOUT 60)
    # ...and the same move with TODAY'S wording and treatment untouched, so
    # the row above cannot be passing on the strength of a changed string:
    # this one isolates the PLACEMENT rule.
    add_test(NAME Spectr-materialized-morph-affordance-placement-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_morph_affordance.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-caption-into-groove --expect-fail)
    set_tests_properties(Spectr-materialized-morph-affordance-placement-control PROPERTIES
        TIMEOUT 60)
    # The MODULATION group must read as two LFOs plus a shared destination
    # block, not as one flat run of ten sibling rows. `Target` used to be gated
    # on LFO 1, which put it inside LFO 1's disclosure -- but
    # resolve_modulation_target_mask reads it for BOTH LFOs (src/spectr.cpp
    # copies the whole settings struct into the second pass), so that gate
    # stated something the audio path does not do, and it is why `Target` and
    # `Targets` read as one duplicated control.
    #
    # The suite RUNS the shipped component rather than grepping it: a static
    # check cannot see a row emitted in the wrong order by a conditional, and
    # `new Function` proves syntax without proving scope.
    add_test(NAME Spectr-materialized-modulation-grouping
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_modulation_grouping.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-modulation-grouping PROPERTIES TIMEOUT 60)
    add_test(NAME Spectr-context-modulation-behavior
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_context_modulation_behavior.mjs)
    set_tests_properties(Spectr-context-modulation-behavior PROPERTIES TIMEOUT 60)
    # Settings' UPDATES group (Check for Updates) renders in the standalone
    # app and nowhere else: it asks the native update service through the
    # editor bridge, and a plug-in, an SDK without the bridge, or a build
    # without Sparkle answers "not available". Two planted controls must fail.
    add_test(NAME Spectr-materialized-check-for-updates
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_check_for_updates.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    foreach(_spectr_updates_plant always-show dead-button)
        add_test(NAME Spectr-materialized-check-for-updates-${_spectr_updates_plant}-control
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_check_for_updates.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant-${_spectr_updates_plant} --expect-fail)
        set_tests_properties(Spectr-materialized-check-for-updates-${_spectr_updates_plant}-control
            PROPERTIES TIMEOUT 60)
    endforeach()
    set_tests_properties(Spectr-materialized-check-for-updates PROPERTIES TIMEOUT 60)

    # A header control's context menu names its own LFO target, toggles only
    # that target's lane, and opens the full Modulation submenu marked on it.
    # Executed out of the shipped document; each plant must be rejected by an
    # assertion (--expect-fail inverts the verdict inside the script).
    add_test(NAME Spectr-materialized-control-menu-targets
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_control_menu_targets.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-control-menu-targets PROPERTIES TIMEOUT 60)
    foreach(plant wrong-target no-accent every-accent loose-hold lfo2-shape head-copy)
        add_test(NAME Spectr-materialized-control-menu-targets-${plant}-control
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_control_menu_targets.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant-${plant} --expect-fail)
        set_tests_properties(Spectr-materialized-control-menu-targets-${plant}-control
            PROPERTIES TIMEOUT 60)
    endforeach()

    # The band menu's own Escape and outside-press dismissal, its
    # one-submenu-at-a-time rule, and the absence of the EDIT MODE rows --
    # executed, not grepped. The defect these guard is a listener on the wrong
    # OBJECT: `document` receives keydown but never receives a pointer press,
    # because a press bubbles the element `_parentElement` chain and that
    # chain ends at `document.body`. A text search for the listener is
    # satisfied by both, and the wrong one is what shipped.
    add_test(NAME Spectr-materialized-band-menu-dismissal
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_band_menu_dismissal.mjs)
    set_tests_properties(Spectr-materialized-band-menu-dismissal PROPERTIES TIMEOUT 60)
    # One control per rule. Each reinstates a real defect and inverts the
    # verdict inside the script, so the row is green only when an ASSERTION
    # rejected the plant -- not WILL_FAIL, which accepts the exits that mean
    # the control never reached the rule it was meant to break.
    foreach(plant
            document-outside
            menu-only-containment
            stacking-submenus
            escape-closes-all
            no-escape
            unanswerable-dismisses
            pointer-isolation
            lifted-pointer-isolation
            pointerdown-isolation
            pointerup-isolation
            click-isolation)
        add_test(NAME Spectr-materialized-band-menu-dismissal-${plant}-control
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_band_menu_dismissal.mjs
                --plant-${plant} --expect-fail)
        set_tests_properties(Spectr-materialized-band-menu-dismissal-${plant}-control
            PROPERTIES TIMEOUT 60)
    endforeach()

    # The static band-menu contract. This file existed and was never
    # registered, so it had never run and had been red for its whole recorded
    # history while the menu it described shipped unchallenged.
    add_test(NAME Spectr-materialized-context-menu-contract
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_context_menu.mjs)
    set_tests_properties(Spectr-materialized-context-menu-contract PROPERTIES TIMEOUT 60)
    add_test(NAME Spectr-materialized-context-menu-contract-edit-mode-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_context_menu.mjs
            --plant-edit-mode --expect-fail)
    set_tests_properties(Spectr-materialized-context-menu-contract-edit-mode-control
        PROPERTIES TIMEOUT 60)
    # Negative controls, one per gate. Each reinstates a real defect and inverts
    # the verdict inside the script, so the row is green only when the suite
    # REJECTS it. The inversion is deliberately not WILL_FAIL: WILL_FAIL accepts
    # any non-zero exit, including the ones that mean the control never ran.
    add_test(NAME Spectr-materialized-modulation-grouping-order-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_modulation_grouping.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-order --expect-fail)
    set_tests_properties(Spectr-materialized-modulation-grouping-order-control PROPERTIES
        TIMEOUT 60)
    # Parses clean and `node --check` exits 0 on it; only running the component
    # surfaces it. That is the whole reason the SCOPE gate exists.
    add_test(NAME Spectr-materialized-modulation-grouping-scope-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_modulation_grouping.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-scope --expect-fail)
    set_tests_properties(Spectr-materialized-modulation-grouping-scope-control PROPERTIES
        TIMEOUT 60)
    # THE regression control. A conditional mount is invisible in a browser --
    # the row still appears in the right place -- but the native bridge has no
    # insert-at-index and no move (probed: globalThis.insertChild and
    # globalThis.moveWidget are undefined), so a row that mounts late is
    # APPENDED and the group re-scrambles as the user flips toggles. That is
    # the defect the user reported.
    add_test(NAME Spectr-materialized-modulation-grouping-remount-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_modulation_grouping.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-remount --expect-fail)
    set_tests_properties(Spectr-materialized-modulation-grouping-remount-control PROPERTIES
        TIMEOUT 60)
    add_test(NAME Spectr-materialized-modulation-grouping-homograph-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_modulation_grouping.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-homograph --expect-fail)
    set_tests_properties(Spectr-materialized-modulation-grouping-homograph-control PROPERTIES
        TIMEOUT 60)
endif()

# The zoom readout must be a leaf that subscribes to the viewport, never a
# value the app root polls into root state. The app root used to hold a 150ms
# setInterval that read the live viewport off the bank handle; a memo guard
# kept it out of unchanged frames, which hid it, but zoom is exactly what moves
# while the minimap is being dragged -- so the one interaction that has to stay
# cheap committed the whole imported document every 150ms.
#
# Static checks alone cannot see a declaration that landed in the wrong
# function body (that parses clean), so the suite also evaluates the readout's
# own script block in a vm with a hook runtime and drives it: it must
# subscribe, repaint on a zoom change, commit NOTHING across 200 pan samples
# (a pan preserves the span, so the printed value cannot move), and release
# its subscription on unmount.
if(SPECTR_NODE_EXECUTABLE)
    add_test(NAME Spectr-materialized-zoom-readout
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_zoom_readout.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-zoom-readout PROPERTIES TIMEOUT 30)
    # The negative control. --plant-poller restores the pre-fix shape -- the
    # root interval comes back and the readout reverts to a value handed down
    # from root state -- and --expect-fail inverts the verdict, so this row is
    # green only when the suite REJECTS that document. The plant asserts each
    # of its three needles matched exactly once, so a drifted needle fails the
    # control instead of quietly re-testing the current document. The
    # inversion lives in the script rather than in WILL_FAIL for the same
    # reason as the row above: WILL_FAIL accepts any non-zero exit.
    add_test(NAME Spectr-materialized-zoom-readout-negative-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_zoom_readout.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-poller --expect-fail)
    set_tests_properties(Spectr-materialized-zoom-readout-negative-control PROPERTIES
        TIMEOUT 30)
    # The second control, and the one that matters most. --plant-live-commit
    # keeps the subscription but drops the live guard, which is the measured
    # REGRESSION: coalescing live samples to one commit per frame is still a
    # commit per frame, and it took minimap frame gaps >= 25ms from 16 to 29.
    # Separate from the row above because the two fail different assertions,
    # and a single plant that trips everything cannot show which check is
    # load bearing.
    add_test(NAME Spectr-materialized-zoom-readout-live-commit-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_zoom_readout.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-live-commit --expect-fail)
    set_tests_properties(Spectr-materialized-zoom-readout-live-commit-control PROPERTIES
        TIMEOUT 30)
endif()

# The band readout never prints an index from one band layout against another
# layout's divisor.
#
# A user screenshot read "155.5kHz  24.0 dB  BAND 42/32" on a bank hovered as
# one of 64. Both halves are one mismatch: index 41 was measured under a
# 64-band layout while `N` -- the divisor in the label AND in bandCenterFreq --
# had already become 32, and bandCenterFreq carried no clamp, so the wrong
# divisor extrapolated 155473 Hz out of a 20Hz-20kHz view (band 42 of 64 is
# 1763 Hz). `N` is `settings.bandCount`, and band count is host parameter 3003,
# so automation / a preset recall / a live-state resync rewrites it with NO
# pointer event while `hover` keeps the index it last measured.
#
# The suite reads NUMBERS, never the presence of a label -- the defect produced
# a perfectly well-formed label, so any presence check passes on it. It lifts
# the shipping source of the gate, the label builder and bandCenterFreq out of
# the document and executes them in a vm against the exact screenshot stimulus.
if(SPECTR_NODE_EXECUTABLE)
    add_test(NAME Spectr-materialized-band-readout
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_band_readout.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-band-readout PROPERTIES TIMEOUT 30)
    # The control that matters: --plant-no-guard restores the pre-fix document
    # exactly, and it reproduces the reported string character for character
    # ("155473Hz   24.0 dB   BAND 42/32"). If this row ever goes green the
    # suite above cannot see the defect it was written for.
    add_test(NAME Spectr-materialized-band-readout-stale-layout-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_band_readout.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-guard --expect-fail)
    set_tests_properties(Spectr-materialized-band-readout-stale-layout-control
        PROPERTIES TIMEOUT 30)
    # The clamp on its own. The layout gate above already refuses a stale
    # reading, so without this row the clamp could be deleted tomorrow with
    # every test still green -- and an unclamped extrapolation resurfaces
    # wherever a new caller forgets.
    add_test(NAME Spectr-materialized-band-readout-unclamped-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_band_readout.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-clamp --expect-fail)
    set_tests_properties(Spectr-materialized-band-readout-unclamped-control
        PROPERTIES TIMEOUT 30)
    # The regression in the other direction, and a mistake actually made while
    # writing the fix: stamp the ref copy and hand the bare object to setHover,
    # and the gate refuses every reading forever -- the readout does not go
    # wrong, it disappears. Nothing that only checks "no bad reading" can see
    # that, which is why it is its own row.
    add_test(NAME Spectr-materialized-band-readout-unstamped-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_band_readout.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-unstamped-state --expect-fail)
    set_tests_properties(Spectr-materialized-band-readout-unstamped-control
        PROPERTIES TIMEOUT 30)
endif()

# Commits re-apply captured metadata only where they changed something.
#
# In the vendored runtime every host commit marked the whole materialized tree
# dirty and re-applied captured layout, text and paint bindings across the
# entire document -- measured at 22-127 ms per commit in the shipping editor.
# The runtime now scopes the re-apply to the subtree a commit touched, skips
# paint-only and handler-only commits, and retains registry misses per
# mutation epoch. The suite drives the patched host config and applier in a vm;
# the two controls revert a key half each and must be rejected.
if(SPECTR_NODE_EXECUTABLE)
    add_test(NAME Spectr-materialized-runtime-commit-scope
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_runtime_commit_scope.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/runtime.js)
    set_tests_properties(Spectr-materialized-runtime-commit-scope PROPERTIES TIMEOUT 30)
    add_test(NAME Spectr-materialized-runtime-commit-scope-paint-gate-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_runtime_commit_scope.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/runtime.js
            --plant-no-paint-gate --expect-fail)
    set_tests_properties(Spectr-materialized-runtime-commit-scope-paint-gate-control
        PROPERTIES TIMEOUT 30)
    add_test(NAME Spectr-materialized-runtime-commit-scope-unscoped-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_runtime_commit_scope.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/runtime.js
            --plant-unscoped-hook --expect-fail)
    set_tests_properties(Spectr-materialized-runtime-commit-scope-unscoped-control
        PROPERTIES TIMEOUT 30)
endif()

# Two per-frame paint helpers do their work once and answer exactly as before:
# the analyzer sample reads the trace position straight off the caller's log
# frequency (no 10^x / log10 round trip per sample, trace bounds taken once per
# frame), and specColor formats hue/saturation/lightness once per band and
# theme. The suite checks identical answers against the previous code kept
# verbatim as the oracle, and counts the per-call work.
if(SPECTR_NODE_EXECUTABLE)
    add_test(NAME Spectr-materialized-paint-micro
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_paint_micro.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/spectr-native-services.js)
    set_tests_properties(Spectr-materialized-paint-micro PROPERTIES TIMEOUT 30)
endif()

# The output level readout, and the Output trim beside it.
#
# `kOutputTrim` is applied post-render and proved exact by a unit test, and
# `bridge_.process()` has always been fed the POST-TRIM buffer -- yet neither
# "Output" nor "Mix" appeared anywhere in the shipping editor document or its
# help text, and `Spectr::read_meter()`'s only caller was a test. So the level
# handed to the host was computed and discarded, and the trim was unreachable
# from the plug-in.
#
# The readout is labelled OVER rather than CLIP: Spectr is float end to end and
# clips nothing internally, so what it reports is that the signal LEAVING the
# plug-in passed full scale. It shows the dBFS number rather than a lamp,
# because how far over is the actionable part.
#
# TWO FACTS, TWO BALLISTICS. They were once one welded value held forever, and
# that is a defect in each direction. A level that only ever rises cannot show
# that the signal is alive, so a held reading and a frozen plug-in look
# identical -- somebody watching OVER +5.8 with their Output trim pulled to
# -11.5 asked which it was. An overload that decayed would hide the event it
# exists to catch. So the NUMBER holds 2 s and then falls at 12 dB/s (the IEC
# 60268-10 Type I peak-programme-meter return rate), and the OVER state
# latches until a person clicks it. Between them: a number that moves proves
# the readout is live, and a word that stays proves something happened.
if(SPECTR_NODE_EXECUTABLE)
    # THE BAND CONTEXT MENU FITS ITS VIEWPORT. It is a `position: fixed` panel
    # that carried no cap and positioned itself from a hardcoded height
    # estimate wrong by +25/-15/-27px against the three shapes it ships --
    # wrong in the direction that made the clamp believe a panel fit when it
    # did not, so its trailing rows were laid out, hit-tested and painted
    # outside it, over the app behind.
    #
    # Its two negative controls run INSIDE the same invocation rather than as
    # separate rows: each reverses one half of the fix in the extracted source
    # and the run is green only when the matching FIT assertion goes red, and
    # a plant that fails to apply throws. That way a control cannot be
    # silently dropped by failing to register, which is the failure mode the
    # separate-row convention elsewhere in this file guards against.
    #
    # Needs no binary and no Chrome -- the component is evaluated in a vm with
    # a hook runtime -- so it holds on a host with no free build capacity.
    add_test(NAME Spectr-materialized-band-menu-fit
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_band_menu_fit.mjs)
    set_tests_properties(Spectr-materialized-band-menu-fit PROPERTIES TIMEOUT 30)
    add_test(NAME Spectr-materialized-output-meter
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_output_meter.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-output-meter PROPERTIES TIMEOUT 30)
    # THE NUMBER MUST FALL. This plant welds the two halves back together as
    # they shipped: the reading holds forever. Nothing that samples a single
    # frame can see it -- the defect only exists across elapsed time with no
    # publication under it, which is precisely the case the native side
    # produces once a reading stops changing.
    add_test(NAME Spectr-materialized-output-meter-no-decay-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_output_meter.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-decay --expect-fail)
    set_tests_properties(Spectr-materialized-output-meter-no-decay-control
        PROPERTIES TIMEOUT 30)
    # ...AND IT MUST LAND ON THE SIGNAL, not a frame above it. This plant
    # restores the version measured on the shipping standalone, whose pump
    # read the clock once for its commit and again for its stop decision: the
    # fall halted 0.1-0.4 dB high and stayed there, reporting a level that was
    # not there. The runtime section cannot see it -- its clock does not
    # advance between two calls inside one frame -- so the assertion behind
    # this row is a static one, which is exactly why it needs a control.
    add_test(NAME Spectr-materialized-output-meter-two-clock-reads-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_output_meter.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-two-clock-reads --expect-fail)
    set_tests_properties(Spectr-materialized-output-meter-two-clock-reads-control
        PROPERTIES TIMEOUT 30)
    # ...AND THE OVERLOAD MUST NOT. The mirror plant, welding them the other
    # way: OVER becomes a function of the printed level and is gone once the
    # number has come back down. A separate row from the two latch plants
    # below because it fails on TIME rather than on a frame, and because a
    # readout where both halves decay looks perfectly healthy in any capture.
    add_test(NAME Spectr-materialized-output-meter-decaying-latch-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_output_meter.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-decaying-latch --expect-fail)
    set_tests_properties(Spectr-materialized-output-meter-decaying-latch-control
        PROPERTIES TIMEOUT 30)
    # The hold WINDOW, which is the half of the ballistic a fall alone does
    # not give you: with a 0 ms hold the number is correct on every frame and
    # a transient is still unreadable, because it was never held long enough
    # for a glance to land on it.
    add_test(NAME Spectr-materialized-output-meter-hold-window-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_output_meter.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-hold-window --expect-fail)
    set_tests_properties(Spectr-materialized-output-meter-hold-window-control
        PROPERTIES TIMEOUT 30)
    # An OVER that clears itself on the next quiet frame. Separate row because
    # it fails a different assertion than the hold: the hold can be correct
    # while a transient overload is gone before anyone sees it.
    add_test(NAME Spectr-materialized-output-meter-latch-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_output_meter.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-latch --expect-fail)
    set_tests_properties(Spectr-materialized-output-meter-latch-control
        PROPERTIES TIMEOUT 30)
    # The wording. CLIP is a claim about Spectr that is false, and a label is
    # exactly the kind of thing a later edit "tidies" without knowing why.
    add_test(NAME Spectr-materialized-output-meter-clip-label-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_output_meter.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-clip-label --expect-fail)
    set_tests_properties(Spectr-materialized-output-meter-clip-label-control
        PROPERTIES TIMEOUT 30)
    # The readout's own type. It shipped declaring no font at all, so it
    # inherited the document body default while the PEAK button 14pt away
    # declared var(--mono)/10/rgba(255,255,255,0.72): rastered through the
    # shipping native editor its ink measured 11.0pt against 7.5pt for every
    # other readout in the header, and `+12.0` painted a 37pt run inside its
    # own 34pt box. This plant restores exactly that document, so the row is
    # green only when the suite rejects the state that merged.
    add_test(NAME Spectr-materialized-output-meter-readout-type-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_output_meter.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-untyped-readout --expect-fail)
    set_tests_properties(Spectr-materialized-output-meter-readout-type-control
        PROPERTIES TIMEOUT 30)
    # The trim's on-screen label. It shipped carrying only aria-label and
    # title -- neither of which a DAW ever draws -- so a user met an
    # unlabelled slider beside a meter and had to guess what it moved, in a
    # header where every other control is labelled. This plant removes the
    # visible label again, so the row is green only when the suite rejects
    # the state that shipped.
    add_test(NAME Spectr-materialized-output-meter-trim-label-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_output_meter.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-unlabelled-trim --expect-fail)
    set_tests_properties(Spectr-materialized-output-meter-trim-label-control
        PROPERTIES TIMEOUT 30)
    # The trim's resolution. The runtime maps a press across the FULL declared
    # track width under a fixed ~20pt thumb, so 58pt resolved 0.83 dB per
    # point -- a 0.5 dB step roughly every device pixel at 2x, measured
    # through the shipping standalone as 20.5 dB from a 25pt drag. A separate
    # row from the label because a labelled control that still cannot be
    # aimed is only half fixed.
    add_test(NAME Spectr-materialized-output-meter-trim-track-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_output_meter.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-short-track --expect-fail)
    set_tests_properties(Spectr-materialized-output-meter-trim-track-control
        PROPERTIES TIMEOUT 30)
    # The number moves without a render. The native side publishes every
    # 0.1 dB change, ~25 times a second with audio playing, and every React
    # commit re-applies this captured document; measured with Perfetto, those
    # commits were the meter's whole cost and the >100 ms stalls were runs of
    # them. Three rows because three separate things make it cheap: no commit
    # per reading, no faster than 10 Hz, and a label box its digits cannot
    # resize.
    foreach(_spectr_meter_plant meter-commits unthrottled-readout elastic-readout)
        add_test(NAME Spectr-materialized-output-meter-${_spectr_meter_plant}-control
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_output_meter.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant-${_spectr_meter_plant} --expect-fail)
        set_tests_properties(
            Spectr-materialized-output-meter-${_spectr_meter_plant}-control
            PROPERTIES TIMEOUT 30)
    endforeach()

    # THE OVERLOAD CHIP GOES OUT BY ITSELF, and latching it is a setting.
    #
    # The suite above pins the LATCHED half, which is why it now drives the
    # leaf with `latchOver: true`. This one owns the default, the mode split
    # and the settings wiring that carries one to the other. Each control
    # below is a distinct mechanism: they are separate rows because a single
    # row would go green on whichever half still worked.
    add_test(NAME Spectr-materialized-over-auto-clear
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_over_auto_clear.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-over-auto-clear
        PROPERTIES TIMEOUT 30)
    # The shipped behaviour: the report never expires, so one transient
    # leaves the chip red for the session. This is the defect.
    add_test(NAME Spectr-materialized-over-auto-clear-always-latch-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_over_auto_clear.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-always-latch --expect-fail)
    set_tests_properties(Spectr-materialized-over-auto-clear-always-latch-control
        PROPERTIES TIMEOUT 30)
    # The mirror: an expiry that ignores the setting, so the opt-in latch
    # quietly behaves like the default and is not a setting at all.
    add_test(NAME Spectr-materialized-over-auto-clear-never-latch-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_over_auto_clear.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-never-latch --expect-fail)
    set_tests_properties(Spectr-materialized-over-auto-clear-never-latch-control
        PROPERTIES TIMEOUT 30)
    # The DECLARED default, flipped. A separate row from the wiring below
    # because either one alone decides which mode the editor opens in.
    add_test(NAME Spectr-materialized-over-auto-clear-default-latch-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_over_auto_clear.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-default-latch --expect-fail)
    set_tests_properties(Spectr-materialized-over-auto-clear-default-latch-control
        PROPERTIES TIMEOUT 30)
    # ...and the wiring that READS it, as `!== false`. The declared
    # default still says false, so the row above cannot see this: a
    # settings blob stored before the key existed would latch.
    add_test(NAME Spectr-materialized-over-auto-clear-wiring-default-latch-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_over_auto_clear.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-wiring-default-latch --expect-fail)
    set_tests_properties(Spectr-materialized-over-auto-clear-wiring-default-latch-control
        PROPERTIES TIMEOUT 30)
    # The manual clear, dropped. Auto-clear shortens the wait; it must
    # not take away the way a person ends the report early. Visible only
    # to a frame published AFTER the click, because `resetHold` commits
    # `over: false` directly and the stale hold re-asserts itself later.
    add_test(NAME Spectr-materialized-over-auto-clear-click-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_over_auto_clear.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-click-clear --expect-fail)
    set_tests_properties(Spectr-materialized-over-auto-clear-click-control
        PROPERTIES TIMEOUT 30)
    # A window of zero -- the chip is technically red only while over,
    # and for one ~16ms frame, which reports nothing to anybody. This is
    # the row that makes 'clears itself' mean something a person can see.
    add_test(NAME Spectr-materialized-over-auto-clear-blink-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_over_auto_clear.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-blink --expect-fail)
    set_tests_properties(Spectr-materialized-over-auto-clear-blink-control
        PROPERTIES TIMEOUT 30)
    # The lamp expires and the worst overshoot stays behind, so the
    # tooltip and `data-spectr-output-over-peak` keep asserting an
    # overload the chip says is not happening.
    add_test(NAME Spectr-materialized-over-auto-clear-stale-overpeak-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_over_auto_clear.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-stale-overpeak --expect-fail)
    set_tests_properties(Spectr-materialized-over-auto-clear-stale-overpeak-control
        PROPERTIES TIMEOUT 30)
    # Only the FIRST over of a run stamps the window, so a sustained
    # overload goes dark while it is still going on. A different failure
    # from the blink above: the window is right and is never renewed.
    add_test(NAME Spectr-materialized-over-auto-clear-refresh-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_over_auto_clear.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-refresh --expect-fail)
    set_tests_properties(Spectr-materialized-over-auto-clear-refresh-control
        PROPERTIES TIMEOUT 30)
    # The settings row bound to another key: the switch moves, the meter
    # never hears about it, and every screenshot looks correct.
    add_test(NAME Spectr-materialized-over-auto-clear-setting-route-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_over_auto_clear.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-misrouted-setting --expect-fail)
    set_tests_properties(Spectr-materialized-over-auto-clear-setting-route-control
        PROPERTIES TIMEOUT 30)
    # The switch's own marker, stripped. Without it nothing driving the
    # shipping app can find the control or read which mode it is in, and
    # every assertion about its state would be reading nothing.
    add_test(NAME Spectr-materialized-over-auto-clear-switch-marker-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_over_auto_clear.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-dead-switch --expect-fail)
    set_tests_properties(Spectr-materialized-over-auto-clear-switch-marker-control
        PROPERTIES TIMEOUT 30)
    # A switch that renders correctly and calls nothing. Indistinguishable
    # from a working one in any screenshot, and it is why the row is driven
    # rather than merely matched in the source.
    add_test(NAME Spectr-materialized-over-auto-clear-switch-inert-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_over_auto_clear.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-inert-switch --expect-fail)
    set_tests_properties(Spectr-materialized-over-auto-clear-switch-inert-control
        PROPERTIES TIMEOUT 30)
endif()

# Morph moves the viewport, not just the bands.
#
# A snapshot has always captured the window it was taken under; morph ignored
# it, so the bands blended continuously while the window they are drawn in --
# and masked with -- snapped at t=0.5. Three properties each read green if you
# check the wrong thing, so each gets its own control:
#
#   The interpolation runs in LOG space. A test that pins only t=0 and t=1
#   passes unchanged against a snap, because a snap already gives the right
#   answer at both ends. Only the midpoint discriminates, and it must reject
#   BOTH a snap and a linear-Hz lerp, which is the plausible wrong version.
#
#   Morph is dragged AND is an LFO/automation destination, so it is exactly
#   the value that moves every sample. It must publish the viewport with
#   `live = deferReact` so the canvas keeps moving every rAF while React
#   commits nothing until the gesture settles -- the same contract the zoom
#   readout rows above exist to protect.
#
#   The switch is a PLAYBACK switch: capture always records the window.
#
# Static text can see none of that, so the suite extracts the real helper and
# runs it in a vm.
if(SPECTR_NODE_EXECUTABLE)
    add_test(NAME Spectr-materialized-morph-viewport
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_morph_viewport.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-morph-viewport PROPERTIES TIMEOUT 30)
    # Four controls, one per wrong implementation, because each fails a
    # DIFFERENT assertion and a single plant that trips everything cannot show
    # which check is load bearing. The inversion lives in the script rather
    # than in WILL_FAIL, which accepts any non-zero exit -- including a usage
    # error that proves nothing. Each plant asserts its needle matched exactly
    # once, so a drifted needle fails the control instead of quietly
    # re-testing the current document.
    add_test(NAME Spectr-materialized-morph-viewport-snap-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_morph_viewport.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-snap --expect-fail)
    set_tests_properties(Spectr-materialized-morph-viewport-snap-control PROPERTIES
        TIMEOUT 30)
    add_test(NAME Spectr-materialized-morph-viewport-linear-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_morph_viewport.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-linear --expect-fail)
    set_tests_properties(Spectr-materialized-morph-viewport-linear-control PROPERTIES
        TIMEOUT 30)
    add_test(NAME Spectr-materialized-morph-viewport-live-commit-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_morph_viewport.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-live-commit --expect-fail)
    set_tests_properties(Spectr-materialized-morph-viewport-live-commit-control PROPERTIES
        TIMEOUT 30)
    add_test(NAME Spectr-materialized-morph-viewport-switch-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_morph_viewport.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-ignore-switch --expect-fail)
    set_tests_properties(Spectr-materialized-morph-viewport-switch-control PROPERTIES
        TIMEOUT 30)
endif()

# Two defects reported from the shipped AU, at the seam where native
# publications write the editor's JS refs directly. Neither is visible from a
# screenshot or from the standalone.
#
# CLEAR published its status pill and left every band standing. The band field
# reaches C++ through one effect whose echo suppressor is a ONE-SHOT: a
# projection arms it, the render that projection causes consumes it.
# applyHostAutomationState armed it and fired no shot -- it writes refs only,
# calls no state setter, so the publication effect never re-runs for it and the
# flag stays latched until an unrelated later edit consumes it instead. CLEAR
# was that edit, because it mutated the refs without raising the "local edit"
# signal commitGain/commitMany use to override the suppressor. The host
# dependence is the same fact: processing_state_live is published only when
# host_automation_revision moves, which needs a writer OUTSIDE the plugin.
#
# And a muted band paints on the -Infinity sentinel, which the draw loop holds
# by collapsing any finite value it finds on a muted band. All three
# projections into renderGains overrode the sentinel with 0, so every
# publication restarted an eight-frame collapse: measured on the pre-fix
# document, one constant value across 20 idle frames and -0.36 / -0.59 / -0.74
# repeating once projections arrive. No LFO is required -- host projections
# alone do it in a DAW -- but an LFO makes them continuous.
#
# The suite mounts the shipping document's own bank block in a vm and asserts
# on the payload that crosses the bridge and on the painted value. It asserts
# nothing about the status message: the banner said exactly the right thing
# while the product did the wrong thing.
if(SPECTR_NODE_EXECUTABLE)
    add_test(NAME Spectr-materialized-clear-and-mute-overlay
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_clear_and_mute_overlay.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-clear-and-mute-overlay PROPERTIES
        TIMEOUT 60)
    # Control 1: restore the pre-fix publication half -- the projection arms
    # the suppressor again AND the local mutators stop declaring their edit.
    # Both, because either alone keeps CLEAR working, which is exactly why the
    # fix carries both. The runtime rows for CLEAR and for preset-apply must
    # go red.
    add_test(NAME Spectr-materialized-clear-suppressor-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_clear_and_mute_overlay.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-latched-suppressor --expect-fail)
    set_tests_properties(Spectr-materialized-clear-suppressor-control PROPERTIES
        TIMEOUT 60)
    # Control 2: restore only the muted-band flattening. Separate row because
    # it fails different assertions, and a single plant that trips everything
    # cannot show which check is load bearing.
    add_test(NAME Spectr-materialized-mute-overlay-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_clear_and_mute_overlay.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-flatten-muted --expect-fail)
    set_tests_properties(Spectr-materialized-mute-overlay-control PROPERTIES
        TIMEOUT 60)
    # Control 3: drop clearGains' edit declaration only. With the suppressor
    # no longer armed by a path that cannot consume it, this cannot fail at
    # runtime -- so it proves the STATIC half is load bearing, which is the
    # only way that half can be asserted at all.
    add_test(NAME Spectr-materialized-clear-declaration-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_clear_and_mute_overlay.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-undeclared-clear --expect-fail)
    set_tests_properties(Spectr-materialized-clear-declaration-control PROPERTIES
        TIMEOUT 60)

    # The unmute flourish answers a TAP. A morph sweep or a slot recall carries
    # dozens of bands back across the mute threshold at once -- each a real
    # transition by the commit functions' own rules -- so on a loop the flair
    # repeats and reads as noise. This suite EXECUTES the shipping commit
    # functions and the two replay entry points and asserts on the pulse ref
    # being written PER SOURCE; a capture cannot adjudicate a repeating
    # animation, since a screenshot at any instant is a valid picture of both
    # builds.
    add_test(NAME Spectr-materialized-unmute-pulse-source
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_unmute_pulse_source.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-unmute-pulse-source PROPERTIES
        TIMEOUT 60)
    # Four controls, one per pre-fix spelling, as separate rows: a single plant
    # that trips everything cannot show which check is load bearing. The first
    # two restore the ungated pulse in each commit function; the second two
    # stop a replay entry point declaring itself, which is the half no
    # assertion inside the commit functions can reach.
    foreach(_pulse_plant ungate-gain ungate-many unmarked-morph unmarked-recall)
        add_test(NAME Spectr-materialized-unmute-pulse-control-${_pulse_plant}
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_unmute_pulse_source.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant-${_pulse_plant} --expect-fail)
        set_tests_properties(Spectr-materialized-unmute-pulse-control-${_pulse_plant}
            PROPERTIES TIMEOUT 60)
    endforeach()

    # Group mute on `m`, and the keys it must not have taken. The context
    # menu's group action is a one-way mute, so the toggle this adds is a
    # capability the product had by no route -- both directions are asserted.
    add_test(NAME Spectr-materialized-mute-selection
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_mute_selection.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-mute-selection PROPERTIES
        TIMEOUT 60)
    # Four controls, separate rows so it is visible which check is load
    # bearing. `stale-closure` is the one that matters: the bank effect does
    # not depend on `selection`, so a method closing over it reads the empty
    # Set from mount and the shortcut silently does nothing.
    foreach(_mutesel_plant stale-closure unconditional-mute flatten-unmute unbound)
        add_test(NAME Spectr-materialized-mute-selection-control-${_mutesel_plant}
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_mute_selection.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant-${_mutesel_plant} --expect-fail)
        set_tests_properties(Spectr-materialized-mute-selection-control-${_mutesel_plant}
            PROPERTIES TIMEOUT 60)
    endforeach()

    # What that selection LOOKS like on a muted band. A muted band's painted
    # value is the -Infinity sentinel, which the painter normalises to zero
    # rather than to -1.02, so its body has no height and the selection rect
    # collapsed to its own two outsets -- a 5px sliver on the zero line, which
    # is exactly where the mute chip's speaker glyph is drawn. Reported as "a
    # small bright box around an icon sitting inside a larger unhighlighted
    # button". Measured against the chip's own box, so a mark that merely grew
    # without covering the button still fails. It also holds the mark's
    # SALIENCE: an edge is only visible where it meets a contrast and a run of
    # adjacent selected bands has none between its members, so a selected band
    # must carry an interior tint and not only an outline.
    add_test(NAME Spectr-materialized-mute-selection-highlight
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_mute_selection_highlight.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-mute-selection-highlight PROPERTIES
        TIMEOUT 60)
    # Five controls, separate rows so it is visible which check is load
    # bearing. `sliver` is the one that separates "the code grew a branch" from
    # "the mark covers the button", `transparent` covers this suite's own
    # blind spot: it records drawing commands, so it cannot see an alpha-0
    # stroke without being told to look, and `no-tint` is the regression that
    # would put the mark back to a hairline edge -- the one every other row
    # here stays green through.
    foreach(_mutehl_plant body-rect sliver unconditional-ring transparent no-tint)
        add_test(NAME Spectr-materialized-mute-selection-highlight-control-${_mutehl_plant}
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_mute_selection_highlight.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant-${_mutehl_plant} --expect-fail)
        set_tests_properties(Spectr-materialized-mute-selection-highlight-control-${_mutehl_plant}
            PROPERTIES TIMEOUT 60)
    endforeach()

    # Dragging the gain of a SELECTION moves every member's level and leaves
    # every member's mute exactly as it was. The gesture is an OFFSET, not a
    # draw: it says nothing about mute, so a muted member keeps its sentinel
    # while the level stashed underneath it moves by the same shared delta --
    # which is what makes unmuting afterwards return the band to where the
    # group moved it rather than to where it was when it was muted.
    add_test(NAME Spectr-materialized-group-gain-preserves-mute
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_group_gain_preserves_mute.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-group-gain-preserves-mute PROPERTIES
        TIMEOUT 60)
    # Five controls, separate rows so it is visible which check is load
    # bearing. Every assertion drives a MIXED selection, because all five wrong
    # implementations agree with the right one on an unmuted band -- a suite
    # that selected only unmuted bands is green under all of them.
    # `draw-commit` is the reported bug and the only row that trips the "still
    # muted" check; `draw-commit-held` is the same wrong route with
    # unmuteOnDraw off, where mute survives and the offset is discarded, so it
    # is caught only by the stash assertions; `live-base` is the accumulation a
    # single-sample drag cannot see.
    foreach(_groupgain_plant draw-commit draw-commit-held live-base raw-base drop-stash)
        add_test(NAME Spectr-materialized-group-gain-preserves-mute-control-${_groupgain_plant}
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_group_gain_preserves_mute.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant-${_groupgain_plant} --expect-fail)
        set_tests_properties(Spectr-materialized-group-gain-preserves-mute-control-${_groupgain_plant}
            PROPERTIES TIMEOUT 60)
    endforeach()

    # The mute TRANSITION, sampled every frame rather than at its endpoints.
    # renderGainsRef was ramped toward -1.02 so the next line could notice it
    # crossed -1.01 and snap to the -Infinity sentinel -- a tripwire for the
    # state machine, not a gain the band travels to. The painter cannot tell
    # those apart, so it spent eleven frames drawing a box from the zero line to
    # 4.5px past the bottom of the plot. Reported as "an animation flash and is
    # just too much". The ramp now travels to 0 and trips on arrival.
    add_test(NAME Spectr-materialized-mute-collapse-direction
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_mute_collapse_direction.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-mute-collapse-direction PROPERTIES
        TIMEOUT 60)
    # Four controls, separate rows so it is visible which check is load bearing.
    # `midframe-dip` is the one that matters: it dips to the floor for a single
    # mid-transition frame, so it is absent at both endpoints. It caught a real
    # hole -- at the deep value the painter's own guard skips the band, so the
    # deepest frame records NO marks, and a neighbour-to-neighbour comparison
    # stepped straight over the gap. The check now runs against a running
    # maximum.
    foreach(_mutecd_plant plunge grow frozen midframe-dip)
        add_test(NAME Spectr-materialized-mute-collapse-direction-control-${_mutecd_plant}
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_mute_collapse_direction.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant-${_mutecd_plant} --expect-fail)
        set_tests_properties(Spectr-materialized-mute-collapse-direction-control-${_mutecd_plant}
            PROPERTIES TIMEOUT 60)
    endforeach()

    # Emptying a snapshot slot, and RESET ALL finally meaning what it says.
    add_test(NAME Spectr-materialized-clear-snapshot
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_clear_snapshot.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-clear-snapshot PROPERTIES
        TIMEOUT 60)
    # Four controls, separate rows so it is visible which check is load
    # bearing. `reset-keeps-bank` is the one that matters: it is invisible to
    # a screenshot taken before the next projection lands, and reads as a
    # working reset right up until it undoes itself.
    foreach(_clearsnap_plant no-native-clear reset-keeps-bank anything-clearable status-sticks)
        add_test(NAME Spectr-materialized-clear-snapshot-control-${_clearsnap_plant}
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_clear_snapshot.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant-${_clearsnap_plant} --expect-fail)
        set_tests_properties(Spectr-materialized-clear-snapshot-control-${_clearsnap_plant}
            PROPERTIES TIMEOUT 60)
    endforeach()
endif()

# The two graph axis headings must be column headers over their own rulers,
# not captions floating inside the plot. Both were reported by the user as
# "text on the graph": each was anchored to a plot EDGE while the ticks it
# names are anchored 8px OUTSIDE that edge with the opposite alignment.
#
# The axis rulers are painted onto a canvas, so no layout detector can see
# them -- there are no nodes, no boxes and no measured_text_boxes to read. The
# only way to measure a canvas heading is to run the painter, so this suite
# lifts `drawRulers` out of the shipping document, executes it against a
# recording 2D-context stub at four window sizes, and asserts each heading
# shares BOTH its anchor x and its textAlign with a tick unique to its own
# column. It pins no pixel constant, which is the point: a hardcoded offset
# would drift on the next resize or band-count change.
#
# It also really PARSES every script block via dynamic import, discriminating
# on the error class -- `node --check` exits 0 on broken input and is not a
# syntax checker -- and executing the ruler body is what catches a scope
# defect, which parses clean by definition.
if(SPECTR_NODE_EXECUTABLE)
    # Preset-manager operations, asserted against the shipping document: the
    # delete path must not call a browser global this runtime does not define,
    # the USER empty state must distinguish an empty library from a query that
    # matched nothing, EXPORT must check for a file sink before claiming a
    # file, DUPLICATE and SET AS DEFAULT must reach the pattern library, and
    # the search field must read its value the guarded way its siblings do.
    add_test(NAME Spectr-materialized-preset-operations
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_preset_operations.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-preset-operations PROPERTIES
        TIMEOUT 60)
    # One plant per rule, and each plant restores EXACTLY the pre-fix shape of
    # its own rule. The harness requires a planted run to redden that rule AND
    # NO OTHER -- a stricter contract than --expect-fail alone, which a plant
    # tripping four rules at once satisfies while proving nothing about any of
    # them. An UNPLANTED run under --expect-fail exits non-zero, so the
    # inversion is not a free pass.
    foreach(_preset_plant delete-confirm empty-state export-file-sink
                          duplicate-library set-default-library search-value)
        add_test(NAME Spectr-materialized-preset-operations-control-${_preset_plant}
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_preset_operations.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant ${_preset_plant} --expect-fail)
        set_tests_properties(Spectr-materialized-preset-operations-control-${_preset_plant}
            PROPERTIES TIMEOUT 60)
    endforeach()

    add_test(NAME Spectr-materialized-axis-headers
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_axis_headers.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-axis-headers PROPERTIES TIMEOUT 60)
    # Four negative controls, each restoring a different half of the pre-fix
    # shape, so a failure names which assertion is load bearing instead of one
    # plant tripping everything. `--expect-fail` inverts the verdict inside the
    # script rather than via WILL_FAIL, which would accept any non-zero exit --
    # including the exit 2 the harness uses when it cannot run at all. Each
    # plant asserts its needle matched exactly once, so a drifted needle fails
    # the control instead of quietly re-testing the current document.
    #
    #   nudge   moves the dB heading 8px and changes nothing else, so the
    #           GEOMETRY assertion is the only thing that can fire.
    #   align   restores the full pre-fix heading (caption text, left aligned,
    #           anchored at the plot edge).
    #   caption restores the SPECTRAL mode label inside the plot.
    #   syntax  breaks the ruler body, proving the parse arm can fail.
    foreach(_axis_plant nudge align caption syntax)
        add_test(NAME Spectr-materialized-axis-headers-control-${_axis_plant}
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_axis_headers.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant ${_axis_plant} --expect-fail)
        set_tests_properties(Spectr-materialized-axis-headers-control-${_axis_plant}
            PROPERTIES TIMEOUT 60)
    endforeach()
endif()

# The response curve is plotted through band CENTRES, so at the two extremes
# it began and ended halfway across the first and last band -- a visibly
# half-drawn band at each end of the plot. It also ran straight across MUTED
# bands, so an audible group's line trailed past its own edge before dropping
# to 0 at the mute, which is what the user reported. The rule the suite pins:
# the curve breaks at every muted band, and each audible run is held flat from
# its own first band's left edge to its own last band's right edge -- exactly
# what the fft stair-step already draws, and the plot extremes fall out of it.
#
# Like the axis headings above, this is canvas ink with no layout node, so
# painted_vs_measured_width / box_intersection / ink_extents are structurally
# blind to it. This suite runs the shipping document's own bank block against
# a recording 2D context and reads the coordinates the real painter emitted,
# asserting them against the document's OWN bandLeftX / getGeom expressions at
# 32 and 64 bands and two window sizes. It pins no pixel constant: band count
# and window size are exactly what the user changes.
if(SPECTR_NODE_EXECUTABLE)
    add_test(NAME Spectr-materialized-curve-edge-span
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_curve_edge_span.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-curve-edge-span PROPERTIES TIMEOUT 60)
    # Five negative controls, each restoring one pre-fix form so a failure
    # names which assertion is load bearing. `--expect-fail` inverts the
    # verdict inside the script rather than via WILL_FAIL, which would accept
    # the exit 2 the harness uses when it cannot run at all -- a usage error
    # would satisfy the control and prove nothing.
    #
    #   response-centres      the RESPONSE line goes back to band centres AND
    #                         back to plunging across every mute.
    #   response-spans-mutes  the RESPONSE line keeps both outer plot edges but
    #                         plunges across interior mutes again. This is the
    #                         exact form the user reported, so a suite that
    #                         cannot reject it does not cover the defect.
    #   fill-spans-mutes      the iir fill slides back under muted bands its
    #                         own stroke skips.
    #   overlay-centres       the iir/hybrid dsp curve goes back to centres.
    #   geometry-follows-view band columns start tracking the zoom window,
    #                         which would make the first/last VISIBLE band
    #                         stop being band 0 / N-1 and silently point every
    #                         span in this suite at the wrong columns.
    foreach(_curve_plant response-centres response-spans-mutes fill-spans-mutes
                         overlay-centres geometry-follows-view)
        add_test(NAME Spectr-materialized-curve-edge-control-${_curve_plant}
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_curve_edge_span.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant-${_curve_plant} --expect-fail)
        set_tests_properties(Spectr-materialized-curve-edge-control-${_curve_plant}
            PROPERTIES TIMEOUT 60)
    endforeach()
endif()

# Appearance invariants over a dump_layout_tree() snapshot: two painted glyph
# runs must not overlap, and a run must fit the box laid out for it. Both
# adjudicate on measured_text_boxes[].rect after intersecting with the node's
# clip, never on the node's layout rect -- a layout box carries padding and
# centring slack, and a node scrolled out of its container keeps visible:true
# while painting nothing, so reading either naively manufactures overlaps that
# are not on screen.
#
# The fixture is a real dump from the shipping standalone with Settings open.
# It is adjudicated, not assumed: every run this suite reports on was checked
# against the ink under its rect in the matching screenshot.
#
# Coverage is partial and the suite says so on every run. The dump reports a
# painted width of 0.0 for 63 of the 101 text-bearing Labels -- the tell is an
# integer box height, the layout line box, where a shaped run carries a
# fractional one -- and 28 of those have proven ink, including every label in
# the Settings body. Neither detector can see a defect in those runs.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME Spectr-appearance-invariants
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/appearance_invariants.py
            ${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/settings-open-layout.json)
    set_tests_properties(Spectr-appearance-invariants PROPERTIES TIMEOUT 60)

    # The negative controls. Each plant injects the exact defect its detector
    # exists to catch -- a straddling collision, and a run wider than its box --
    # and the row passes only when the detector REJECTS it. A detector that
    # cannot be made to fail proves nothing, so these turn a weakened assertion
    # green->red instead of letting it agree silently.
    add_test(NAME Spectr-appearance-invariants-overlap-control
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/appearance_invariants.py
            ${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/settings-open-layout.json
            --plant-overlap)
    set_tests_properties(Spectr-appearance-invariants-overlap-control PROPERTIES
        TIMEOUT 60
        WILL_FAIL TRUE)

    add_test(NAME Spectr-appearance-invariants-overflow-control
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/appearance_invariants.py
            ${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/settings-open-layout.json
            --plant-overflow)
    set_tests_properties(Spectr-appearance-invariants-overflow-control PROPERTIES
        TIMEOUT 60
        WILL_FAIL TRUE)
endif()
# The seven browser oracles below are the ONLY coverage for the status overlay,
# preset detail, Settings polish, and dropdown rows. If node or Chrome is
# missing they are simply never registered, so a run without them is not a
# weaker green -- it is a green with that entire surface unmeasured, and
# nothing says so. Make the absence loud.
#
# Off by default so a contributor without Chrome can still build and test.
# NOTE: as of this writing no CI workflow passes
# -DSPECTR_REQUIRE_BROWSER_LANE=ON (verified: zero occurrences of this option
# name under .github/workflows/). CI configures with the same default as a
# local build, so on any CI host missing node/Chrome this degrades to the
# WARNING branch below, not a hard failure -- the browser-oracle surface can
# go silently unmeasured on CI too. If you are relying on this flag to make
# CI enforce the browser lane, it currently does not; wire
# -DSPECTR_REQUIRE_BROWSER_LANE=ON into the relevant workflow's configure step
# (and confirm that runner actually has node + Chrome) before trusting that.
option(SPECTR_REQUIRE_BROWSER_LANE
    "Fail if the headless-Chromium oracles cannot be registered" OFF)
if(NOT (SPECTR_NODE_EXECUTABLE AND SPECTR_CHROME_EXECUTABLE))
    if(SPECTR_REQUIRE_BROWSER_LANE)
        message(FATAL_ERROR
            "SPECTR_REQUIRE_BROWSER_LANE=ON but the browser oracle lane cannot run: "
            "node=${SPECTR_NODE_EXECUTABLE} chrome=${SPECTR_CHROME_EXECUTABLE}. "
            "Every status-overlay, preset-detail, Settings-polish and dropdown "
            "assertion lives in that lane; without it they are unmeasured.")
    else()
        message(WARNING
            "Spectr browser oracle lane DISABLED (node=${SPECTR_NODE_EXECUTABLE} "
            "chrome=${SPECTR_CHROME_EXECUTABLE}). The status-overlay, preset-detail, "
            "Settings-polish and dropdown rows will not be measured by this build.")
    endif()
endif()
if(SPECTR_NODE_EXECUTABLE AND SPECTR_CHROME_EXECUTABLE)
    # Skip, rather than crash, the installed browser inside an agent sandbox.
    set(_spectr_browser_guard)
    if(CMAKE_HOST_UNIX)
        set(_spectr_browser_guard /bin/sh ${CMAKE_CURRENT_SOURCE_DIR}/tools/browser_test_guard.sh)
    endif()
    add_test(NAME Spectr-browser-source-doctype
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_compare_source_html_chromium.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/compare_source_html_chromium.mjs
            ${SPECTR_CHROME_EXECUTABLE})
    set_tests_properties(Spectr-browser-source-doctype PROPERTIES TIMEOUT 120)
    add_test(NAME Spectr-browser-analyzer
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_editor_analyzer_browser.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/resources/editor.html
            ${SPECTR_CHROME_EXECUTABLE})
    set_tests_properties(Spectr-browser-analyzer PROPERTIES TIMEOUT 150)
    add_test(NAME Spectr-browser-runtime-facade
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_spectr_runtime_facade_browser.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/spectr-native-services.js
            ${SPECTR_CHROME_EXECUTABLE})
    set_tests_properties(Spectr-browser-runtime-facade PROPERTIES TIMEOUT 45)
    add_test(NAME Spectr-browser-resize
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_editor_analyzer_browser.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/resources/editor.html
            ${SPECTR_CHROME_EXECUTABLE}
            --resize-only)
    set_tests_properties(Spectr-browser-resize PROPERTIES TIMEOUT 90)
    add_test(NAME Spectr-browser-popups
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_editor_analyzer_browser.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/resources/editor.html
            ${SPECTR_CHROME_EXECUTABLE}
            --popup-only)
    set_tests_properties(Spectr-browser-popups PROPERTIES TIMEOUT 90)
    # Ten checks: five edit modes x redraw-unmutes on/off, asserting the band
    # state each mode's real pointer handler publishes -- not the shared
    # decision point, which would pass even if a mode bypassed it.
    add_test(NAME Spectr-browser-mute-modes
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_editor_analyzer_browser.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/resources/editor.html
            ${SPECTR_CHROME_EXECUTABLE}
            --mute-modes)
    set_tests_properties(Spectr-browser-mute-modes PROPERTIES TIMEOUT 180)
    add_test(NAME Spectr-browser-build-info-timeout
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_build_info_browser.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            ${CMAKE_CURRENT_SOURCE_DIR}/resources/editor.html
            ${SPECTR_CHROME_EXECUTABLE})
    set_tests_properties(Spectr-browser-build-info-timeout PROPERTIES TIMEOUT 45)
    add_test(NAME Spectr-browser-ux-polish
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_ux_polish_browser.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            ${CMAKE_CURRENT_SOURCE_DIR}/resources/editor.html
            ${SPECTR_CHROME_EXECUTABLE})
    # This suite launches Chrome nine times in series (six scenarios plus three
    # negative controls), each bounded to 30s by the runner itself, so its own
    # ceiling is ~270s and no wall-clock under that can bound it. A 90s budget
    # was under the suite: six consecutive fully-passing runs on a loaded host
    # measured 72/75/77/92/97/111s, so 90s would have killed three of the six
    # mid-run and reported a ctest timeout instead of naming the slow launch.
    # Budget above the runner so a real hang surfaces as the runner's own
    # per-launch timeout, which says which scenario hung.
    set_tests_properties(Spectr-browser-ux-polish PROPERTIES TIMEOUT 300)
    add_test(NAME Spectr-browser-preset-parity
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_preset_parity_browser.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/resources/editor.html
            --shipping-only
            ${SPECTR_CHROME_EXECUTABLE})
    set_tests_properties(Spectr-browser-preset-parity PROPERTIES TIMEOUT 120)
    # The negative control for the check above. test_preset_parity_browser.mjs
    # has always accepted --plant-overlap, which injects an action collision
    # into factory:flat, but nothing ever passed it: the flag is the 5th
    # positional argument and the registration above supplies three. So the
    # overlap assertion has been running green since it was written without any
    # evidence it can go red -- a blind oracle.
    #
    # WILL_FAIL inverts the verdict: this test passes only when the script
    # REJECTS the planted overlap. If someone weakens the overlap check, the
    # control turns green->red here rather than silently agreeing with them.
    # Verified by hand before registering: baseline exits 0, planted exits 1
    # with "factory:flat action overlap: APPLY/★ DEFAULT".
    add_test(NAME Spectr-browser-preset-parity-negative-control
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_preset_parity_browser.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/resources/editor.html
            --shipping-only
            ${SPECTR_CHROME_EXECUTABLE}
            ${CMAKE_CURRENT_BINARY_DIR}/preset-parity-negative-control
            --plant-overlap)
    set_tests_properties(Spectr-browser-preset-parity-negative-control PROPERTIES
        TIMEOUT 120
        WILL_FAIL TRUE)
    # Second negative control, for the long-name truncation assertion. Same
    # reasoning: the check is only worth having if it can go red, and this
    # proves it does. --plant-untruncated reports the title box at its full
    # unwrapped width, as if the name had never been clipped; the containment
    # assertion must reject it. Verified: baseline exits 0, planted exits 1 with
    # "preset title spills 308px past the detail panel instead of truncating".
    add_test(NAME Spectr-browser-preset-truncation-negative-control
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_preset_parity_browser.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/resources/editor.html
            --shipping-only
            ${SPECTR_CHROME_EXECUTABLE}
            ${CMAKE_CURRENT_BINARY_DIR}/preset-truncation-negative-control
            --plant-untruncated)
    set_tests_properties(Spectr-browser-preset-truncation-negative-control PROPERTIES
        TIMEOUT 120
        WILL_FAIL TRUE)
    # Bounded authored-source import proof.  This regenerates the current
    # FilterBank TSX from the artifact, injects it into a served copy of the
    # Claude editor template, and captures deterministic analyzer before/after
    # screenshots in Chromium.  The no-ink mutation is run as a separate
    # planted failure, so a harness that stops observing central canvas ink
    # cannot pass silently.  This remains staging evidence; it never mutates
    # editor.html or the materialized runtime and does not claim native parity.
    add_test(NAME Spectr-browser-authored-filter-bank-reimport
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/authored_reimport_filter_bank_app_mount.mjs
            --editor ${CMAKE_CURRENT_SOURCE_DIR}/resources/editor.html
            --artifact ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --chrome ${SPECTR_CHROME_EXECUTABLE}
            --out ${CMAKE_CURRENT_BINARY_DIR}/authored-filter-bank-reimport)
    set_tests_properties(Spectr-browser-authored-filter-bank-reimport PROPERTIES TIMEOUT 180)
    # Full authored App closure proof against the current materialized runtime.
    # The older Claude template is intentionally not used as its baseline: it
    # predates SpectrControlMenu and newer helpers.  This remains staging
    # evidence and does not imply native parity or production cutover.
    add_test(NAME Spectr-browser-authored-full-app-materialized-reimport
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/authored_reimport_full_app_materialized_browser.mjs
            --artifact ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --chrome ${SPECTR_CHROME_EXECUTABLE}
            --out ${CMAKE_CURRENT_BINARY_DIR}/authored-full-app-materialized-reimport)
    set_tests_properties(Spectr-browser-authored-full-app-materialized-reimport PROPERTIES TIMEOUT 180)
    # Authority-aligned browser oracle for the shipping materialized runtime.
    # Unlike the older source comparator, this serves the runtime JSON's
    # embedded fonts/assets over HTTP, injects the shared deterministic
    # analyzer fixture, captures at the native 1320x860/DPR2 viewport, and
    # proves a real dropdown interaction plus byte-stable settled frames.
    # Its receipt is browser evidence for a later native join; it does not
    # silently relabel the existing editor.html/materialized cross-artifact
    # comparison as pixel parity.
    add_test(NAME Spectr-browser-materialized-runtime-authority-oracle
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/materialized_runtime_chromium_oracle.mjs
            --artifact ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --fixture ${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/spectr-parity-analyzer-v1.json
            --state ${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/spectr-materialized-parity-state-v1.json
            --chrome ${SPECTR_CHROME_EXECUTABLE}
            --out ${CMAKE_CURRENT_BINARY_DIR}/materialized-runtime-authority-oracle
            --dpr 2)
    set_tests_properties(Spectr-browser-materialized-runtime-authority-oracle PROPERTIES TIMEOUT 180)
    # Planted negative: remove the visible latin font from the HTTP envelope.
    # The test script accepts the run only when the strict network-failure
    # assertion rejects the capture for the intended reason.
    add_test(NAME Spectr-browser-materialized-runtime-authority-oracle-negative-control
        COMMAND ${_spectr_browser_guard} ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/materialized_runtime_chromium_oracle.mjs
            --artifact ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --fixture ${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/spectr-parity-analyzer-v1.json
            --state ${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/spectr-materialized-parity-state-v1.json
            --chrome ${SPECTR_CHROME_EXECUTABLE}
            --out ${CMAKE_CURRENT_BINARY_DIR}/materialized-runtime-authority-oracle-negative
            --dpr 2
            --plant-missing-asset)
    set_tests_properties(Spectr-browser-materialized-runtime-authority-oracle-negative-control PROPERTIES TIMEOUT 180)
    get_property(_spectr_tests DIRECTORY PROPERTY TESTS)
    list(FILTER _spectr_tests INCLUDE REGEX "^Spectr-browser-")
    if(_spectr_tests)
        set_tests_properties(${_spectr_tests} PROPERTIES SKIP_RETURN_CODE 77)
    endif()
endif()
if(CMAKE_HOST_UNIX)
    add_test(NAME Spectr-browser-test-guard
        COMMAND /bin/sh ${CMAKE_CURRENT_SOURCE_DIR}/test/test_browser_test_guard.sh)
endif()

# These need node only -- NOT chrome. Registered under the browser
# oracle's node+chrome guard they would silently not exist on a runner
# without chrome, which is exactly what the acceptance runner is, and
# the `materialized` acceptance pattern would still match its other
# tests and report nothing wrong.
if(SPECTR_NODE_EXECUTABLE)
    # The marquee's RESULT. A person asked to hold two separate frequency
    # ranges at once, so the assertion is the selection SET -- both regions
    # present and the gap between them absent -- rather than "a handler ran",
    # which a handler computing the wrong set also satisfies. The suite drives
    # the shipped pointer handlers out of the materialized document under a
    # minimal React shim, because a discontiguous selection has no layout node
    # to look at.
    add_test(NAME Spectr-materialized-additive-marquee
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_additive_marquee.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-additive-marquee PROPERTIES TIMEOUT 60)
    # Three controls, one per way this can rot. Each reinstates a real defect
    # and inverts the verdict inside the script; WILL_FAIL is deliberately not
    # used, because it accepts any non-zero exit including the ones that mean
    # the control never ran.
    add_test(NAME Spectr-materialized-additive-marquee-replaces-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_additive_marquee.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-replaces --expect-fail)
    set_tests_properties(Spectr-materialized-additive-marquee-replaces-control
        PROPERTIES TIMEOUT 60)
    # Add-only passes the discontiguous assertion and fails only the remove
    # half, which is exactly the shape of a row whose label over-promises.
    add_test(NAME Spectr-materialized-additive-marquee-add-only-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_additive_marquee.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-add-only --expect-fail)
    set_tests_properties(Spectr-materialized-additive-marquee-add-only-control
        PROPERTIES TIMEOUT 60)
    # Toggling against the live selection instead of the base frozen at press.
    # A short drag still looks right; the selection strobes as the pointer
    # keeps sampling inside a band it already flipped.
    add_test(NAME Spectr-materialized-additive-marquee-live-toggle-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_additive_marquee.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-live-toggle --expect-fail)
    set_tests_properties(Spectr-materialized-additive-marquee-live-toggle-control
        PROPERTIES TIMEOUT 60)

    # The cost half of the same gesture. The suite above proves the marquee
    # computes the right SET; this one proves it does not pay per pointer
    # sample to do it. Measured on the shipping standalone over an identical
    # 180-sample path, the marquee spent 64.0 ms per delivered sample against
    # 0.66 ms for a band-gain drag, and 189 of 462 frames arrived 25 ms late
    # against 11 -- because a drag defers React entirely (commitDrawnGains ->
    # commitMany(map, deferReact)) while the marquee re-ran a 2,226-line
    # component on every sample. The assertion is sample-rate INVARIANCE: the
    # same drag sampled twice as finely crosses the same band boundaries and
    # must cost the same.
    add_test(NAME Spectr-materialized-marquee-render-cost
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_marquee_render_cost.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-marquee-render-cost
        PROPERTIES TIMEOUT 60)
    # Two controls, one per half of the fix. Each reinstates the real defect
    # and inverts the verdict inside the script rather than using WILL_FAIL,
    # which would accept the exit codes that mean the control never ran.
    add_test(NAME Spectr-materialized-marquee-render-cost-selection-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_marquee_render_cost.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-selection-churn --expect-fail)
    set_tests_properties(Spectr-materialized-marquee-render-cost-selection-control
        PROPERTIES TIMEOUT 60)
    add_test(NAME Spectr-materialized-marquee-render-cost-rectangle-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_marquee_render_cost.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-marquee-state --expect-fail)
    set_tests_properties(Spectr-materialized-marquee-render-cost-rectangle-control
        PROPERTIES TIMEOUT 60)

    # PRESSING AND RELEASING A BAND DOES NOT RE-RENDER THE EDITOR. Measured
    # with Perfetto, each press and each release of a band stroke cost
    # 88-124 ms of React: the band reading went through the App's onStatus
    # (a root commit plus the banner's own), and the release re-rendered the
    # bank to refresh a gains mirror nothing on screen reads. The suite
    # counts the renders each press/release schedules and checks the pill
    # still gets every reading, directly. Four controls, one per mechanism:
    # the release render, readings through onStatus, a mirror built on its
    # stale copy (which lets a later edit undo a stroke), and a direct show
    # that renders.
    add_test(NAME Spectr-materialized-band-press-cost
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_band_press_cost.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-band-press-cost PROPERTIES TIMEOUT 60)
    foreach(_spectr_press_plant release-render status-via-react stale-mirror banner-renders)
        add_test(NAME Spectr-materialized-band-press-cost-${_spectr_press_plant}-control
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_band_press_cost.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant-${_spectr_press_plant} --expect-fail)
        set_tests_properties(
            Spectr-materialized-band-press-cost-${_spectr_press_plant}-control
            PROPERTIES TIMEOUT 60)
    endforeach()

    # EVERY FULL-STATE PUBLICATION NAMES THE STATE IT WAS DRAWN FROM, and
    # carries the live viewport. Native merges a publication against that
    # state so a stale one cannot revert host automation; the drawn revision
    # must be the last state the bank APPLIED, and the window must be the live
    # one after a setView that has not rendered and during host viewport
    # automation. Each control restores one shipped omission.
    add_test(NAME Spectr-materialized-publication-provenance
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_publication_provenance.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-publication-provenance PROPERTIES TIMEOUT 60)
    foreach(_spectr_provenance_plant no-drawn render-view)
        add_test(NAME Spectr-materialized-publication-provenance-${_spectr_provenance_plant}-control
            COMMAND ${SPECTR_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_publication_provenance.mjs
                ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
                --plant-${_spectr_provenance_plant} --expect-fail)
        set_tests_properties(
            Spectr-materialized-publication-provenance-${_spectr_provenance_plant}-control
            PROPERTIES TIMEOUT 60)
    endforeach()

    # THE EDITOR STOPS PAINTING WHEN NOTHING CHANGED -- and wakes for every
    # path that can change the canvas. Measured on a genuinely idle editor
    # (nothing hovered, nothing playing, nothing animating) the draw loop
    # re-armed unconditionally and repainted the whole canvas forever: 826
    # canvas bridge calls and 2.82 ms of JS per frame at 60 Hz, which in a
    # DAW is a continuous CPU floor next to the audio thread. The same loop
    # also republished each changed hover reading to the PARENT through
    # onStatus every 700 ms, and on a captured import that re-applies the
    # whole document -- 42 of them on a session arm with the pointer parked
    # on a band, against zero on an idle arm. Nothing else here can see
    # either one: every other suite measures a RESULT, and these are about
    # frames on which the result did not move.
    add_test(NAME Spectr-materialized-idle-draw-loop
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json)
    set_tests_properties(Spectr-materialized-idle-draw-loop
        PROPERTIES TIMEOUT 60)
    # THE LOOP MUST PARK. This plant restores the unconditional re-arm as
    # it shipped, so the editor asks for a frame forever. A single
    # captured frame looks identical either way; only elapsed time with
    # nothing happening under it can tell them apart.
    add_test(NAME Spectr-materialized-idle-draw-loop-unconditional-raf-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-unconditional-raf --expect-fail)
    set_tests_properties(Spectr-materialized-idle-draw-loop-unconditional-raf-control
        PROPERTIES TIMEOUT 60)
    # ...AND MUST NOT ALLOCATE TO DO IT. drawSpectrum built a fresh
    # Float32Array(321) every frame while the two hoisted buffers on the
    # next lines did not. Pure GC churn on a runtime whose collector
    # shares a thread with the UI, and invisible to any paint assertion.
    add_test(NAME Spectr-materialized-idle-draw-loop-per-frame-alloc-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-per-frame-alloc --expect-fail)
    set_tests_properties(Spectr-materialized-idle-draw-loop-per-frame-alloc-control
        PROPERTIES TIMEOUT 60)
    # ...AND THE BANNER MUST NOT BE A WHOLE-DOCUMENT EVENT. The commit is
    # geometric -- the pill's width is a function of the string it paints
    # -- so no paint-only exemption can ever cover it; it has to stop
    # being published at all. This plant restores the 700 ms publication.
    add_test(NAME Spectr-materialized-idle-draw-loop-status-republish-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-status-republish --expect-fail)
    set_tests_properties(Spectr-materialized-idle-draw-loop-status-republish-control
        PROPERTIES TIMEOUT 60)
    # THE WAKE SIDE, one row per path, because a parked loop that fails
    # to wake is a worse bug than a busy one and each of these is a
    # separate mechanism. Every one of them changes the canvas WITHOUT
    # moving React state, which is exactly why none of them is covered
    # by any other row.
    # a React state change no longer re-arms a parked loop.
    add_test(NAME Spectr-materialized-idle-draw-loop-no-render-wake-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-render-wake --expect-fail)
    set_tests_properties(Spectr-materialized-idle-draw-loop-no-render-wake-control
        PROPERTIES TIMEOUT 60)
    # pointer, wheel and key input no longer re-arms a parked loop.
    add_test(NAME Spectr-materialized-idle-draw-loop-no-input-wake-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-input-wake --expect-fail)
    set_tests_properties(Spectr-materialized-idle-draw-loop-no-input-wake-control
        PROPERTIES TIMEOUT 60)
    # a deferReact gain commit no longer re-arms a parked loop.
    add_test(NAME Spectr-materialized-idle-draw-loop-no-commit-wake-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-commit-wake --expect-fail)
    set_tests_properties(Spectr-materialized-idle-draw-loop-no-commit-wake-control
        PROPERTIES TIMEOUT 60)
    # the modulation overlay no longer re-arms a parked loop.
    add_test(NAME Spectr-materialized-idle-draw-loop-no-modulation-wake-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-modulation-wake --expect-fail)
    set_tests_properties(Spectr-materialized-idle-draw-loop-no-modulation-wake-control
        PROPERTIES TIMEOUT 60)
    # host automation no longer re-arms a parked loop.
    add_test(NAME Spectr-materialized-idle-draw-loop-no-automation-wake-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-automation-wake --expect-fail)
    set_tests_properties(Spectr-materialized-idle-draw-loop-no-automation-wake-control
        PROPERTIES TIMEOUT 60)
    # a window resize no longer re-arms a parked loop.
    add_test(NAME Spectr-materialized-idle-draw-loop-no-resize-wake-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-resize-wake --expect-fail)
    set_tests_properties(Spectr-materialized-idle-draw-loop-no-resize-wake-control
        PROPERTIES TIMEOUT 60)
    # an incoming analyzer frame no longer re-arms a parked loop.
    add_test(NAME Spectr-materialized-idle-draw-loop-no-analyzer-wake-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-analyzer-wake --expect-fail)
    set_tests_properties(Spectr-materialized-idle-draw-loop-no-analyzer-wake-control
        PROPERTIES TIMEOUT 60)
    # ...AND THE STAY-AWAKE SIDE. Parking one frame too early freezes an
    # animation part-way through, which reads as the editor hanging.
    # the loop parks while the peak hold and the per-band energy glow still
    # decaying after the last analyzer frame is still under way.
    add_test(NAME Spectr-materialized-idle-draw-loop-no-settle-check-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-settle-check --expect-fail)
    set_tests_properties(Spectr-materialized-idle-draw-loop-no-settle-check-control
        PROPERTIES TIMEOUT 60)
    # the loop parks while a band still travelling to its new level is still under way.
    add_test(NAME Spectr-materialized-idle-draw-loop-no-smoothing-check-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-smoothing-check --expect-fail)
    set_tests_properties(Spectr-materialized-idle-draw-loop-no-smoothing-check-control
        PROPERTIES TIMEOUT 60)
    # the loop parks while an analyzer whose frames it cannot identify, which
    # a synthetic time-sampling analyzer is is still under way.
    add_test(NAME Spectr-materialized-idle-draw-loop-no-analyzer-guard-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-analyzer-guard --expect-fail)
    set_tests_properties(Spectr-materialized-idle-draw-loop-no-analyzer-guard-control
        PROPERTIES TIMEOUT 60)
    # The in-loop analyzer frame-identity comparison, asserted
    # STATICALLY and labelled as such in the suite: with the
    # analyzer_frame subscription in place every accepted frame
    # already wakes the loop, so no stimulus distinguishes the two.
    # It is belt and braces for a host that installs no dispatcher.
    add_test(NAME Spectr-materialized-idle-draw-loop-no-analyzer-frame-check-control
        COMMAND ${SPECTR_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_materialized_idle_draw_loop.mjs
            ${CMAKE_CURRENT_SOURCE_DIR}/native-ui/materialized/materialized-document.runtime.json
            --plant-no-analyzer-frame-check --expect-fail)
    set_tests_properties(Spectr-materialized-idle-draw-loop-no-analyzer-frame-check-control
        PROPERTIES TIMEOUT 60)
endif()

# No SHORTCUTS row may wrap, and none may be ABLE to. The budget half reads
# the shipping artifact and needs no binary, so it holds even where the
# standalone cannot run; the rendered half opens the panel in the shipping
# native editor and measures every row's line box.
if(Python3_Interpreter_FOUND)
    add_test(NAME Spectr-shortcut-panel-budget
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/shortcut_panel_single_line.py
            --budget-only)
    set_tests_properties(Spectr-shortcut-panel-budget PROPERTIES TIMEOUT 60)
    # A budget nobody has watched reject a row is not a budget. --plant
    # long-label restores the wording that wrapped in the shipped build.
    add_test(NAME Spectr-shortcut-panel-budget-negative-control
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/shortcut_panel_single_line.py
            --budget-only --plant long-label)
    set_tests_properties(Spectr-shortcut-panel-budget-negative-control PROPERTIES
        TIMEOUT 60
        WILL_FAIL TRUE)
endif()

# The About guide's route in, its scroll, and the two properties of its tail
# that only this file asserts: the caption is nested markup rather than the
# button's own text, and the body is memoised. Both are invisible to every
# other gate here -- a flat caption renders a label that is merely 7.1px high
# in its box, and an unmemoised body renders pixel for pixel the same and only
# costs more. Artifact-only, so it holds wherever Python does.
if(Python3_Interpreter_FOUND)
    add_test(NAME Spectr-materialized-help-overlay-contract
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/help_overlay_contract.py)
    set_tests_properties(Spectr-materialized-help-overlay-contract PROPERTIES
        TIMEOUT 60)
    # A contract nobody has watched reject the shipped defect is not a
    # contract. --plant flat-caption rebuilds the flat markup that put the
    # caption at the top of its own box.
    add_test(NAME Spectr-materialized-help-overlay-contract-negative-control
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/help_overlay_contract.py
            --plant flat-caption)
    set_tests_properties(Spectr-materialized-help-overlay-contract-negative-control
        PROPERTIES TIMEOUT 60 WILL_FAIL TRUE)
    # The guide now states a latency figure per mode, and forbids two phrases
    # the design ruling rejects. One plant each, because a single plant cannot
    # show that every rule is load bearing: staling only the Mixing figure
    # would leave the Tracking check unexercised and free to be wrong, and a
    # plant that removed a figure while adding a forbidden phrase would be
    # caught by the figure rule with the phrase rule never firing. Each plant
    # below was verified by hand to fail on ITS OWN rule and no other.
    foreach(_help_plant
            stale-latency stale-latency-tracking
            zero-latency-claim seamless-claim
            # The hidden LIVE / PRECISION control's section returns.
            restored-motion-help
            lost-percussive-guidance
            # The automation guidance. `stale-param-name` is the only one of
            # these caught by the parameter-name rule rather than the approved
            # copy rule: it renames the control in the PROSE, which reads
            # perfectly and sends the user hunting for something their host
            # does not list. The other three each delete one sentence that
            # answers a question the parameter list cannot -- that untouched
            # bands stay put under a morph, that mute alone does not blend,
            # and that MIDI CC is the wrong instrument entirely.
            stale-param-name lost-range-guidance
            lost-mute-caveat lost-midi-answer lost-mix-target
            # The four macro lanes leave the enumeration. They are registered
            # unconditionally, so every host lists them whether or not the
            # guide admits it; a list that claims to name what is worth
            # knowing and omits four lanes sends a user hunting.
            lost-macro-lanes)
        add_test(NAME Spectr-materialized-help-overlay-control-${_help_plant}
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/help_overlay_contract.py
                --plant ${_help_plant})
        set_tests_properties(Spectr-materialized-help-overlay-control-${_help_plant}
            PROPERTIES TIMEOUT 60 WILL_FAIL TRUE)
    endforeach()
    # Plants against the REGISTRATION SITES rather than the copy, which is the
    # half the copy alone can never defend: a parameter renamed in
    # param_surface.cpp leaves every word of the guide correct while the name
    # it tells a user to find stops existing. `renamed-morph` is that rename;
    # `unpadded-band-names` drops the zero padding, so "Band 01 Gain" becomes
    # a name no host will show. Both are silent to every other gate here.
    # `padded-macro-names` is the same drift on the macro lanes: the format
    # string stays findable, so the plant exercises the name comparison rather
    # than the parser's own missing-format error, which a WILL_FAIL row would
    # accept without the rule ever running.
    foreach(_help_source_plant renamed-morph unpadded-band-names
            padded-macro-names)
        add_test(NAME Spectr-materialized-help-overlay-control-${_help_source_plant}
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/help_overlay_contract.py
                --plant-source ${_help_source_plant})
        set_tests_properties(Spectr-materialized-help-overlay-control-${_help_source_plant}
            PROPERTIES TIMEOUT 60 WILL_FAIL TRUE)
    endforeach()
endif()

# A dropdown must keep its OWN captured state after both snapshot slots fill.
# `snapshots-morph` matches a LEVEL -- [data-spectr-snapshots-ready="true"] is
# true from the second capture until relaunch -- and array order is the whole
# precedence rule in resolveCapturedStateFromAtlas(), so sitting above
# edit/analyzer/pattern it shadowed all three for the rest of the session.
# Their option rows then lost the bindings that stack label over description
# and re-laid out side-by-side. The receipt half adjudicates a committed
# reading and needs no binary; the live half drives the shipping standalone.
if(Python3_Interpreter_FOUND)
    add_test(NAME Spectr-materialized-captured-state-survives-snapshots-receipt
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/captured_state_survives_snapshots.py
            ${CMAKE_CURRENT_SOURCE_DIR}/docs/evidence/2026-09-13/CAPTURED-STATE-GREEN-menus-survive-snapshots.json)
    set_tests_properties(Spectr-materialized-captured-state-survives-snapshots-receipt
        PROPERTIES TIMEOUT 60)
    # A rule nobody has watched reject the defect is not a rule. --plant
    # shadowed restores exactly what the pre-fix binary reported.
    add_test(NAME Spectr-materialized-captured-state-survives-snapshots-negative-control
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/captured_state_survives_snapshots.py
            ${CMAKE_CURRENT_SOURCE_DIR}/docs/evidence/2026-09-13/CAPTURED-STATE-GREEN-menus-survive-snapshots.json
            --plant shadowed)
    set_tests_properties(Spectr-materialized-captured-state-survives-snapshots-negative-control
        PROPERTIES TIMEOUT 60 WILL_FAIL TRUE)
    # The opposite over-fix: silencing snapshots-morph entirely would pass
    # every menu case above while deleting the morph surface's own layout.
    add_test(NAME Spectr-materialized-captured-state-level-still-resolves-control
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/captured_state_survives_snapshots.py
            ${CMAKE_CURRENT_SOURCE_DIR}/docs/evidence/2026-09-13/CAPTURED-STATE-GREEN-menus-survive-snapshots.json
            --plant level-lost)
    set_tests_properties(Spectr-materialized-captured-state-level-still-resolves-control
        PROPERTIES TIMEOUT 60 WILL_FAIL TRUE)
endif()

if(Python3_Interpreter_FOUND AND TARGET ${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone)
    add_test(NAME Spectr-materialized-captured-state-survives-snapshots-live
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/captured_state_survives_snapshots.py
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>)
    set_tests_properties(Spectr-materialized-captured-state-survives-snapshots-live
        PROPERTIES
        TIMEOUT 900
        RESOURCE_LOCK spectr_native_materialized_editor)
endif()

if(Python3_Interpreter_FOUND AND TARGET ${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone)
    add_test(NAME Spectr-shortcut-panel-single-line
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/shortcut_panel_single_line.py
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --out-dir ${CMAKE_CURRENT_BINARY_DIR}/spectr-shortcut-panel)
    set_tests_properties(Spectr-shortcut-panel-single-line PROPERTIES
        TIMEOUT 300
        RESOURCE_LOCK spectr_native_materialized_editor)
endif()

# Switching the Latency mode must not move one pixel of the Settings panel.
#
# The reserve that was supposed to settle this already had a test, and that
# test read the DECLARED constant (`style.minHeight`) out of the document and
# required both selections to declare the same one. They always did -- it is a
# single literal -- so it read 52 against 52 while "Mixing" rendered 61px tall
# and the panel still moved 9px on every switch, and it would read 52 against
# 52 if the panel moved 200px. A reserve is a claim about RENDERED height, so
# the only instrument that can settle it is the renderer.
#
# The receipt half adjudicates a committed capture pair and needs no binary, so
# it holds wherever Python does; the live half drives the shipping standalone,
# presses each chip and compares the two settled layouts box by box. The
# control half re-adjudicates the PRE-FIX pair recorded in the same receipt --
# real captures from the build the owner reported, in which 302 boxes move and
# the reserved row goes 61 -> 52.
if(Python3_Interpreter_FOUND)
    add_test(NAME Spectr-settings-render-mode-no-reflow-receipt
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/settings_render_mode_no_reflow.py
            --receipt
            ${CMAKE_CURRENT_SOURCE_DIR}/docs/evidence/2026-09-15/SETTINGS-RENDER-MODE-no-reflow.json)
    set_tests_properties(Spectr-settings-render-mode-no-reflow-receipt PROPERTIES
        TIMEOUT 60)
    # --expect-fail lives in the script rather than in WILL_FAIL because
    # WILL_FAIL accepts ANY non-zero exit, so a missing receipt or a usage
    # error would read green while proving nothing -- and this detector also
    # exits 2 for "no verdict reached", which WILL_FAIL cannot tell from
    # "rejected the defect".
    add_test(NAME Spectr-settings-render-mode-no-reflow-negative-control
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/settings_render_mode_no_reflow.py
            --receipt
            ${CMAKE_CURRENT_SOURCE_DIR}/docs/evidence/2026-09-15/SETTINGS-RENDER-MODE-no-reflow.json
            --plant fixed-reserve-too-small --expect-fail)
    set_tests_properties(Spectr-settings-render-mode-no-reflow-negative-control
        PROPERTIES TIMEOUT 60)
    # A SECOND plant, because the first exercises only the two "nothing moves"
    # rules and leaves the two rules about the reserve's SIZE proven by
    # nothing. This one pins every reserve below the text it has to hold,
    # identically in both captures: the panel moves not one pixel -- the first
    # two rules stay green -- while the taller sentence is clipped. That is the
    # case a box-against-box comparison reads as 0 and cannot see, which is why
    # the fit rule measures SHAPED text height instead.
    add_test(NAME Spectr-settings-render-mode-no-reflow-clipped-control
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/settings_render_mode_no_reflow.py
            --receipt
            ${CMAKE_CURRENT_SOURCE_DIR}/docs/evidence/2026-09-15/SETTINGS-RENDER-MODE-no-reflow.json
            --plant clipped-reserve --expect-fail)
    set_tests_properties(Spectr-settings-render-mode-no-reflow-clipped-control
        PROPERTIES TIMEOUT 60)
endif()

if(Python3_Interpreter_FOUND AND TARGET ${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone)
    add_test(NAME Spectr-settings-render-mode-no-reflow-live
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/spectr-detectors/settings_render_mode_no_reflow.py
            --app $<TARGET_FILE:${SPECTR_NATIVE_PLUGIN_TARGET}_Standalone>
            --out-dir ${CMAKE_CURRENT_BINARY_DIR}/spectr-render-mode-reflow)
    set_tests_properties(Spectr-settings-render-mode-no-reflow-live PROPERTIES
        TIMEOUT 600
        RESOURCE_LOCK spectr_native_materialized_editor)
endif()

# macOS codesign treats arbitrary files under Contents/MacOS as nested code.
# Pulp emits control-shipping evidence beside each plugin binary for local
# inspection; relocate the AAX evidence into sealed Resources before signing.
if(APPLE AND TARGET ${SPECTR_NATIVE_AAX_TARGET})
    add_custom_command(TARGET ${SPECTR_NATIVE_AAX_TARGET} POST_BUILD
        COMMAND ${CMAKE_COMMAND}
            -DBUNDLE_CONTENTS=$<TARGET_FILE_DIR:${SPECTR_NATIVE_AAX_TARGET}>/..
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/relocate_aax_control_sidecars.cmake
        VERBATIM)
endif()

# ── Plugin targets ─────────────────────────────────────────────────────
endif()

if(SPECTR_BUILD_WEBVIEW_REFERENCE)
pulp_add_plugin(SpectrWebViewReference
    FORMATS         VST3 AU CLAP Standalone
    PLUGIN_NAME     "Spectr WebView Reference"
    BUNDLE_ID       "com.pulp.spectr.webview-reference"
    MANUFACTURER    "Pulp"
    VERSION         "${PROJECT_VERSION}"
    CATEGORY        Effect
    PLUGIN_CODE     "SpWR"
    MANUFACTURER_CODE "Pulp"
    AAX_PRODUCT_CODE "SpeP"
    AAX_NATIVE_CODE "Spec"
    DESIGN_WIDTH      ${SPECTR_HOST_PREFERRED_WIDTH}
    DESIGN_HEIGHT     ${SPECTR_HOST_PREFERRED_HEIGHT}
    DESIGN_MIN_WIDTH  ${SPECTR_HOST_MIN_WIDTH}
    DESIGN_MIN_HEIGHT ${SPECTR_HOST_MIN_HEIGHT}
    DESIGN_MAX_WIDTH  ${SPECTR_HOST_MAX_WIDTH}
    DESIGN_MAX_HEIGHT ${SPECTR_HOST_MAX_HEIGHT}
)

# Attach our sources + include path to each Spectr plugin target that pulp
# generated. Targets are named Spectr_VST3 / Spectr_AU / Spectr_CLAP /
# Spectr_Standalone.
foreach(fmt VST3 AU CLAP Standalone)
    set(tgt SpectrWebViewReference_${fmt})
    if(TARGET ${tgt})
        target_sources(${tgt} PRIVATE ${SPECTR_SOURCES})
        target_include_directories(${tgt} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include
        )
        target_link_libraries(${tgt} PRIVATE spectr_editor_assets)
        target_compile_definitions(${tgt} PRIVATE
            SPECTR_WEBVIEW_REFERENCE=1
            SPECTR_AUTHORED_DESIGN_W=${SPECTR_AUTHORED_WIDTH}
            SPECTR_AUTHORED_DESIGN_H=${SPECTR_AUTHORED_HEIGHT}
            SPECTR_HOST_PREFERRED_W=${SPECTR_HOST_PREFERRED_WIDTH}
            SPECTR_HOST_PREFERRED_H=${SPECTR_HOST_PREFERRED_HEIGHT}
            SPECTR_HOST_MIN_W=${SPECTR_HOST_MIN_WIDTH}
            SPECTR_HOST_MIN_H=${SPECTR_HOST_MIN_HEIGHT}
            SPECTR_HOST_MAX_W=${SPECTR_HOST_MAX_WIDTH}
            SPECTR_HOST_MAX_H=${SPECTR_HOST_MAX_HEIGHT}
            SPECTR_EDITOR_BACKGROUND_RGB=${SPECTR_EDITOR_BACKGROUND_RGB}
            SPECTR_FFT_SIZE=${SPECTR_FFT_SIZE}
            SPECTR_ANALYSIS_HOP=${SPECTR_ANALYSIS_HOP}
        )
    endif()
endforeach()
endif()

# The standalone Windows app owns a native editor window.  CMake defaults
# executable targets to the console subsystem on Windows, which causes a
# terminal window to flash when Spectr.exe is launched and makes the app exit
# path look like a failed console command.  Keep plugin targets unchanged and
# mark only the standalone target as a GUI subsystem executable.
if(WIN32 AND TARGET Spectr_Standalone)
    target_sources(Spectr_Standalone PRIVATE
        src/ui/windows_standalone_host.cpp)
    set_target_properties(Spectr_Standalone PROPERTIES WIN32_EXECUTABLE TRUE)
    # Pulp's plugin target helper supplies a console subsystem linker option
    # for its shared standalone template.  Put the app-specific GUI option on
    # the final target as well so the executable has no console subsystem even
    # when that helper option is present in the generated link rule.
    target_link_options(Spectr_Standalone PRIVATE /SUBSYSTEM:WINDOWS)
endif()

# Freeze taps through the built AU v2 component, the way a host drives it.
# The probe registers the bundle in-process (nothing is installed), renders
# loud programme material offline (no audio device is opened), toggles Freeze
# with AudioUnitSetParameter at many moments, and scores every engage and
# release against an unpressed render: discontinuity, fade overshoot,
# dropout, the cost of the render calls the edge lands in against the
# costliest call without Freeze, and TailTime notifications raised from the
# render thread. The headless click tests could not see what a host saw: an
# engage that did several milliseconds of work in one callback, past a
# 128-frame buffer's real-time budget, so a live host dropped that buffer.
if(APPLE AND TARGET ${SPECTR_NATIVE_AU_TARGET})
    # Intensity and Auto Gain as a DAW sees them: parameter info, scheduled
    # automation playback (smoothness vs the LFO yardstick), a set-parameter
    # jump, and Auto Gain's level, all through the built AU in-process.
    # The probe renders blocks back to back, faster than the mask-design
    # worker is scheduled on a loaded machine, so it waits after each block
    # for that worker's backlog to drain -- the pacing a real-time host gives
    # it. The counter is read-only and lock-free (mask_renderer.hpp).
    target_link_options(${SPECTR_NATIVE_AU_TARGET} PRIVATE
        "LINKER:-exported_symbol,_spectr_mask_design_backlog_v1"
        "LINKER:-exported_symbol,_spectr_param_sync_backlog_v1")
    add_executable(Spectr-au-level-probe tools/au_level_probe.cpp)
    target_link_libraries(Spectr-au-level-probe PRIVATE
        "-framework AudioToolbox" "-framework AudioUnit" "-framework CoreFoundation")
    add_dependencies(Spectr-au-level-probe ${SPECTR_NATIVE_AU_TARGET})
    add_test(NAME Spectr-au-level-host
        COMMAND Spectr-au-level-probe
            --bundle "${CMAKE_BINARY_DIR}/AU/${SPECTR_NATIVE_PLUGIN_NAME}.component")
    set_tests_properties(Spectr-au-level-host PROPERTIES TIMEOUT 300)
    find_package(ZLIB REQUIRED)
    add_executable(Spectr-au-freeze-probe tools/au_freeze_probe.cpp)
    target_include_directories(Spectr-au-freeze-probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(Spectr-au-freeze-probe PRIVATE ZLIB::ZLIB
        "-framework AudioToolbox" "-framework AudioUnit" "-framework CoreFoundation")
    add_dependencies(Spectr-au-freeze-probe ${SPECTR_NATIVE_AU_TARGET})

    if(SPECTR_ENABLE_TEST_SEAMS)
        add_executable(Spectr-au-probe-state-test test/test_au_probe_state.cpp)
        target_link_libraries(Spectr-au-probe-state-test PRIVATE
            Catch2::Catch2WithMain Pulp::format-core ZLIB::ZLIB
            "-framework AudioToolbox" "-framework AudioUnit" "-framework CoreFoundation")
        # The released SDK can predate the compact encoder.
        set(_spectr_au_header "${Pulp_DIR}/../../../include/pulp/format/au_v2_common.hpp")
        if(EXISTS "${_spectr_au_header}")
            file(STRINGS "${_spectr_au_header}" _spectr_compact_state
                REGEX "^namespace compact_state")
            if(_spectr_compact_state)
                target_compile_definitions(Spectr-au-probe-state-test PRIVATE SPECTR_HAS_PULP_COMPACT_STATE)
                target_link_libraries(Spectr-au-probe-state-test PRIVATE Pulp::ausdk)
            endif()
        endif()
        add_test(NAME Spectr-au-probe-state COMMAND Spectr-au-probe-state-test)
    endif()
    set(_spectr_au_bundle "${CMAKE_BINARY_DIR}/AU/${SPECTR_NATIVE_PLUGIN_NAME}.component")
    # A short Length (1/16 bar: 125 ms at the probe's 120 BPM) holds the
    # spectrum: the engage's spectral pre-roll is what these two measure.
    add_test(NAME Spectr-au-freeze-host
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --length 1/16 --block 128 --taps 6 --repeat 3 --max-cost-ratio 6
            --forbid-render-notifications --quiet)
    add_test(NAME Spectr-au-freeze-host-mixing
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --length 1/16 --mode mixing --sr 44100 --block 256 --taps 6 --repeat 3
            --max-cost-ratio 6 --forbid-render-notifications --quiet)
    # The default Length, 1 bar (2 s), loops the audio itself: the engage (a
    # seam search and a copy of 2 s of audio, spread over a hop) must stay
    # inside the same budget.
    add_test(NAME Spectr-au-freeze-host-loop
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --block 128 --taps 6 --repeat 3 --max-cost-ratio 6
            --forbid-render-notifications --quiet)
    # 8 bars (16 s) is longer than the loop memory prepare() sets up: the
    # bigger rings are built on the storage worker and adopted between
    # hops, so no render call may pay for them.
    add_test(NAME Spectr-au-freeze-host-long-loop
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --length 8 --block 128 --taps 6 --repeat 3 --max-cost-ratio 6
            --forbid-render-notifications --quiet)
    # The click probes above score each edge against an unpressed control,
    # so a freeze that never reaches the output passes them: there is no
    # edge to click. The hold-presence check asks what the held sound IS --
    # chord A held after the input moved to chord B, against the same render
    # unpressed -- in each Latency mode, so a renderer that drops the freeze
    # source fails it.
    add_test(NAME Spectr-au-freeze-hold-tracking
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --hold-presence --mode tracking --block 128)
    add_test(NAME Spectr-au-freeze-hold-mixing
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --hold-presence --mode mixing --block 256)
    # Length end to end: a short Length holds only what sounds now, a 1-bar
    # Length loops the 2 s before the press. Its negative control restores
    # the probe's stale Custom index (4.0, from when there were 4 presets),
    # which silently selected 1/6 bar for every Length and must fail.
    add_test(NAME Spectr-au-freeze-hold-check
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --hold-check --mode tracking --block 128)
    add_test(NAME Spectr-au-freeze-hold-check-mixing
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --hold-check --mode mixing --block 256)
    add_test(NAME Spectr-au-freeze-hold-check-negative-control
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --hold-check --mode tracking --block 128)
    set_tests_properties(Spectr-au-freeze-hold-check-negative-control PROPERTIES
        ENVIRONMENT SPECTR_PROBE_PLANT_STALE_CUSTOM=1 WILL_FAIL TRUE)
    # The delay the built AU's audio has must equal kAudioUnitProperty_Latency,
    # which is what a host's delay compensation applies: Tracking, Mixing on
    # the CPU and Mixing on the GPU (paced, so the GPU worker delivers), at
    # 44.1 and 48 kHz and two block sizes. The negative control plants the
    # report one sample wrong and must fail.
    add_test(NAME Spectr-au-latency-tracking-44k-128
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --latency-check --mode tracking --sr 44100 --block 128)
    add_test(NAME Spectr-au-latency-mixing-cpu-48k-512
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --latency-check --mode mixing --sr 48000 --block 512)
    add_test(NAME Spectr-au-latency-mixing-cpu-44k-128
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --latency-check --mode mixing --sr 44100 --block 128)
    set(_spectr_au_latency_tests Spectr-au-latency-tracking-44k-128
        Spectr-au-latency-mixing-cpu-48k-512 Spectr-au-latency-mixing-cpu-44k-128)
    if(_spectr_tracking_gpu)
        add_test(NAME Spectr-au-latency-tracking-gpu-48k-128
            COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
                --latency-check --mode tracking --tracking-gpu --paced --sr 48000 --block 128)
        list(APPEND _spectr_au_latency_tests Spectr-au-latency-tracking-gpu-48k-128)
    endif()
    if(SPECTR_EXPERIMENTAL_SHARED_RENDERER)
        add_test(NAME Spectr-au-latency-mixing-gpu-48k-512
            COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
                --latency-check --mode mixing --gpu --paced --sr 48000 --block 512)
        add_test(NAME Spectr-au-latency-mixing-gpu-44k-128
            COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
                --latency-check --mode mixing --gpu --paced --sr 44100 --block 128)
        list(APPEND _spectr_au_latency_tests Spectr-au-latency-mixing-gpu-48k-512
            Spectr-au-latency-mixing-gpu-44k-128)
    endif()
    add_test(NAME Spectr-au-latency-negative-control
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --latency-check --mode mixing --sr 48000 --block 512 --latency-plant 1)
    set_tests_properties(Spectr-au-latency-negative-control PROPERTIES WILL_FAIL TRUE)
    set_tests_properties(${_spectr_au_latency_tests} Spectr-au-latency-negative-control
        PROPERTIES TIMEOUT 300 LABELS "au-host;latency" RESOURCE_LOCK pulp_gpu)
    # The first samples of a fresh stream through the built AU, both modes.
    add_test(NAME Spectr-au-stream-start-mixing
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --stream-start-check --mode mixing --block 512)
    add_test(NAME Spectr-au-stream-start-tracking
        COMMAND Spectr-au-freeze-probe --bundle "${_spectr_au_bundle}"
            --stream-start-check --mode tracking --block 128)
    set_tests_properties(Spectr-au-stream-start-mixing Spectr-au-stream-start-tracking
        PROPERTIES TIMEOUT 120 LABELS "au-host")
    set_tests_properties(Spectr-au-freeze-host Spectr-au-freeze-host-mixing
        Spectr-au-freeze-host-loop Spectr-au-freeze-host-long-loop
        Spectr-au-freeze-hold-tracking Spectr-au-freeze-hold-mixing
        Spectr-au-freeze-hold-check Spectr-au-freeze-hold-check-mixing
        Spectr-au-freeze-hold-check-negative-control
        PROPERTIES TIMEOUT 300 LABELS "freeze;au-host")

    # LFO routing automation through the same in-process AU host: an Amount
    # ramp written per render call and destination switches flipped
    # mid-render, sample-accurately scheduled, each edge scored for clicks and
    # render-call cost against a steady-routing control render.
    add_executable(Spectr-au-routes-probe tools/au_routes_probe.cpp)
    target_link_libraries(Spectr-au-routes-probe PRIVATE
        "-framework AudioToolbox" "-framework AudioUnit" "-framework CoreFoundation")
    add_dependencies(Spectr-au-routes-probe ${SPECTR_NATIVE_AU_TARGET})
    add_test(NAME Spectr-au-routes-host
        COMMAND Spectr-au-routes-probe --bundle "${_spectr_au_bundle}"
            --block 128 --max-cost-ratio 6)
    set_tests_properties(Spectr-au-routes-host
        PROPERTIES TIMEOUT 300 LABELS "modulation;au-host")
    # An offline bounce (kAudioUnitProperty_OfflineRender set, rendered back
    # to back) must equal a paced render of the same Intensity ramp and LFO
    # routes sample for sample; the second test is its negative control and
    # passes only when the unflagged bounce DIFFERS.
    add_test(NAME Spectr-au-offline-bounce-equivalence
        COMMAND Spectr-au-routes-probe --bundle "${_spectr_au_bundle}"
            --block 128 --offline-equivalence)
    add_test(NAME Spectr-au-offline-bounce-negative-control
        COMMAND Spectr-au-routes-probe --bundle "${_spectr_au_bundle}"
            --block 128 --offline-equivalence --no-offline-flag)
    set_tests_properties(Spectr-au-offline-bounce-equivalence
        Spectr-au-offline-bounce-negative-control
        PROPERTIES TIMEOUT 300 LABELS "modulation;au-host")
    set_tests_properties(Spectr-au-offline-bounce-negative-control
        PROPERTIES PASS_REGULAR_EXPRESSION "\nDIFFER\n")
    # The same equivalence with Auto Gain v2 on and the material changing
    # mid-render: its estimator's frame grid and per-sample targets must make
    # the bounce match the paced render sample for sample.
    add_test(NAME Spectr-au-offline-bounce-equivalence-auto-gain
        COMMAND Spectr-au-routes-probe --bundle "${_spectr_au_bundle}"
            --block 128 --offline-equivalence --auto-gain)
    set_tests_properties(Spectr-au-offline-bounce-equivalence-auto-gain
        PROPERTIES TIMEOUT 300 LABELS "modulation;au-host;autogain")
    # The offline flag's lifetime through the real AU entry: a host write
    # reaches a bounce one re-initialization later, survives a Reset, and is
    # gone the session after (a stuck flag makes realtime blocks wait).
    add_test(NAME Spectr-au-offline-flag-lifecycle
        COMMAND Spectr-au-routes-probe --bundle "${_spectr_au_bundle}"
            --offline-flag-lifecycle)
    set_tests_properties(Spectr-au-offline-flag-lifecycle
        PROPERTIES TIMEOUT 60 LABELS "modulation;au-host")

endif()

# Editor-open timeline through the built AU v2 component's Cocoa view, the
# call Logic makes: kAudioUnitProperty_CocoaUI -> view factory ->
# -uiViewForAudioUnit:withSize:. A host shows only its own window chrome for
# as long as that call runs (Logic: a header-only plug-in window), so the gate
# is the call's duration and the size of the NSView it returns. Hosted
# in-process, never activated or focused, in a borderless window off every
# screen; no audio device is opened. Needs a window server and SKIPs (exit 4)
# without one. Warm opens only for the time gate: the first open of a freshly
# built binary also pays one-time dyld and Metal shader-cache costs. Since Pulp
# 0.907 the editor opens content-first: the call includes the document mount
# and the first frame (warm ~150 ms on an idle M5 Max, 225-320 ms under a
# build load of 50-80), so the budget is the mount's, with headroom for load.
if(APPLE AND TARGET ${SPECTR_NATIVE_AU_TARGET})
    add_executable(Spectr-editor-open-probe tools/editor_open_probe.mm)
    target_link_libraries(Spectr-editor-open-probe PRIVATE
        "-framework AppKit" "-framework AudioToolbox" "-framework AudioUnit"
        "-framework CoreGraphics" "-framework ImageIO" "-framework Metal"
        "-framework QuartzCore")
    add_dependencies(Spectr-editor-open-probe ${SPECTR_NATIVE_AU_TARGET})
    add_test(NAME Spectr-au-editor-open
        COMMAND Spectr-editor-open-probe
            --bundle "${CMAKE_BINARY_DIR}/AU/${SPECTR_NATIVE_PLUGIN_NAME}.component"
            --opens 3 --settle-ms 600 --min-width ${SPECTR_HOST_PREFERRED_WIDTH}
            --min-height ${SPECTR_HOST_PREFERRED_HEIGHT} --max-warm-factory-ms 600)
    set_tests_properties(Spectr-au-editor-open PROPERTIES
        TIMEOUT 120 SKIP_RETURN_CODE 4 LABELS "au-host;editor-open"
        RESOURCE_LOCK spectr_native_materialized_editor)
    # The editor opens on Spectr's own background: every presented frame, from
    # view creation until the UI is stable, is either that background (plus
    # chrome already in its final place) or the settled UI, and the backing
    # layer the DAW shows before the first frame is that colour too. Read back
    # from each presented drawable on the GPU (never a screenshot), cold and
    # warm, at the preferred and the minimum host size. The SDK default navy
    # this replaces fails it on every open.
    foreach(_spectr_first_frame_size PREFERRED MIN)
        set(_spectr_first_frame_args)
        if(_spectr_first_frame_size STREQUAL "MIN")
            set(_spectr_first_frame_args --view-size
                "${SPECTR_HOST_MIN_WIDTH}x${SPECTR_HOST_MIN_HEIGHT}")
        endif()
        string(TOLOWER "${_spectr_first_frame_size}" _spectr_first_frame_name)
        string(SUBSTRING "${SPECTR_EDITOR_BACKGROUND_RGB}" 2 6 _spectr_first_frame_rgb)
        add_test(NAME Spectr-au-editor-first-frame-${_spectr_first_frame_name}
            COMMAND Spectr-editor-open-probe
                --bundle "${CMAKE_BINARY_DIR}/AU/${SPECTR_NATIVE_PLUGIN_NAME}.component"
                --opens 3 --settle-ms 600 ${_spectr_first_frame_args}
                --capture-frames "${CMAKE_BINARY_DIR}/first-frames/${_spectr_first_frame_name}"
                --settled-bg ${_spectr_first_frame_rgb}
                --expect-first-rgb ${_spectr_first_frame_rgb}
                --expect-first-ui
                --max-offbrand-frames 0)
        set_tests_properties(Spectr-au-editor-first-frame-${_spectr_first_frame_name} PROPERTIES
            TIMEOUT 180 SKIP_RETURN_CODE 4 LABELS "au-host;editor-open"
            RESOURCE_LOCK spectr_native_materialized_editor
            FIXTURES_REQUIRED spectr_first_frame_dirs)
    endforeach()
    # The content-first contract has a control: the SDK's view-first order
    # (the empty background before the document) must fail --expect-first-ui.
    add_test(NAME Spectr-au-editor-first-frame-view-first-control
        COMMAND Spectr-editor-open-probe
            --bundle "${CMAKE_BINARY_DIR}/AU/${SPECTR_NATIVE_PLUGIN_NAME}.component"
            --opens 1 --settle-ms 600 --pixels --expect-first-ui)
    set_tests_properties(Spectr-au-editor-first-frame-view-first-control PROPERTIES
        ENVIRONMENT PULP_EDITOR_OPEN=view-first WILL_FAIL TRUE
        TIMEOUT 120 SKIP_RETURN_CODE 4 LABELS "au-host;editor-open"
        RESOURCE_LOCK spectr_native_materialized_editor)
    # Out-of-process variant (AUHostingService + remote view controller). Not a
    # ctest: it needs the component installed where AUHostingService finds it.
    add_executable(Spectr-editor-open-oop-probe tools/editor_open_oop_probe.mm)
    set_source_files_properties(tools/editor_open_oop_probe.mm PROPERTIES
        COMPILE_OPTIONS "-fno-objc-arc")
    target_link_libraries(Spectr-editor-open-oop-probe PRIVATE
        "-framework AppKit" "-framework AudioToolbox" "-framework CoreAudioKit"
        "-framework CoreGraphics" "-framework ImageIO" "-framework QuartzCore")
    add_test(NAME Spectr-au-editor-first-frame-dirs
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "${CMAKE_BINARY_DIR}/first-frames/preferred" "${CMAKE_BINARY_DIR}/first-frames/min")
    set_tests_properties(Spectr-au-editor-first-frame-dirs PROPERTIES
        FIXTURES_SETUP spectr_first_frame_dirs)
endif()

# Artifact-level host proof: load the built CLAP, VST3 and AU through
# Pulp::host and run real audio across each binary boundary. This is
# deliberately separate from Spectr-test's in-process Processor fixtures.
if((TARGET ${SPECTR_NATIVE_CLAP_TARGET} OR TARGET ${SPECTR_NATIVE_VST3_TARGET} OR
    TARGET ${SPECTR_NATIVE_AU_TARGET} OR
    TARGET SpectrWebViewReference_CLAP OR TARGET SpectrWebViewReference_VST3) AND
   TARGET Pulp::host AND SPECTR_ENABLE_TEST_SEAMS)
    # Same browser-free selection as Spectr-test: a cutover SDK has no WebView
    # editor to link against.
    add_executable(Spectr-artifact-test
        test/test_built_clap.cpp
        test/test_clap_flush_parity.cpp
        ${SPECTR_TEST_SOURCES})
    spectr_add_vellum_app_updates(Spectr-artifact-test)
    target_link_libraries(Spectr-artifact-test PRIVATE
        Pulp::host ${_spectr_test_ui_libraries}
        Catch2::Catch2WithMain ${SPECTR_TEST_ASSET_TARGET})
    target_include_directories(Spectr-artifact-test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_definitions(Spectr-artifact-test PRIVATE
        $<$<NOT:$<BOOL:${SPECTR_SDK_HAS_WEBVIEW}>>:SPECTR_NATIVE_EDITOR=1>
        ${_spectr_test_ui_definitions}
        SPECTR_AUTHORED_DESIGN_W=${SPECTR_AUTHORED_WIDTH}
        SPECTR_AUTHORED_DESIGN_H=${SPECTR_AUTHORED_HEIGHT}
        SPECTR_HOST_PREFERRED_W=${SPECTR_HOST_PREFERRED_WIDTH}
        SPECTR_HOST_PREFERRED_H=${SPECTR_HOST_PREFERRED_HEIGHT}
        SPECTR_HOST_MIN_W=${SPECTR_HOST_MIN_WIDTH}
        SPECTR_HOST_MIN_H=${SPECTR_HOST_MIN_HEIGHT}
        SPECTR_HOST_MAX_W=${SPECTR_HOST_MAX_WIDTH}
        SPECTR_HOST_MAX_H=${SPECTR_HOST_MAX_HEIGHT}
        SPECTR_EDITOR_BACKGROUND_RGB=${SPECTR_EDITOR_BACKGROUND_RGB}
        SPECTR_EXPECTED_LATENCY=${SPECTR_PROCESSING_LATENCY}
        SPECTR_FFT_SIZE=${SPECTR_FFT_SIZE}
        SPECTR_ANALYSIS_HOP=${SPECTR_ANALYSIS_HOP}
        SPECTR_TEST_EXPECTED_NAME="${SPECTR_NATIVE_PLUGIN_NAME}")
    if(TARGET ${SPECTR_NATIVE_CLAP_TARGET})
        target_compile_definitions(Spectr-artifact-test PRIVATE
            SPECTR_HAVE_TEST_CLAP=1
            SPECTR_TEST_CLAP_PATH="${CMAKE_BINARY_DIR}/CLAP/${SPECTR_NATIVE_PLUGIN_NAME}.clap")
        add_dependencies(Spectr-artifact-test ${SPECTR_NATIVE_CLAP_TARGET})
    endif()
    if(TARGET ${SPECTR_NATIVE_VST3_TARGET})
        # Windows emits the VST3 entry as a DLL. The other platforms emit a
        # bundle directory, so point the cross-platform host test at the
        # platform's actual loadable artifact.
        set(SPECTR_TEST_VST3_PATH
            "${CMAKE_BINARY_DIR}/VST3/${SPECTR_NATIVE_PLUGIN_NAME}.vst3")
        if(WIN32)
            set(SPECTR_TEST_VST3_PATH
                "${CMAKE_BINARY_DIR}/VST3/${SPECTR_NATIVE_PLUGIN_NAME}.dll")
        endif()
        target_compile_definitions(Spectr-artifact-test PRIVATE
            SPECTR_HAVE_TEST_VST3=1
            SPECTR_TEST_VST3_PATH="${SPECTR_TEST_VST3_PATH}")
        add_dependencies(Spectr-artifact-test ${SPECTR_NATIVE_VST3_TARGET})
    endif()
    if(TARGET ${SPECTR_NATIVE_AU_TARGET} AND APPLE)
        # The AU case reaches its bundle through AudioComponentRegister rather
        # than a path, so it needs the two frameworks that own that registry and
        # the bundle it reads the component's declared identity from. The
        # triplet below is the same one the acceptance gate's
        # `auval -v aufx Spec Pulp` uses; the test asserts the built bundle's
        # Info.plist still declares exactly this, so the two cannot drift apart.
        target_compile_definitions(Spectr-artifact-test PRIVATE
            SPECTR_HAVE_TEST_AU=1
            SPECTR_TEST_AU_PATH="${CMAKE_BINARY_DIR}/AU/${SPECTR_NATIVE_PLUGIN_NAME}.component"
            SPECTR_TEST_AU_TYPE="aufx"
            SPECTR_TEST_AU_SUBTYPE="${SPECTR_NATIVE_PLUGIN_CODE}"
            SPECTR_TEST_AU_MANUFACTURER="${SPECTR_NATIVE_MANUFACTURER_CODE}")
        target_link_libraries(Spectr-artifact-test PRIVATE
            "-framework AudioToolbox" "-framework CoreFoundation")
        add_dependencies(Spectr-artifact-test ${SPECTR_NATIVE_AU_TARGET})

        # A host that changes a band by WRITING the parameter instead of
        # sending an event -- an AU generic control, a plain
        # AudioUnitSetParameter -- used to leave the adoption entirely to
        # Spectr's sync worker, which is a thread. That made the audible
        # result depend on the worker being scheduled rather than on samples
        # processed, and the AU case above lost that race roughly one run in
        # eight, at the mute assertion or at the unmute one depending on which
        # write the worker was late for. A flaky row is worse than a missing
        # one: it reads as a regression in whatever PR happens to catch it.
        #
        # This row holds the worker back for 200 ms -- far longer than the
        # whole render takes -- so the case can only pass if the audio path
        # reaches the store on its own. It is the negative control made
        # permanent: against the pre-fix processor it fails EVERY run, and it
        # is the only form in which that can be asserted at all, since the
        # defect is a race no ordinary run reproduces on demand.
        add_test(NAME Spectr-au-param-write-without-sync-worker
            COMMAND Spectr-artifact-test
                "Pulp host loads and processes the built Spectr AU artifact")
        set_tests_properties(Spectr-au-param-write-without-sync-worker
            PROPERTIES
                ENVIRONMENT "SPECTR_TEST_PARAM_SYNC_STALL_MS=200"
                TIMEOUT 180)
    endif()
    if(TARGET SpectrWebViewReference_CLAP)
        target_compile_definitions(Spectr-artifact-test PRIVATE
            SPECTR_HAVE_WEBVIEW_REFERENCE_TEST_CLAP=1
            SPECTR_WEBVIEW_REFERENCE_TEST_CLAP_PATH="${CMAKE_BINARY_DIR}/CLAP/Spectr WebView Reference.clap")
        add_dependencies(Spectr-artifact-test SpectrWebViewReference_CLAP)
    endif()
    if(TARGET SpectrWebViewReference_VST3)
        target_compile_definitions(Spectr-artifact-test PRIVATE
            SPECTR_HAVE_WEBVIEW_REFERENCE_TEST_VST3=1
            SPECTR_WEBVIEW_REFERENCE_TEST_VST3_PATH="${CMAKE_BINARY_DIR}/VST3/Spectr WebView Reference.vst3")
        add_dependencies(Spectr-artifact-test SpectrWebViewReference_VST3)
    endif()
    catch_discover_tests(Spectr-artifact-test)
    # The built CLAP/VST3 latency check with the report planted one sample
    # wrong: the measurement must reject it.
    add_test(NAME Spectr-artifact-latency-negative-control
        COMMAND Spectr-artifact-test "[latency-artifact]")
    set_tests_properties(Spectr-artifact-latency-negative-control PROPERTIES
        ENVIRONMENT SPECTR_LATENCY_PLANT_OFFSET=1 WILL_FAIL TRUE TIMEOUT 300)
endif()

# Third-party validators over the exact built bundles: clap-validator
# (--in-process, the mode Spectr 1.0.7 RC1 failed state-reproducibility-flush
# in) and pluginval at strictness 5 without GUI tests. Registered whether or
# not the tools are installed, so the acceptance pattern list always finds the
# rows; a machine without the tool reports SKIP (exit 77), never PASS.
if(Python3_Interpreter_FOUND)
    add_test(NAME Spectr-plugin-validator-controls
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/ci/run_plugin_validator.py --self-test)
    set_tests_properties(Spectr-plugin-validator-controls PROPERTIES TIMEOUT 60)
    if(TARGET ${SPECTR_NATIVE_CLAP_TARGET})
        add_test(NAME Spectr-clap-validator
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/ci/run_plugin_validator.py clap
                "${CMAKE_BINARY_DIR}/CLAP/${SPECTR_NATIVE_PLUGIN_NAME}.clap"
                --log "${CMAKE_BINARY_DIR}/validators/clap-validator.txt")
        set_tests_properties(Spectr-clap-validator PROPERTIES
            SKIP_RETURN_CODE 77 TIMEOUT 600 ENVIRONMENT "PULP_AUDIO_DEVICE=null")
    endif()
    if(TARGET ${SPECTR_NATIVE_VST3_TARGET})
        add_test(NAME Spectr-pluginval-vst3
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/ci/run_plugin_validator.py vst3
                "${CMAKE_BINARY_DIR}/VST3/${SPECTR_NATIVE_PLUGIN_NAME}.vst3"
                --log "${CMAKE_BINARY_DIR}/validators/pluginval-vst3.txt")
        set_tests_properties(Spectr-pluginval-vst3 PROPERTIES
            SKIP_RETURN_CODE 77 TIMEOUT 900 ENVIRONMENT "PULP_AUDIO_DEVICE=null")
    endif()
endif()

# The standalone artifact fixture includes pulp/view/screenshot_compare.hpp,
# which is unavailable when the SDK's UI is provided by Vellum even though the
# compatibility Pulp::view umbrella target still exists. Keep this legacy-view
# fixture out of the Vellum-only seam graph until it has a Vellum-native port.
if(TARGET ${SPECTR_NATIVE_STANDALONE_TARGET} AND TARGET Pulp::platform AND TARGET Pulp::view AND NOT PULP_SDK_UI_FROM_VELLUM AND SPECTR_ENABLE_TEST_SEAMS)
    add_executable(Spectr-native-standalone-artifact-test
        test/test_built_standalone.cpp)
    target_link_libraries(Spectr-native-standalone-artifact-test PRIVATE
        Pulp::platform Pulp::view Catch2::Catch2WithMain)
    target_compile_definitions(Spectr-native-standalone-artifact-test PRIVATE
        SPECTR_TEST_STANDALONE_PATH="$<TARGET_FILE:${SPECTR_NATIVE_STANDALONE_TARGET}>"
        SPECTR_HOST_PREFERRED_W=${SPECTR_HOST_PREFERRED_WIDTH}
        SPECTR_HOST_PREFERRED_H=${SPECTR_HOST_PREFERRED_HEIGHT})
    add_dependencies(Spectr-native-standalone-artifact-test
        ${SPECTR_NATIVE_STANDALONE_TARGET})
    catch_discover_tests(Spectr-native-standalone-artifact-test
        TEST_PREFIX "native: ")
endif()

# Standalone artifact proof: launch the exact packaged executable headlessly,
# capture its real GPU back buffer, and verify screenshot-only mode stays clear
# of the audio device. This is intentionally downstream of the CLI/DSP suite.
if(TARGET SpectrWebViewReference_Standalone AND TARGET Pulp::platform AND TARGET Pulp::view AND NOT PULP_SDK_UI_FROM_VELLUM AND SPECTR_ENABLE_TEST_SEAMS)
    add_executable(Spectr-standalone-artifact-test
        test/test_built_standalone.cpp)
    target_link_libraries(Spectr-standalone-artifact-test PRIVATE
        Pulp::platform Pulp::view Catch2::Catch2WithMain)
    target_compile_definitions(Spectr-standalone-artifact-test PRIVATE
        SPECTR_TEST_STANDALONE_PATH="$<TARGET_FILE:SpectrWebViewReference_Standalone>"
        SPECTR_HOST_PREFERRED_W=${SPECTR_HOST_PREFERRED_WIDTH}
        SPECTR_HOST_PREFERRED_H=${SPECTR_HOST_PREFERRED_HEIGHT})
    add_dependencies(Spectr-standalone-artifact-test SpectrWebViewReference_Standalone)
    catch_discover_tests(Spectr-standalone-artifact-test)
endif()

# The zero-latency render path must read no clock. A schedule expressed in
# samples is correct at any render speed by construction; one that consults
# wall-clock time is correct only while the host paces at real time, and two of
# Spectr's three formats never learn that it has stopped doing so. The scanner
# carries its own positive control and exits 2 (NO VERDICT, which CTest reports
# as a failure, never a pass) if that control does not fire — so a clean result
# from it is a reading of the source and not of a broken instrument.
add_test(NAME Spectr-render-path-clock
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/ci/check_render_path_clock.py
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mask_renderer.cpp)
set_tests_properties(Spectr-render-path-clock PROPERTIES TIMEOUT 60)

# The same scan over the product's own audio callback, which is where the
# renderer a mode switch installs is actually adopted. Retiring a renderer
# underneath a running audio thread is the kind of handshake that invites a
# lock or a timestamp, so the adoption code is inside the scanned region and
# this row is what keeps it there. The region deliberately stops before the
# modulated-field publication, whose steady_clock read stamps a UI snapshot no
# audio sample depends on.
add_test(NAME Spectr-render-path-clock-product
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/ci/check_render_path_clock.py
        ${CMAKE_CURRENT_SOURCE_DIR}/src/spectr.cpp)
set_tests_properties(Spectr-render-path-clock-product PROPERTIES TIMEOUT 60)

# The freeze source runs inside both renderers' audio path, so its block and
# hop code is held to the same rule.
add_test(NAME Spectr-render-path-clock-freeze
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/ci/check_render_path_clock.py
        ${CMAKE_CURRENT_SOURCE_DIR}/include/spectr/freeze_source.hpp)
set_tests_properties(Spectr-render-path-clock-freeze PROPERTIES TIMEOUT 60)

# Auto Gain v2 runs inside the wet-source stage of both renderers and in the
# product's gain loop: its loudness-compensation unit and Spectr's adapter are
# held to the same rule.
add_test(NAME Spectr-render-path-clock-loudness-compensation
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/ci/check_render_path_clock.py
        ${CMAKE_CURRENT_SOURCE_DIR}/include/spectr/upstream/loudness_compensation.hpp)
add_test(NAME Spectr-render-path-clock-auto-gain
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/ci/check_render_path_clock.py
        ${CMAKE_CURRENT_SOURCE_DIR}/include/spectr/auto_gain_material.hpp)
set_tests_properties(Spectr-render-path-clock-loudness-compensation
    Spectr-render-path-clock-auto-gain PROPERTIES TIMEOUT 60)

# The merge driver for the materialized editor document. That artifact is one
# minified line, so git's default merge conflicts on ANY two changes to it --
# four PRs paid for that on 2026-09-15 alone. The driver merges its decoded
# `html` payload and refuses whatever it cannot compose; this row is what keeps
# it honest, because a merge tool that quietly takes one side still exits 0.
# The suite replays real conflicting commits out of this repo's own history,
# asserts the specific content each side contributed, and pairs every mergeable
# fixture with a control proving git's default merge really does conflict on it.
# Pure Python against the checked-in artifact: no binary, no node, no network.
if(Python3_Interpreter_FOUND)
    add_test(NAME Spectr-materialized-merge-driver
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/git/test_merge_materialized_runtime.py)
    set_tests_properties(Spectr-materialized-merge-driver PROPERTIES TIMEOUT 120)
    # WP-1's parser-backed authored-source gate resolves the complete App
    # closure and freezes its browser host runtime surface.  It is pure
    # Python/Node against the checked-in artifact, so it needs no SDK or
    # native target and can run before the product build on a clean runner.
    add_test(NAME Spectr-wp1-full-app-runtime-surface
        COMMAND ${Python3_EXECUTABLE} -u
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_wp1_full_app_runtime_surface.py)
    set_tests_properties(Spectr-wp1-full-app-runtime-surface PROPERTIES TIMEOUT 300)
    # Execute the complete authored App closure in a deterministic staging VM.
    # This remains separate from browser/native parity and production cutover.
    add_test(NAME Spectr-wp1-full-app-import-mount
        COMMAND ${Python3_EXECUTABLE} -u
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_wp1_full_app_import_mount.py)
    set_tests_properties(Spectr-wp1-full-app-import-mount PROPERTIES TIMEOUT 300)
    # The native services use the renderer-neutral `pulp.postMessage` seam.
    # Keep generated commands aligned with the C++ handlers, then verify the
    # checked-in inline facade is the one embedded in the maintained service.
    # Materialized runtime replay has its own synchronization check above.
    add_test(NAME Spectr-wp1-runtime-client-contract
        COMMAND ${Python3_EXECUTABLE} -u
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_spectr_runtime_client_contract.py)
    set_tests_properties(Spectr-wp1-runtime-client-contract PROPERTIES TIMEOUT 60)
    add_test(NAME Spectr-runtime-client-inline-sync
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/sync_generated_runtime_client.py --check)
    set_tests_properties(Spectr-runtime-client-inline-sync PROPERTIES TIMEOUT 30)
else()
    message(STATUS
        "Spectr: Python3 interpreter not found; "
        "Spectr-materialized-merge-driver is NOT registered")
endif()

# Only the CLAP entry owns this diagnostic factory/export. Embedded CPU state
# authors in Spectr-artifact-test retain their ordinary compilation contract.
if(APPLE AND _spectr_tracking_gpu AND TARGET ${SPECTR_NATIVE_CLAP_TARGET})
    # A manually supplied candidate path is required at run time. Keeping the
    # host as a small standalone target lets release acceptance load the exact
    # copied .clap under test without installing it or touching host user data.
    add_executable(Spectr-tracking-gpu-clap-host EXCLUDE_FROM_ALL
        test/test_tracking_gpu_clap.cpp)
    target_include_directories(Spectr-tracking-gpu-clap-host PRIVATE
        "${PULP_CLAP_INCLUDE_DIR}")
    target_link_libraries(Spectr-tracking-gpu-clap-host PRIVATE ZLIB::ZLIB ${CMAKE_DL_LIBS})
endif()

if(SPECTR_SHARED_NATIVE_HOST_PROBE)
    if(NOT APPLE OR NOT TARGET ${SPECTR_NATIVE_CLAP_TARGET})
        message(FATAL_ERROR "Shared native host probe requires macOS CLAP")
    endif()
    target_compile_definitions(${SPECTR_NATIVE_CLAP_TARGET} PRIVATE SPECTR_SHARED_NATIVE_HOST_PROBE=1)
    target_link_options(${SPECTR_NATIVE_CLAP_TARGET} PRIVATE "LINKER:-exported_symbol,_spectr_shared_host_probe_v1"
        "LINKER:-exported_symbol,_spectr_shared_host_probe_v2")
    add_executable(Spectr-shared-clap-host EXCLUDE_FROM_ALL test/test_shared_clap_host.cpp)
    target_include_directories(Spectr-shared-clap-host PRIVATE include "${PULP_CLAP_INCLUDE_DIR}")
    target_compile_definitions(Spectr-shared-clap-host PRIVATE
        SPECTR_HOST_EXPECTED_NAME="${SPECTR_NATIVE_PLUGIN_NAME}"
        SPECTR_HOST_EXPECTED_ID="${SPECTR_NATIVE_BUNDLE_ID}"
        SPECTR_HOST_FFT=${SPECTR_FFT_SIZE} SPECTR_HOST_HOP=${SPECTR_ANALYSIS_HOP})
    target_link_libraries(Spectr-shared-clap-host PRIVATE Pulp::audio-analysis ${CMAKE_DL_LIBS})
    add_dependencies(Spectr-shared-clap-host ${SPECTR_NATIVE_CLAP_TARGET})
    add_test(NAME Spectr-shared-clap-host
        COMMAND Spectr-shared-clap-host $<TARGET_FILE:${SPECTR_NATIVE_CLAP_TARGET}>)
    set_tests_properties(Spectr-shared-clap-host PROPERTIES TIMEOUT 120 RESOURCE_LOCK pulp_gpu)
    add_executable(Spectr-shared-host-contract EXCLUDE_FROM_ALL test/test_shared_host_contract.cpp)
    target_include_directories(Spectr-shared-host-contract PRIVATE include)
    add_test(NAME Spectr-shared-host-contract COMMAND Spectr-shared-host-contract)
endif()

if(SPECTR_ENABLE_TEST_SEAMS)
    add_executable(Spectr-tracking-gpu-test EXCLUDE_FROM_ALL test/test_tracking_gpu.cpp)
    spectr_configure_native_target(Spectr-tracking-gpu-test)
    target_compile_definitions(Spectr-tracking-gpu-test PRIVATE
        $<$<BOOL:${SPECTR_EXPERIMENTAL_SHARED_RENDERER}>:SPECTR_EXPERIMENTAL_SHARED_RENDERER=1>)
    target_link_libraries(Spectr-tracking-gpu-test PRIVATE ${SPECTR_NATIVE_CORE_TARGET} Catch2::Catch2WithMain)
    add_test(NAME Spectr-tracking-gpu COMMAND Spectr-tracking-gpu-test "~[refusal]")
    add_test(NAME Spectr-tracking-gpu-refusal COMMAND Spectr-tracking-gpu-test "[refusal]")
    set_tests_properties(Spectr-tracking-gpu-refusal PROPERTIES
        ENVIRONMENT SPECTR_FORCE_TRACKING_GPU_REFUSAL=1 TIMEOUT 60 RESOURCE_LOCK pulp_gpu)
    set_tests_properties(Spectr-tracking-gpu PROPERTIES TIMEOUT 120 RESOURCE_LOCK pulp_gpu)
endif()

# Public diagnostics must work in a probe-OFF native consumer as well as tests.
add_executable(Spectr-gpu-audio-status-test EXCLUDE_FROM_ALL test/test_gpu_audio_status.cpp)
spectr_configure_native_target(Spectr-gpu-audio-status-test)
target_compile_definitions(Spectr-gpu-audio-status-test PRIVATE
    $<$<BOOL:${SPECTR_EXPERIMENTAL_SHARED_RENDERER}>:SPECTR_EXPERIMENTAL_SHARED_RENDERER=1>)
target_link_libraries(Spectr-gpu-audio-status-test PRIVATE ${SPECTR_NATIVE_CORE_TARGET})
add_test(NAME Spectr-gpu-audio-status COMMAND Spectr-gpu-audio-status-test)
set_tests_properties(Spectr-gpu-audio-status PROPERTIES TIMEOUT 120 RESOURCE_LOCK pulp_gpu)

# Every shipped artifact must name PROJECT_VERSION: each bundle's Info.plist,
# the AU component version integer, and the descriptor string compiled into
# the plugin binary that Settings > About displays. package.sh runs the same
# check against the finished installer with --pkg.
if(APPLE AND Python3_Interpreter_FOUND AND TARGET ${SPECTR_NATIVE_CLAP_TARGET}
   AND TARGET ${SPECTR_NATIVE_VST3_TARGET} AND TARGET ${SPECTR_NATIVE_AU_TARGET}
   AND TARGET ${SPECTR_NATIVE_STANDALONE_TARGET})
    # Spectr.app is checked only when it carries the product version: a
    # practice or preview build numbers the app alone differently (package.sh
    # checks that one against the installer with --app-build-version). Built
    # as a list rather than with empty generator expressions, which reach the
    # command line as "" arguments argparse rejects.
    set(_spectr_release_version_bundles
        --bundle ${CMAKE_BINARY_DIR}/AU/${SPECTR_NATIVE_PLUGIN_NAME}.component
        --bundle ${CMAKE_BINARY_DIR}/VST3/${SPECTR_NATIVE_PLUGIN_NAME}.vst3
        --bundle ${CMAKE_BINARY_DIR}/CLAP/${SPECTR_NATIVE_PLUGIN_NAME}.clap)
    if(SPECTR_APP_BUILD_VERSION STREQUAL "")
        list(APPEND _spectr_release_version_bundles
            --bundle ${CMAKE_BINARY_DIR}/${SPECTR_NATIVE_PLUGIN_NAME}.app)
    endif()
    add_test(NAME Spectr-release-version
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_release_version.py
            --expected ${PROJECT_VERSION}
            ${_spectr_release_version_bundles}
            --binary-version-bundle ${CMAKE_BINARY_DIR}/CLAP/${SPECTR_NATIVE_PLUGIN_NAME}.clap)
    set_tests_properties(Spectr-release-version PROPERTIES TIMEOUT 60)
    add_test(NAME Spectr-release-version-controls
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_release_version.py --self-test)
    set_tests_properties(Spectr-release-version-controls PROPERTIES TIMEOUT 60)
endif()

# Sparkle lives in Spectr.app and in no plug-in bundle; the update-feed tooling
# (What's New HTML, appcast signing/ordering checks) has its own controls.
if(APPLE AND Python3_Interpreter_FOUND)
    add_test(NAME Spectr-sparkle-controls
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/ship/check_sparkle.py --self-test)
    add_test(NAME Spectr-sparkle-release-tooling
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/ship/test_sparkle_release.py)
    # A release-numbered shipping app must read the release feed.
    add_test(NAME Spectr-sparkle-feed-policy
        COMMAND ${CMAKE_COMMAND} -P
            ${CMAKE_CURRENT_SOURCE_DIR}/test/sparkle_feed_policy_test.cmake)
    set_tests_properties(Spectr-sparkle-controls Spectr-sparkle-release-tooling
        Spectr-sparkle-feed-policy PROPERTIES TIMEOUT 60)
    if(SPECTR_SPARKLE_EMBEDDED AND TARGET ${SPECTR_NATIVE_CLAP_TARGET}
       AND TARGET ${SPECTR_NATIVE_VST3_TARGET} AND TARGET ${SPECTR_NATIVE_AU_TARGET})
        add_test(NAME Spectr-sparkle-bundles
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/ship/check_sparkle.py bundles
                --app ${CMAKE_BINARY_DIR}/${SPECTR_NATIVE_PLUGIN_NAME}.app
                --feed ${SPECTR_SPARKLE_FEED_EFFECTIVE}
                --plugin ${CMAKE_BINARY_DIR}/AU/${SPECTR_NATIVE_PLUGIN_NAME}.component
                --plugin ${CMAKE_BINARY_DIR}/VST3/${SPECTR_NATIVE_PLUGIN_NAME}.vst3
                --plugin ${CMAKE_BINARY_DIR}/CLAP/${SPECTR_NATIVE_PLUGIN_NAME}.clap)
        set_tests_properties(Spectr-sparkle-bundles PROPERTIES TIMEOUT 120)
    endif()
endif()


# ── LSMinimumSystemVersion ────────────────────────────────────────────────
# Every shipped bundle declares the macOS floor its binaries are built for
# (LC_BUILD_VERSION minos = CMAKE_OSX_DEPLOYMENT_TARGET), so Finder, the
# installer and a host scanning plug-ins refuse an older macOS up front
# instead of failing to load. Pulp's Info.plist templates do not emit the key
# yet, so it is added to each target's template at the end of configure --
# after Spectr.app's Sparkle keys, which are added the same way -- so a
# reconfigure regenerating the bundle Info.plist never drops it. Checked on
# the built bundles by Spectr-bundle-min-os. Delete this block on the Pulp SDK
# bump whose plugin/app templates carry LSMinimumSystemVersion themselves.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/SpectrMinimumSystemVersion.cmake)
if(APPLE)
    spectr_declare_minimum_system_version(
        ${SPECTR_NATIVE_STANDALONE_TARGET} ${SPECTR_NATIVE_AU_TARGET}
        ${SPECTR_NATIVE_VST3_TARGET} ${SPECTR_NATIVE_CLAP_TARGET})
    if(Python3_Interpreter_FOUND AND TARGET ${SPECTR_NATIVE_STANDALONE_TARGET}
       AND TARGET ${SPECTR_NATIVE_AU_TARGET} AND TARGET ${SPECTR_NATIVE_VST3_TARGET}
       AND TARGET ${SPECTR_NATIVE_CLAP_TARGET})
        add_test(NAME Spectr-bundle-min-os
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_min_os.py
                --expected "${CMAKE_OSX_DEPLOYMENT_TARGET}"
                --bundle ${CMAKE_BINARY_DIR}/${SPECTR_NATIVE_PLUGIN_NAME}.app
                --bundle ${CMAKE_BINARY_DIR}/AU/${SPECTR_NATIVE_PLUGIN_NAME}.component
                --bundle ${CMAKE_BINARY_DIR}/VST3/${SPECTR_NATIVE_PLUGIN_NAME}.vst3
                --bundle ${CMAKE_BINARY_DIR}/CLAP/${SPECTR_NATIVE_PLUGIN_NAME}.clap)
        add_test(NAME Spectr-bundle-min-os-controls
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_min_os.py --self-test)
        set_tests_properties(Spectr-bundle-min-os Spectr-bundle-min-os-controls
            PROPERTIES TIMEOUT 60)
    endif()
    # The shim configures in a scratch project with the deployment target set
    # and with it unset, so an empty-variable guard cannot break configure.
    add_test(NAME Spectr-bundle-min-os-configure
        COMMAND ${CMAKE_COMMAND}
            -DSPECTR_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -DSCRATCH=${CMAKE_BINARY_DIR}/min-os-configure-test
            -P ${CMAKE_CURRENT_SOURCE_DIR}/test/min_os_configure_test.cmake)
    set_tests_properties(Spectr-bundle-min-os-configure PROPERTIES TIMEOUT 120)
endif()

# The SPECTR_* test seams in the built product binaries: with
# SPECTR_ENABLE_TEST_SEAMS OFF (a release) none of their names may appear;
# with it ON (the test build) every product must carry them -- the positive
# control that proves the byte search can see a seam at all.
if(APPLE AND Python3_Interpreter_FOUND AND TARGET ${SPECTR_NATIVE_STANDALONE_TARGET}
   AND TARGET ${SPECTR_NATIVE_AU_TARGET} AND TARGET ${SPECTR_NATIVE_VST3_TARGET}
   AND TARGET ${SPECTR_NATIVE_CLAP_TARGET})
    if(SPECTR_ENABLE_TEST_SEAMS)
        set(_spectr_seams_expect present)
    else()
        set(_spectr_seams_expect absent)
    endif()
    add_test(NAME Spectr-test-seams-${_spectr_seams_expect}
        COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_no_test_seams.py
            --expect ${_spectr_seams_expect}
            ${CMAKE_BINARY_DIR}/${SPECTR_NATIVE_PLUGIN_NAME}.app
            ${CMAKE_BINARY_DIR}/AU/${SPECTR_NATIVE_PLUGIN_NAME}.component
            ${CMAKE_BINARY_DIR}/VST3/${SPECTR_NATIVE_PLUGIN_NAME}.vst3
            ${CMAKE_BINARY_DIR}/CLAP/${SPECTR_NATIVE_PLUGIN_NAME}.clap)
    set_tests_properties(Spectr-test-seams-${_spectr_seams_expect} PROPERTIES TIMEOUT 60)
endif()
if(NOT SPECTR_ENABLE_TEST_SEAMS)
    message(STATUS "Spectr: test seams compiled out of the products (release "
        "configuration). The full ctest needs -DSPECTR_ENABLE_TEST_SEAMS=ON.")
    # These drive the built Spectr.app through the seams (SPECTR_EVAL,
    # SPECTR_CLICK, SPECTR_DRAG, SPECTR_MENU_SCENARIO, SPECTR_LAYOUT_DUMP...).
    # A release build ignores every one of them, so the instruments find no
    # output and fail closed; they run in the test build instead. Disabled,
    # not deleted, so a release ctest lists them as "Not Run (Disabled)".
    set(_spectr_needs_seams
        Spectr-standalone-band-menu-rows Spectr-standalone-band-menu-64
        Spectr-standalone-band-menu-keyboard Spectr-standalone-freeze-length
        Spectr-standalone-settings-wheel Spectr-standalone-modulation-looks
        Spectr-standalone-modulation-hold-while-editing
        Spectr-standalone-band-menu-keyboard-negative-control
        Spectr-standalone-band-menu-rows-negative-control
        Spectr-status-overlay
        Spectr-menu-dropdown-affordances
        Spectr-menu-dropdown-affordances-negative-control
        Spectr-menu-dropdown-affordances-negative-control-escape
        Spectr-latency-rail-effect Spectr-latency-rail-effect-disabled-write-control
        Spectr-group-drag-preserves-mute
        Spectr-group-drag-preserves-mute-negative-control-unmute
        Spectr-group-drag-preserves-mute-negative-control-freeze
        Spectr-menu-arrow-step Spectr-menu-arrow-step-negative-control
        Spectr-menu-arrow-step-negative-control-eager-cursor
        Spectr-materialized-captured-state-survives-snapshots-live
        Spectr-shortcut-panel-single-line
        Spectr-settings-render-mode-no-reflow-live)
    foreach(_spectr_seam_test IN LISTS _spectr_needs_seams)
        if(TEST ${_spectr_seam_test})
            set_tests_properties(${_spectr_seam_test} PROPERTIES DISABLED TRUE)
        endif()
    endforeach()
endif()
