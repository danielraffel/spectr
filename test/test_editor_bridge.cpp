// Milestone 9.5 (slice 1) — JS ↔ C++ editor bridge.
//
// Unit tests for the message router. Every message type is exercised
// through the JSON envelope (i.e. the same path the WebView will
// drive). The `Spectr` plugin is wired up to observe side effects.

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include "spectr/editor_bridge.hpp"
#include "spectr/pattern.hpp"
#include "spectr/preset_format.hpp"
#include "spectr/snapshot.hpp"
#include "spectr/spectr.hpp"
#include "spectr/ui/editor_view.hpp"

#include "spectr_editor_assets_data.hpp"

#include <pulp/state/store.hpp>
#include <pulp/runtime/build_info.hpp>
#include <pulp/view/script_engine.hpp>

#include <choc/containers/choc_Value.h>
#include <choc/text/choc_JSON.h>

#include <memory>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using Catch::Approx;
using spectr::BandField;
using spectr::SnapshotBank;
using spectr::Spectr;
using spectr::register_spectr_editor_handlers;

namespace {

struct Rig {
    pulp::state::StateStore       store;
    std::unique_ptr<Spectr>       proc;
    pulp::view::EditorBridge      bridge;

    explicit Rig(spectr::ClipboardWriter clipboard_writer = {})
        : proc(std::make_unique<Spectr>()) {
        proc->set_state_store(&store);
        proc->define_parameters(store);
        // Production registers the processor-owned library so pattern edits
        // participate in the plugin state blob. Keep the bridge oracle wired
        // to that same authority instead of a detached test-only library.
        register_spectr_editor_handlers(
            bridge, *proc, proc->patterns(), proc->editor_authority(),
            std::move(clipboard_writer));
    }

    std::string dispatch(std::string_view envelope_json) {
        return bridge.dispatch_json(envelope_json);
    }
};

// choc::json::toString emits `"ok": true/false` with a space after
// the colon — match both with/without space so these helpers stay
// robust if the bridge switches to a no-space emitter later.
bool response_ok(const std::string& r) {
    return r.find("\"ok\": true")  != std::string::npos
        || r.find("\"ok\":true")   != std::string::npos;
}

bool response_has_error(const std::string& r, std::string_view substr) {
    const bool not_ok = r.find("\"ok\": false") != std::string::npos
                     || r.find("\"ok\":false")  != std::string::npos;
    return not_ok && r.find(substr) != std::string::npos;
}

std::string field_envelope(std::uint32_t n,
                           std::uint32_t special_band = 0,
                           float special_gain = 0.0f,
                           bool special_muted = false,
                           bool all_muted = false) {
    auto gains = choc::value::createEmptyArray();
    auto mutes = choc::value::createEmptyArray();
    for (std::uint32_t i = 0; i < n; ++i) {
        gains.addArrayElement(static_cast<double>(i == special_band ? special_gain : 0.0f));
        mutes.addArrayElement(all_muted || (i == special_band && special_muted));
    }
    auto payload = choc::value::createObject("BandFieldPayload");
    payload.addMember("n_visible", static_cast<std::int32_t>(n));
    payload.addMember("gain_db", gains);
    payload.addMember("muted", mutes);
    auto envelope = choc::value::createObject("Envelope");
    envelope.addMember("type", "band_field_set");
    envelope.addMember("payload", payload);
    return choc::json::toString(envelope, false);
}

std::string processing_state_envelope(std::uint32_t n,
                                      float min_hz,
                                      float max_hz,
                                      std::uint32_t special_band = 0,
                                      float special_gain = 0.0f,
                                      bool special_muted = false,
                                      bool mute_edges = false) {
    auto gains = choc::value::createEmptyArray();
    auto mutes = choc::value::createEmptyArray();
    for (std::uint32_t i = 0; i < n; ++i) {
        gains.addArrayElement(
            static_cast<double>(i == special_band ? special_gain : 0.0f));
        mutes.addArrayElement((i == special_band && special_muted)
                            || (mute_edges && (i == 0 || i + 1 == n)));
    }
    auto payload = choc::value::createObject("ProcessingStatePayload");
    payload.addMember("n_visible", static_cast<std::int32_t>(n));
    payload.addMember("gain_db", gains);
    payload.addMember("muted", mutes);
    payload.addMember("min_hz", static_cast<double>(min_hz));
    payload.addMember("max_hz", static_cast<double>(max_hz));
    auto envelope = choc::value::createObject("Envelope");
    envelope.addMember("type", "processing_state_set");
    envelope.addMember("payload", payload);
    return choc::json::toString(envelope, false);
}

} // namespace

TEST_CASE("native editor bridge exposes truthful build information and copy feedback") {
    bool copied = false;
    std::string copied_text;
    Rig r([&](std::string_view text) {
        copied = true;
        copied_text = text;
        return true;
    });

    const auto response = choc::json::parse(
        r.dispatch(R"({"type":"build_info_get","payload":{}})"));
    REQUIRE(response.isObject());
    REQUIRE(response["ok"].getBool());
    CHECK(response["product_version"].get<std::string>()
          == r.proc->descriptor().version);
    CHECK(response["sdk_version"].get<std::string>()
          == pulp::runtime::kSdkVersion);
    CHECK(response["sdk_dirty"].getBool() == pulp::runtime::kGitDirty);
    CHECK(response["sdk_provenance_exact"].getBool()
          == static_cast<bool>(SPECTR_PULP_SDK_PROVENANCE_EXACT));
    constexpr std::string_view product_sha{SPECTR_PRODUCT_GIT_SHA};
    if (product_sha.empty()) {
        CHECK_FALSE(response.hasObjectMember("product_sha"));
        CHECK_FALSE(response["product_provenance_known"].getBool());
    } else {
        REQUIRE(response.hasObjectMember("product_sha"));
        CHECK(response["product_sha"].get<std::string>() == product_sha);
        CHECK(response["product_provenance_known"].getBool());
    }
    CHECK(response["product_dirty"].getBool()
          == static_cast<bool>(SPECTR_PRODUCT_GIT_DIRTY));
    REQUIRE(response.hasObjectMember("copy_text"));
    CHECK(response["copy_text"].get<std::string>().find("Spectr: ") == 0);
    CHECK(response["copy_text"].get<std::string>().find("Pulp SDK: ")
          != std::string::npos);
    CHECK(response["copy_text"].get<std::string>().find(
              std::string{"Spectr SHA: "}
              + (product_sha.empty() ? "unknown" : std::string{product_sha}))
          != std::string::npos);
    CHECK(response["copy_text"].get<std::string>().find(
              std::string{"Spectr source: "}
              + (product_sha.empty() ? "unknown"
                 : SPECTR_PRODUCT_GIT_DIRTY ? "dirty" : "clean"))
          != std::string::npos);
    constexpr std::string_view exact_sdk_sha{SPECTR_PULP_SDK_SOURCE_GIT_SHA};
    if (!exact_sdk_sha.empty())
        CHECK(response["copy_text"].get<std::string>().find(
                  std::string{"Pulp SDK SHA: "} + std::string{exact_sdk_sha})
              != std::string::npos);
    CHECK(response["copy_text"].get<std::string>().find(
              std::string{"Pulp SDK source: "}
              + (exact_sdk_sha.empty() ? "unknown"
                 : pulp::runtime::kGitDirty ? "dirty" : "clean"))
          != std::string::npos);

    const auto copy_response = r.dispatch(
        R"({"type":"build_info_copy","payload":{}})");
    REQUIRE(response_ok(copy_response));
    CHECK(copied);
    CHECK(copied_text == response["copy_text"].get<std::string>());
}

TEST_CASE("native editor bridge copies arbitrary text for the help guide") {
    std::string copied_text;
    bool copied = false;
    Rig r([&](std::string_view text) {
        copied = true;
        copied_text = std::string{text};
        return true;
    });

    const auto response = r.dispatch(
        R"({"type":"clipboard_write","payload":{"text":"About Spectr\n\nprose"}})");
    REQUIRE(response_ok(response));
    CHECK(copied);
    CHECK(copied_text == "About Spectr\n\nprose");

    // Both copy verbs stay live alongside each other. This does NOT prove the
    // moved-from-std::function hazard that an order-dependent registration
    // would carry: that was tried, and the test still passed with the handlers
    // deliberately mis-ordered, because libc++ leaves a moved-from function
    // callable. The hazard is removed in the source instead -- both handlers
    // capture the writer by copy -- rather than guarded by a test that cannot
    // observe it.
    copied = false;
    REQUIRE(response_ok(r.dispatch(R"({"type":"build_info_copy","payload":{}})")));
    copied = false;
    REQUIRE(response_ok(r.dispatch(
        R"({"type":"clipboard_write","payload":{"text":"still wired"}})")));
    CHECK(copied);
    CHECK(copied_text == "still wired");
}

TEST_CASE("native editor bridge refuses malformed clipboard writes") {
    bool copied = false;
    Rig r([&](std::string_view) { copied = true; return true; });

    CHECK(response_has_error(
        r.dispatch(R"({"type":"clipboard_write","payload":{}})"),
        "text must be a string"));
    CHECK(response_has_error(
        r.dispatch(R"({"type":"clipboard_write","payload":{"text":7}})"),
        "text must be a string"));
    CHECK(response_has_error(
        r.dispatch(R"({"type":"clipboard_write","payload":{"text":""}})"),
        "text must not be empty"));
    // A refusal must never reach the pasteboard: a rejected write that still
    // wrote would replace whatever the user had copied with nothing.
    CHECK_FALSE(copied);
}

TEST_CASE("native editor bridge reports a failed help-guide copy") {
    Rig r([](std::string_view) { return false; });
    CHECK(response_has_error(
        r.dispatch(R"({"type":"clipboard_write","payload":{"text":"x"}})"),
        "clipboard unavailable"));
}

TEST_CASE("native editor bridge reports clipboard refusal") {
    Rig r([](std::string_view) { return false; });
    const auto response = r.dispatch(
        R"({"type":"build_info_copy","payload":{}})");
    CHECK(response_has_error(response, "clipboard unavailable"));
}

TEST_CASE("native editor bridge: complete field preserves exact mute and layout") {
    Rig r;
    r.proc->field().bands[63].gain_db = 7.0f;

    const auto response = r.dispatch(field_envelope(40, 7, -13.5f, true));
    REQUIRE(response_ok(response));
    CHECK(r.proc->layout() == spectr::Layout::Bands40);
    CHECK(r.proc->field().bands[7].gain_db == Approx(-13.5f));
    CHECK(r.proc->field().bands[7].muted);
    CHECK(r.proc->field().linear_gain(7) == 0.0f);
    CHECK(r.proc->field().bands[63].gain_db == Approx(7.0f));
}

TEST_CASE("editor authority owns one monotonic revision across state snapshots and morph") {
    Rig r;
    auto& authority = r.proc->editor_authority();
    REQUIRE(authority.revision() == 0);

    auto field = r.proc->field();
    field.bands[3].gain_db = -9.0f;
    const auto replace = authority.replace_processing_state(
        field, {80.0f, 8000.0f}, spectr::Layout::Bands32, 0);
    REQUIRE(replace.accepted);
    REQUIRE(replace.revision == 1);

    const auto capture_a = authority.capture_snapshot(SnapshotBank::Slot::A, 1);
    REQUIRE(capture_a.accepted);
    REQUIRE(capture_a.revision == 2);

    field.bands[3].gain_db = 15.0f;
    const auto replace_b = authority.replace_processing_state(
        field, {80.0f, 8000.0f}, spectr::Layout::Bands32, 2);
    REQUIRE(replace_b.accepted);
    REQUIRE(replace_b.revision == 3);

    const auto capture_b = authority.capture_snapshot(SnapshotBank::Slot::B, 3);
    REQUIRE(capture_b.accepted);
    REQUIRE(capture_b.revision == 4);

    const auto morph = authority.apply_morph(0.5f, 4);
    REQUIRE(morph.accepted);
    REQUIRE(morph.revision == 5);
    REQUIRE(r.proc->field().bands[3].gain_db == Approx(3.0f));
}

TEST_CASE("editor authority rejects stale or invalid commands failure atomically") {
    Rig r;
    auto& authority = r.proc->editor_authority();
    auto field = r.proc->field();
    field.bands[9].gain_db = 6.0f;
    REQUIRE(authority.replace_processing_state(
        field, r.proc->viewport(), r.proc->layout(), 0).accepted);

    const auto before = r.proc->field();
    const auto before_viewport = r.proc->viewport();
    const auto before_layout = r.proc->layout();
    const auto revision = authority.revision();

    auto stale = before;
    stale.bands[9].gain_db = -17.0f;
    const auto stale_receipt = authority.replace_processing_state(
        stale, {300.0f, 600.0f}, spectr::Layout::Bands64, 0);
    REQUIRE_FALSE(stale_receipt.accepted);
    CHECK(stale_receipt.error == "stale editor revision");

    auto invalid = before;
    invalid.bands[9].gain_db = std::numeric_limits<float>::infinity();
    const auto invalid_receipt = authority.replace_processing_state(
        invalid, {300.0f, 600.0f}, spectr::Layout::Bands64, revision);
    REQUIRE_FALSE(invalid_receipt.accepted);
    CHECK(authority.revision() == revision);
    CHECK(r.proc->field().bands[9].gain_db == Approx(before.bands[9].gain_db));
    CHECK(r.proc->viewport().min_hz == Approx(before_viewport.min_hz));
    CHECK(r.proc->viewport().max_hz == Approx(before_viewport.max_hz));
    CHECK(r.proc->layout() == before_layout);
}

TEST_CASE("editor authority invalidates a captured gesture on concurrent mutation") {
    Rig r;
    auto& authority = r.proc->editor_authority();
    REQUIRE(authority.begin_band_edit(0).accepted);

    auto concurrent = r.proc->field();
    concurrent.bands[4].gain_db = -7.0f;
    REQUIRE(authority.replace_processing_state(
        concurrent, r.proc->viewport(), r.proc->layout(), 0).accepted);
    REQUIRE(authority.revision() == 1);

    spectr::DragGesture gesture;
    gesture.start_band = 4;
    gesture.current_band = 4;
    gesture.start_value = -7.0f;
    gesture.current_value = 12.0f;
    gesture.n_visible = 32;
    const auto stale_update = authority.update_band_edit(
        spectr::EditMode::Sculpt, gesture, 0);
    REQUIRE_FALSE(stale_update.accepted);
    CHECK(r.proc->field().bands[4].gain_db == Approx(-7.0f));
    CHECK(authority.revision() == 1);

    const auto retired_update = authority.update_band_edit(
        spectr::EditMode::Sculpt, gesture, 1);
    REQUIRE_FALSE(retired_update.accepted);
    CHECK(retired_update.error == "paint without paint_start");
}

TEST_CASE("native editor bridge publishes zoomed processing state atomically") {
    Rig r;
    const auto response = r.dispatch(
        processing_state_envelope(48, 280.0f, 340.0f, 17, -9.5f, true));

    REQUIRE(response_ok(response));
    CHECK(r.proc->layout() == spectr::Layout::Bands48);
    CHECK(r.proc->viewport().min_hz == Approx(280.0f));
    CHECK(r.proc->viewport().max_hz == Approx(340.0f));
    CHECK(r.proc->field().bands[17].gain_db == Approx(-9.5f));
    CHECK(r.proc->field().bands[17].muted);
    CHECK(r.proc->field().linear_gain(17) == 0.0f);
}

TEST_CASE("native editor hydration reports the restored field viewport and layout") {
    Rig r;
    r.proc->set_layout(spectr::Layout::Bands48);
    r.proc->viewport() = {280.0f, 340.0f};
    r.proc->field().bands[17] = {-9.5f, true};
    REQUIRE(r.proc->set_editor_mode_param(spectr::kParamMotionMode, 1.0f));
    REQUIRE(r.proc->set_editor_mode_param(spectr::kParamAnalyzerMode, 2.0f));
    REQUIRE(r.proc->set_editor_mode_param(spectr::kParamEditMode, 4.0f));
    REQUIRE(r.proc->set_editor_mode_param(spectr::kParamVisualization, 1.0f));
    r.store.set_value(spectr::kParamLfoEnabled, 1.0f);
    r.store.set_value(spectr::kParamLfoShape, 2.0f);
    r.store.set_value(spectr::kParamLfoRate, 8.0f);
    r.store.set_value(spectr::kParamLfoDepth, 0.75f);
    r.store.set_value(spectr::kParamLfoTarget, 3.0f);
    r.store.set_value(spectr::kParamLfo2Enabled, 1.0f);
    r.store.set_value(spectr::kParamLfo2Shape, 1.0f);
    r.store.set_value(spectr::kParamLfo2Rate, 2.0f);
    r.store.set_value(spectr::kParamLfo2Depth, 0.25f);
    REQUIRE(r.proc->apply_surface_params(true));
    r.proc->field().bands[47] = {6.25f, false};
    r.proc->capture_snapshot(SnapshotBank::Slot::A);
    r.proc->field().bands[17] = {3.0f, false};
    r.proc->capture_snapshot(SnapshotBank::Slot::B);
    r.proc->field().bands[17] = {-9.5f, true};

    const auto message = spectr::make_editor_hydration_message(*r.proc);
    CHECK(message.type == "processing_state_hydrate");
    CHECK(message.id == "spectr-processing-state-hydrate");

    const auto payload = choc::json::parse(message.payload_json);
    REQUIRE(payload.isObject());
    CHECK(payload["n_visible"].get<int64_t>() == 48);
    CHECK(payload["gain_db"].size() == 48);
    CHECK(payload["muted"].size() == 48);
    CHECK(payload["gain_db"][17].get<double>() == Approx(-9.5));
    CHECK(payload["muted"][17].getBool());
    CHECK(payload["gain_db"][47].get<double>() == Approx(6.25));
    CHECK(payload["min_hz"].get<double>() == Approx(280.0));
    CHECK(payload["max_hz"].get<double>() == Approx(340.0));
    CHECK(payload["revision"].get<int64_t>() == 0);
    CHECK(payload["motion_mode"].get<double>() == Approx(1.0));
    CHECK(payload["analyzer_mode"].get<double>() == Approx(2.0));
    CHECK(payload["edit_mode"].get<double>() == Approx(4.0));
    CHECK(payload["visualization_mode"].get<double>() == Approx(1.0));
    REQUIRE(payload["modulation"].isObject());
    CHECK(payload["modulation"]["enabled"].getBool());
    CHECK(payload["modulation"]["shape"].get<int64_t>() == 2);
    CHECK(payload["modulation"]["beats_per_cycle"].get<double>() == Approx(8.0));
    CHECK(payload["modulation"]["depth"].get<double>() == Approx(0.75));
    CHECK(payload["modulation"]["target"].get<int64_t>() == 3);
    CHECK(payload["modulation"]["lfo2_enabled"].getBool());
    CHECK(payload["modulation"]["lfo2_shape"].get<int64_t>() == 1);
    CHECK(payload["modulation"]["lfo2_beats_per_cycle"].get<double>() == Approx(2.0));
    CHECK(payload["modulation"]["lfo2_depth"].get<double>() == Approx(0.25));
    REQUIRE(payload["snapshots"].isObject());
    CHECK(payload["snapshots"]["A"]["populated"].getBool());
    CHECK(payload["snapshots"]["B"]["populated"].getBool());
    CHECK(payload["snapshots"]["A"]["gain_db"][17].get<double>() == Approx(-9.5));
    CHECK(payload["snapshots"]["A"]["muted"][17].getBool());
    CHECK(payload["snapshots"]["B"]["gain_db"][17].get<double>() == Approx(3.0));
}

TEST_CASE("host automation publication is compact and revisioned") {
    Rig r;
    r.proc->set_layout(spectr::Layout::Bands48);
    r.proc->viewport() = {280.0f, 340.0f};
    r.proc->field().bands[17] = {-9.5f, true};
    REQUIRE(r.proc->set_editor_mode_param(spectr::kParamMotionMode, 1.0f));
    REQUIRE(r.proc->set_editor_mode_param(spectr::kParamAnalyzerMode, 2.0f));
    REQUIRE(r.proc->set_editor_mode_param(spectr::kParamEditMode, 4.0f));
    REQUIRE(r.proc->set_editor_mode_param(spectr::kParamVisualization, 1.0f));

    constexpr spectr::EditorRevision revision = 42;
    const auto message = spectr::make_editor_live_state_message(*r.proc, revision);
    CHECK(message.type == "processing_state_live");
    CHECK(message.id == "spectr-processing-state-live");

    const auto payload = choc::json::parse(message.payload_json);
    REQUIRE(payload.isObject());
    CHECK(payload["revision"].get<int64_t>() == 42);
    CHECK(payload["n_visible"].get<int64_t>() == 48);
    CHECK(payload["gain_db"].size() == 48);
    CHECK(payload["muted"].size() == 48);
    CHECK(payload["gain_db"][17].get<double>() == Approx(-9.5));
    CHECK(payload["muted"][17].getBool());
    CHECK(payload["min_hz"].get<double>() == Approx(280.0));
    CHECK(payload["max_hz"].get<double>() == Approx(340.0));
    CHECK(payload["motion_mode"].get<double>() == Approx(1.0));
    CHECK(payload["analyzer_mode"].get<double>() == Approx(2.0));
    CHECK(payload["edit_mode"].get<double>() == Approx(4.0));
    CHECK(payload["visualization_mode"].get<double>() == Approx(1.0));
    CHECK_FALSE(payload.hasObjectMember("snapshots"));
    CHECK_FALSE(payload.hasObjectMember("patterns_json"));
    CHECK_FALSE(payload.hasObjectMember("settings"));
    // The modulation lanes DO ride the live projection. Every one of them is
    // an automatable host parameter, and the editor's settings panel reads
    // them from here; when they only shipped at hydration the panel showed
    // whatever the session opened with while the host drove the audio
    // somewhere else. Ten scalars, the per-LFO routing (two masks and two
    // amount arrays), the band groups and Freeze's Hold for Length, so the
    // payload stays compact.
    REQUIRE(payload["modulation"].isObject());
    CHECK(payload["modulation"].size() == 13);
    CHECK(payload["modulation"].hasObjectMember("groups"));
    CHECK(payload["modulation"].hasObjectMember("freeze_hold_for_length"));
    REQUIRE(payload["modulation"]["routes"].isArray());
    CHECK(payload["modulation"]["routes"].size() == 2);
}

// The editor publishes its WHOLE picture (every band, the viewport and the band
// count) on every edit, and it does so a frame after the render it read. Host
// automation reaches the same state from the parameter-sync worker, a real
// thread. So an editor publication can be built before a host write and land
// after the worker adopted it. A value the editor merely carried over from the
// state it was last shown is not an edit, and must not revert the host's value
// -- nor be pushed back to the host as if the user had set it.
TEST_CASE("a stale editor publication does not revert host automation", "[automation]") {
    Rig r;
    const auto shown = choc::json::parse(
        r.dispatch(R"({"type":"processing_state_get","payload":{}})"));
    REQUIRE(shown["ok"].getBool());
    REQUIRE(shown["n_visible"].get<int64_t>() == 32);
    const auto min_hz = static_cast<float>(shown["min_hz"].get<double>());
    const auto max_hz = static_cast<float>(shown["max_hz"].get<double>());

    // Host automation, adopted by the sync worker before the editor hears.
    r.store.set_value(spectr::kParamBandCount, 40.0f);
    r.store.set_value(spectr::band_gain_param_id(3), -9.0f);
    REQUIRE(r.proc->apply_surface_params(true));
    REQUIRE(r.proc->layout() == spectr::Layout::Bands40);
    REQUIRE(r.proc->field().bands[3].gain_db == Approx(-9.0f));

    // The editor, still drawing the 32-band picture it was shown, publishes
    // its one real edit: band 5 muted.
    REQUIRE(response_ok(r.dispatch(processing_state_envelope(
        32, min_hz, max_hz, /*special_band=*/5, 0.0f, /*muted=*/true))));

    CHECK(r.proc->layout() == spectr::Layout::Bands40);
    CHECK(r.store.get_value(spectr::kParamBandCount) == Approx(40.0f));
    CHECK(r.proc->field().bands[3].gain_db == Approx(-9.0f));
    CHECK(r.store.get_value(spectr::band_gain_param_id(3)) == Approx(-9.0f));
    // Positive control on the same publication: the edit it carried lands.
    CHECK(r.proc->field().bands[5].muted);
    CHECK(r.store.get_value(spectr::band_mute_param_id(5)) == Approx(1.0f));
}

TEST_CASE("an editor publication that differs from what it was shown is an edit", "[automation]") {
    Rig r;
    REQUIRE(response_ok(
        r.dispatch(R"({"type":"processing_state_get","payload":{}})")));
    const auto viewport = r.proc->viewport();

    // The user mutes band 2 ...
    REQUIRE(response_ok(r.dispatch(processing_state_envelope(
        32, viewport.min_hz, viewport.max_hz, 2, 0.0f, true))));
    REQUIRE(r.proc->field().bands[2].muted);

    // ... the host unmutes it, and the editor is SHOWN that ...
    r.store.set_value(spectr::band_mute_param_id(2), 0.0f);
    REQUIRE(r.proc->apply_surface_params(true));
    REQUIRE_FALSE(r.proc->field().bands[2].muted);
    spectr::FieldSnapshot shown_state;
    const auto live = spectr::make_editor_live_state_message(
        *r.proc, r.proc->host_automation_revision(), &shown_state);
    REQUIRE(live.type == "processing_state_live");
    r.proc->editor_authority().note_editor_shown(
        shown_state, r.proc->host_automation_revision());

    // ... so muting it again is a real edit, although it matches the state
    // the editor published before the host moved.
    REQUIRE(response_ok(r.dispatch(processing_state_envelope(
        32, viewport.min_hz, viewport.max_hz, 2, 0.0f, true))));
    CHECK(r.proc->field().bands[2].muted);

    // And picking a band count the editor was not shown is an edit too.
    REQUIRE(response_ok(r.dispatch(processing_state_envelope(
        48, viewport.min_hz, viewport.max_hz, 2, 0.0f, true))));
    CHECK(r.proc->layout() == spectr::Layout::Bands48);
    CHECK(r.store.get_value(spectr::kParamBandCount) == Approx(48.0f));
}

namespace {

// The same publication, stamped with the revision the editor drew it from.
std::string drawn_from(std::string envelope, spectr::EditorRevision drawn) {
    auto value = choc::json::parse(envelope);
    auto payload = choc::value::Value(value["payload"]);
    payload.addMember("drawn_revision", static_cast<std::int64_t>(drawn));
    auto out = choc::value::createObject("Envelope");
    out.addMember("type", value["type"].get<std::string>());
    out.addMember("payload", payload);
    return choc::json::toString(out, false);
}

spectr::EditorRevision hydrate(Rig& r) {
    const auto shown = choc::json::parse(
        r.dispatch(R"({"type":"processing_state_get","payload":{}})"));
    REQUIRE(shown["ok"].getBool());
    return static_cast<spectr::EditorRevision>(shown["revision"].get<int64_t>());
}

// Hand the editor the host's latest state, the way the frame tick does.
spectr::EditorRevision project(Rig& r) {
    const auto revision = r.proc->host_automation_revision();
    spectr::FieldSnapshot shown;
    (void)spectr::make_editor_live_state_message(*r.proc, revision, &shown);
    r.proc->editor_authority().note_editor_shown(shown, revision);
    return revision;
}

} // namespace

// The order a newest-shown base cannot see: the editor is HANDED the host's
// change but has not applied it -- a band-count change defers to a resync --
// and a publication it built from the older state lands first. The drawn
// revision names the state it actually drew from.
TEST_CASE("a publication drawn before an unapplied projection does not revert it", "[automation]") {
    Rig r;
    const auto drawn = hydrate(r);
    const auto viewport = r.proc->viewport();

    r.store.set_value(spectr::kParamBandCount, 40.0f);
    r.store.set_value(spectr::band_gain_param_id(3), -9.0f);
    REQUIRE(r.proc->apply_surface_params(true));
    const auto projected = project(r);
    REQUIRE(projected > drawn);

    REQUIRE(response_ok(r.dispatch(drawn_from(processing_state_envelope(
        32, viewport.min_hz, viewport.max_hz, 5, 0.0f, true), drawn))));

    CHECK(r.proc->layout() == spectr::Layout::Bands40);
    CHECK(r.store.get_value(spectr::kParamBandCount) == Approx(40.0f));
    CHECK(r.proc->field().bands[3].gain_db == Approx(-9.0f));
    CHECK(r.store.get_value(spectr::band_gain_param_id(3)) == Approx(-9.0f));
    // Positive control: the edit the publication carried lands.
    CHECK(r.proc->field().bands[5].muted);

    // And a second publication from the same drawn state still knows band 5
    // is the editor's own edit, while a new edit on band 6 applies.
    REQUIRE(response_ok(r.dispatch(drawn_from(processing_state_envelope(
        32, viewport.min_hz, viewport.max_hz, 6, 4.0f, false), drawn))));
    CHECK(r.proc->layout() == spectr::Layout::Bands40);
    CHECK(r.proc->field().bands[6].gain_db == Approx(4.0f));
}

// Continuous host viewport automation: the editor has applied projection R1
// and publishes a band edit carrying R1's window, while the worker has already
// adopted the host's next window. The window must stay the host's, and must
// not be written back to the host as if the user had moved it.
TEST_CASE("a band edit during host viewport automation keeps the host viewport", "[automation]") {
    Rig r;
    (void)hydrate(r);
    const auto set_view = [&](float lo, float hi) {
        const auto [center, width] = spectr::encode_viewport({lo, hi});
        r.store.set_value(spectr::kParamViewportCenter, center);
        r.store.set_value(spectr::kParamViewportWidth, width);
        REQUIRE(r.proc->apply_surface_params(true));
        return std::pair{center, width};
    };
    (void)set_view(100.0f, 1000.0f);
    const auto drawn = project(r);
    const auto shown = r.proc->viewport();
    const auto [center, width] = set_view(200.0f, 4000.0f);
    const auto host = r.proc->viewport();
    REQUIRE(host.min_hz != Approx(shown.min_hz));

    REQUIRE(response_ok(r.dispatch(drawn_from(processing_state_envelope(
        32, shown.min_hz, shown.max_hz, 7, -3.0f, false), drawn))));

    CHECK(r.proc->viewport().min_hz == Approx(host.min_hz));
    CHECK(r.proc->viewport().max_hz == Approx(host.max_hz));
    CHECK(r.store.get_value(spectr::kParamViewportCenter) == Approx(center));
    CHECK(r.store.get_value(spectr::kParamViewportWidth) == Approx(width));
    CHECK(r.proc->field().bands[7].gain_db == Approx(-3.0f));
}

TEST_CASE("live publication carries macro membership and current undo availability", "[undo][macros]") {
    Rig r;
    const auto initial = spectr::make_editor_live_state_payload(*r.proc, 0);
    REQUIRE_FALSE(initial["can_undo"].getBool());
    REQUIRE_FALSE(initial["can_redo"].getBool());
    REQUIRE(initial["macros"].size() == spectr::kMacroCount);
    REQUIRE(initial["macros"][0]["slots"].size() == 0);
    REQUIRE(response_ok(r.dispatch(R"({"type":"undo_gesture_start","payload":{}})")));
    REQUIRE(response_ok(r.dispatch(field_envelope(32, 8, -7.0f))));
    const auto ended = choc::json::parse(r.dispatch(
        R"({"type":"undo_gesture_end","payload":{}})"));
    REQUIRE(ended["can_undo"].getBool());
    REQUIRE(ended["undo_depth"].get<int>() == 1);
    REQUIRE(response_ok(r.dispatch(R"({"type":"undo","payload":{}})")));
    const auto undone = spectr::make_editor_live_state_payload(*r.proc, 1);
    REQUIRE(undone["can_redo"].getBool());
    REQUIRE_FALSE(undone["can_undo"].getBool());
    REQUIRE(undone["gain_db"][8].get<double>() == Approx(0));
    REQUIRE(response_ok(r.dispatch(
        R"({"type":"macro_set_members","payload":{"macro":2,"slots":[3,8]}})")));
    const auto assigned = spectr::make_editor_live_state_payload(*r.proc, 2);
    REQUIRE(assigned["macros"][2]["slots"].size() == 2);
    REQUIRE(assigned["macros"][2]["slots"][0].get<int>() == 3);
    REQUIRE(assigned["macros"][2]["slots"][1].get<int>() == 8);
}

TEST_CASE("live publication carries every automatable modulation lane") {
    // The user-visible case is a DAW automating the LFO while the editor is
    // open: the overlay animates from the audio owner's post-LFO field, so a
    // settings panel that cannot see these lanes contradicts the picture next
    // to it. Every scalar here is written by a host parameter.
    Rig r;
    r.store.set_value(spectr::kParamLfoEnabled, 1.0f);
    r.store.set_value(spectr::kParamLfoShape, 2.0f);
    r.store.set_value(spectr::kParamLfoRate, 8.0f);
    r.store.set_value(spectr::kParamLfoDepth, 0.75f);
    r.store.set_value(spectr::kParamLfoTarget, 3.0f);
    r.store.set_value(spectr::kParamLfo2Enabled, 1.0f);
    r.store.set_value(spectr::kParamLfo2Shape, 1.0f);
    r.store.set_value(spectr::kParamLfo2Rate, 2.0f);
    r.store.set_value(spectr::kParamLfo2Depth, 0.25f);
    REQUIRE(r.proc->apply_surface_params(true));

    const auto message = spectr::make_editor_live_state_message(*r.proc, 7);
    CHECK(message.type == "processing_state_live");
    const auto payload = choc::json::parse(message.payload_json);
    REQUIRE(payload.isObject());
    REQUIRE(payload["modulation"].isObject());
    const auto modulation = payload["modulation"];
    CHECK(modulation["enabled"].getBool());
    CHECK(modulation["shape"].get<int64_t>() == 2);
    CHECK(modulation["beats_per_cycle"].get<double>() == Approx(8.0));
    CHECK(modulation["depth"].get<double>() == Approx(0.75));
    CHECK(modulation["target"].get<int64_t>() == 3);
    CHECK(modulation["lfo2_enabled"].getBool());
    CHECK(modulation["lfo2_shape"].get<int64_t>() == 1);
    CHECK(modulation["lfo2_beats_per_cycle"].get<double>() == Approx(2.0));
    CHECK(modulation["lfo2_depth"].get<double>() == Approx(0.25));

    // The resolved selection, never the 0xFF sentinel. Target 3 is Morph, so
    // with no explicit mask chosen the editor must be told bit 3 (value 8).
    CHECK(modulation["target_mask"].get<int64_t>() == 8);

    // An explicit editor selection outranks the enum, and the live projection
    // has to follow it or the panel's Targets row disagrees with the audio.
    REQUIRE(r.proc->set_modulation_target_mask(0x05));
    const auto after = choc::json::parse(
        spectr::make_editor_live_state_message(*r.proc, 8).payload_json);
    CHECK(after["modulation"]["target_mask"].get<int64_t>() == 5);

    // Positive control on the same instrument: the projection tracks a change
    // rather than replaying a snapshot taken once. Without this an unchanging
    // reading above would be indistinguishable from a frozen payload.
    r.store.set_value(spectr::kParamLfo2Depth, 0.9f);
    REQUIRE(r.proc->apply_surface_params(true));
    const auto moved = choc::json::parse(
        spectr::make_editor_live_state_message(*r.proc, 9).payload_json);
    CHECK(moved["modulation"]["lfo2_depth"].get<double>() == Approx(0.9));
}

TEST_CASE("native editor resolution disclosure uses current product geometry") {
    Rig r;
    pulp::format::PrepareContext prepare;
    prepare.sample_rate = 48000.0;
    prepare.max_buffer_size = 512;
    prepare.input_channels = 1;
    prepare.output_channels = 1;
    r.proc->prepare(prepare);
    r.proc->set_layout(spectr::Layout::Bands64);
    r.proc->viewport() = {280.0f, 340.0f};

    pulp::view::WebViewMessage message;
    REQUIRE(spectr::make_editor_resolution_message(*r.proc, message));
    CHECK(message.type == "spectral_resolution");
    CHECK(message.id == "spectr-spectral-resolution");

    const auto payload = choc::json::parse(message.payload_json);
    REQUIRE(payload.isObject());
    CHECK(payload["active_bands"].get<int64_t>() == 64);
    CHECK(payload["represented_bands"].get<int64_t>() >= 0);
    CHECK(payload["represented_bands"].get<int64_t>() <= 64);
    CHECK(payload["fft_size"].get<int64_t>() == spectr::kSpectralFftSize);
    CHECK(payload["sample_rate"].get<double>() == Approx(48000.0));
    CHECK(payload["fully_represented"].getBool()
          == (payload["represented_bands"].get<int64_t>() == 64));
}

TEST_CASE("native analyzer message is finite bounded and peak-preserving") {
    constexpr int fft_size = 8192;
    constexpr float sample_rate = 48000.0f;
    std::vector<float> bins(fft_size / 2 + 1, -120.0f);
    const auto peak_bin = static_cast<std::size_t>(
        std::lround(1000.0f * fft_size / sample_rate));
    bins[peak_bin] = -6.0f;

    const spectr::EditorAnalyzerSnapshot snapshot{
        .magnitude_db = bins,
        .epoch = 7,
        .sequence_number = 19,
        .dropped_frames = 2,
        .source_channels = 2,
        .fft_size = fft_size,
        .sample_rate = sample_rate,
        .floor_db = -120.0f,
    };
    pulp::view::WebViewMessage message;
    REQUIRE(spectr::make_editor_analyzer_message(
        snapshot, spectr::Viewport{}, message));
    CHECK(message.type == "analyzer_frame");
    CHECK(message.id == "spectr-analyzer-frame");

    const auto payload = choc::json::parse(message.payload_json);
    REQUIRE(payload.isObject());
    CHECK(payload["schema_version"].get<int64_t>() == 1);
    CHECK(payload["epoch"].get<int64_t>() == 7);
    CHECK(payload["sequence_number"].get<int64_t>() == 19);
    CHECK(payload["dropped_frames"].get<int64_t>() == 2);
    CHECK(payload["source_channels"].get<int64_t>() == 2);
    CHECK(payload["fft_size"].get<int64_t>() == fft_size);
    CHECK(payload["sample_rate"].get<double>() == Approx(sample_rate));
    CHECK(payload["floor_db"].get<double>() == Approx(-120.0));
    CHECK(payload["ceiling_db"].get<double>() == Approx(24.0));
    CHECK(payload["visible"]["magnitude_db"].size() == 321);
    CHECK(payload["overview"]["magnitude_db"].size() == 121);

    double visible_peak = -120.0;
    for (std::uint32_t i = 0;
         i < payload["visible"]["magnitude_db"].size(); ++i) {
        const auto value = payload["visible"]["magnitude_db"][i].get<double>();
        CHECK(std::isfinite(value));
        visible_peak = std::max(visible_peak, value);
    }
    CHECK(visible_peak == Approx(-6.0));

    const auto full_key = spectr::make_editor_analyzer_publication_key(
        snapshot, spectr::Viewport{});
    const spectr::Viewport zoomed{900.0f, 1100.0f};
    const auto zoomed_key = spectr::make_editor_analyzer_publication_key(
        snapshot, zoomed);
    CHECK_FALSE(full_key == zoomed_key);
    pulp::view::WebViewMessage zoomed_message;
    REQUIRE(spectr::make_editor_analyzer_message(
        snapshot, zoomed, zoomed_message));
    const auto zoomed_payload = choc::json::parse(zoomed_message.payload_json);
    CHECK(zoomed_payload["epoch"].get<int64_t>() == 7);
    CHECK(zoomed_payload["sequence_number"].get<int64_t>() == 19);
    CHECK(zoomed_payload["visible"]["min_hz"].get<double>() == Approx(900.0));
    CHECK(zoomed_payload["visible"]["max_hz"].get<double>() == Approx(1100.0));
    CHECK(zoomed_message.payload_json != message.payload_json);
}

TEST_CASE("native analyzer message rejects malformed input atomically") {
    std::vector<float> bins(33, -120.0f);
    spectr::EditorAnalyzerSnapshot snapshot{
        .magnitude_db = bins,
        .epoch = 1,
        .sequence_number = 1,
        .source_channels = 2,
        .fft_size = 64,
        .sample_rate = 48000.0f,
        .floor_db = -120.0f,
    };
    pulp::view::WebViewMessage message{
        .type = "sentinel", .payload_json = "sentinel", .id = "sentinel"};
    bins[4] = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(spectr::make_editor_analyzer_message(
        snapshot, spectr::Viewport{}, message));
    CHECK(message.type == "sentinel");
    CHECK(message.payload_json == "sentinel");
    CHECK(message.id == "sentinel");

    bins[4] = -120.0f;
    snapshot.fft_size = 128; // 65 bins required, but only 33 were supplied.
    CHECK_FALSE(spectr::make_editor_analyzer_message(
        snapshot, spectr::Viewport{}, message));
    CHECK(message.type == "sentinel");
    CHECK(message.payload_json == "sentinel");
    CHECK(message.id == "sentinel");
}

TEST_CASE("native analyzer silence remains the finite floor") {
    std::vector<float> bins(513, -96.0f);
    const spectr::EditorAnalyzerSnapshot snapshot{
        .magnitude_db = bins,
        .epoch = 2,
        .sequence_number = 3,
        .source_channels = 2,
        .fft_size = 1024,
        .sample_rate = 48000.0f,
        .floor_db = -96.0f,
    };
    pulp::view::WebViewMessage message;
    REQUIRE(spectr::make_editor_analyzer_message(
        snapshot, spectr::Viewport{}, message));
    const auto payload = choc::json::parse(message.payload_json);
    for (const auto trace_name : {"visible", "overview"}) {
        const auto values = payload[trace_name]["magnitude_db"];
        for (std::uint32_t i = 0; i < values.size(); ++i)
            CHECK(values[i].get<double>() == Approx(-96.0));
    }
}

TEST_CASE("native editor resolution message is failure atomic") {
    Rig r;
    pulp::format::PrepareContext prepare;
    prepare.sample_rate = 48000.0;
    prepare.max_buffer_size = 512;
    prepare.input_channels = 1;
    prepare.output_channels = 1;
    r.proc->prepare(prepare);
    r.proc->viewport() = {500.0f, 400.0f};
    pulp::view::WebViewMessage message{
        .type = "sentinel",
        .payload_json = R"({"keep":true})",
        .id = "sentinel-id",
    };

    CHECK_FALSE(spectr::make_editor_resolution_message(*r.proc, message));
    CHECK(message.type == "sentinel");
    CHECK(message.payload_json == R"({"keep":true})");
    CHECK(message.id == "sentinel-id");
}

TEST_CASE("native editor resolution is unavailable before prepare") {
    Rig r;
    pulp::view::WebViewMessage message{
        .type = "sentinel",
        .payload_json = "null",
        .id = "sentinel-id",
    };
    CHECK_FALSE(spectr::make_editor_resolution_message(*r.proc, message));
    CHECK(message.type == "sentinel");
    CHECK(message.id == "sentinel-id");
}

TEST_CASE("embedded editor gates default publication until native hydration") {
    const std::string html(
        reinterpret_cast<const char*>(spectr_editor::editor_html),
        spectr_editor::editor_html_size);

    CHECK(html.find("window.pulp.on('processing_state_hydrate'")
          != std::string::npos);
    CHECK(html.find("window.pulp.on('processing_state_live'")
          != std::string::npos);
    CHECK(html.find("window.pulp.postMessage('editor_ready'")
          != std::string::npos);
    CHECK(html.find("if (!nativeHydrated) return;")
          != std::string::npos);
    CHECK(html.find("if (nativeBridgeAvailable) return;")
          != std::string::npos);
    CHECK(html.find("mutedGainDbRef.current[i] ?? 0")
          != std::string::npos);
    CHECK(html.find("hydrateProcessingState(nativeHydration)")
          != std::string::npos);
    CHECK(html.find("applyHostAutomationState(state)")
          != std::string::npos);
    CHECK(html.find("spectral_resolution_request") == std::string::npos);
    CHECK(html.find("RES {resolution ?") == std::string::npos);
    CHECK(html.find("data-spectr-resolution") == std::string::npos);
}

TEST_CASE("native editor bridge rejects invalid zoom without partial mutation") {
    Rig r;
    const auto before_field = r.proc->field();
    const auto before_viewport = r.proc->viewport();
    const auto before_layout = r.proc->layout();

    const auto response = r.dispatch(
        processing_state_envelope(64, 340.0f, 280.0f, 9, -12.0f, true));
    REQUIRE(response_has_error(response, "invalid viewport"));
    CHECK(r.proc->layout() == before_layout);
    CHECK(r.proc->viewport().min_hz == Approx(before_viewport.min_hz));
    CHECK(r.proc->viewport().max_hz == Approx(before_viewport.max_hz));
    CHECK(r.proc->field().bands[9].gain_db
          == Approx(before_field.bands[9].gain_db));
    CHECK(r.proc->field().bands[9].muted == before_field.bands[9].muted);
}

TEST_CASE("native editor bridge: field contract rejects malformed values atomically") {
    Rig r;
    const auto before = r.proc->field();

    CHECK(response_has_error(r.dispatch(
        R"({"type":"band_field_set","payload":{"n_visible":31,"gain_db":[],"muted":[]}})"),
        "n_visible"));
    CHECK(response_has_error(r.dispatch(
        R"({"type":"band_field_set","payload":{"n_visible":32,"gain_db":[0],"muted":[false]}})"),
        "lengths"));

    auto out_of_range = field_envelope(32, 3, 24.01f, false);
    CHECK(response_has_error(r.dispatch(out_of_range), "within -24 and +24"));
    CHECK(r.proc->field().bands[3].gain_db == Approx(before.bands[3].gain_db));

    CHECK(response_has_error(r.dispatch(
        R"({"type":"band_field_set","payload":{"n_visible":32,"gain_db":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0],"muted":[false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,false,0]}})"),
        "boolean"));
}

TEST_CASE("native ScriptEngine calls the same Spectr field contract") {
    Rig r;
    pulp::view::ScriptEngine engine;
    r.bridge.attach_native_runtime(engine, "__spectrDispatch");

    const auto envelope = field_envelope(32, 11, 6.25f, true);
    const auto result = engine.evaluate(
        "__spectrDispatch(JSON.stringify(" + envelope + "))");

    REQUIRE(result.isString());
    CHECK(response_ok(std::string(result.getString())));
    CHECK(r.proc->field().bands[11].gain_db == Approx(6.25f));
    CHECK(r.proc->field().bands[11].muted);
}

TEST_CASE("CLI proof: JS field dispatch reaches C++ DSP and produces digital silence") {
    Rig r;
    // Measured through the Mixing renderer, whose WOLA latency the energy
    // window below skips; the new-instance default is Tracking.
    REQUIRE(r.proc->set_render_mode(spectr::MaskRenderMode::linear_phase));
    pulp::format::PrepareContext prepare;
    prepare.sample_rate = 48000.0;
    prepare.max_buffer_size = 512;
    prepare.input_channels = 1;
    prepare.output_channels = 1;
    r.proc->prepare(prepare);

    pulp::view::ScriptEngine engine;
    r.bridge.attach_native_runtime(engine, "__spectrDispatch");
    const auto envelope = field_envelope(32, 0, 0.0f, false, true);
    const auto response = engine.evaluate(
        "__spectrDispatch(JSON.stringify(" + envelope + "))");
    REQUIRE(response.isString());
    REQUIRE(response_ok(std::string(response.getString())));

    constexpr std::size_t block_size = 512;
    constexpr std::size_t required = static_cast<std::size_t>(
        spectr::kSpectralLatency + spectr::kSpectralFftSize + 1024);
    constexpr std::size_t total =
        ((required + block_size - 1) / block_size) * block_size;
    std::vector<float> input(total), output(total, 1.0f);
    for (std::size_t i = 0; i < total; ++i) {
        input[i] = 0.5f * std::sin(2.0 * 3.14159265358979323846 * 997.0
                                  * static_cast<double>(i) / 48000.0);
    }
    pulp::midi::MidiBuffer midi_in, midi_out;
    pulp::format::ProcessContext context;
    context.sample_rate = 48000.0;
    context.num_samples = static_cast<std::uint32_t>(block_size);

    for (std::size_t offset = 0; offset < total; offset += block_size) {
        const float* input_channels[] = {input.data() + offset};
        float* output_channels[] = {output.data() + offset};
        pulp::audio::BufferView<const float> input_view(input_channels, 1, block_size);
        pulp::audio::BufferView<float> output_view(output_channels, 1, block_size);
        r.proc->process(output_view, input_view, midi_in, midi_out, context);
    }

    double output_energy = 0.0;
    // Ignore startup latency so this cannot pass merely because WOLA has not
    // emitted a frame yet.
    for (std::size_t i = static_cast<std::size_t>(spectr::kSpectralLatency);
         i < output.size(); ++i)
        output_energy += output[i] * output[i];
    CHECK(output_energy == Approx(0.0).margin(1.0e-12));
}

TEST_CASE("CLI proof: zoomed viewport passes its island and mutes outside") {
    const auto render_peak = [](float frequency_hz) {
        Rig r;
        // The mask's own isolation, without Auto Gain make-up.
        r.store.set_value(spectr::kParamAutoGain, 0.0f);
        pulp::format::PrepareContext prepare;
        prepare.sample_rate = 48000.0;
        prepare.max_buffer_size = 512;
        prepare.input_channels = 1;
        prepare.output_channels = 1;
        r.proc->prepare(prepare);
        REQUIRE(response_ok(r.dispatch(
            processing_state_envelope(32, 1000.0f, 2000.0f,
                                      0, 0.0f, false, true))));

        constexpr std::size_t block_size = 512;
        constexpr std::size_t blocks = static_cast<std::size_t>(
            (spectr::kSpectralLatency + spectr::kSpectralFftSize
             + 4 * static_cast<int>(block_size)
             + static_cast<int>(block_size) - 1)
            / static_cast<int>(block_size));
        std::vector<float> input(block_size), output(block_size);
        pulp::midi::MidiBuffer midi_in, midi_out;
        pulp::format::ProcessContext context;
        context.sample_rate = 48000.0;
        context.num_samples = static_cast<std::uint32_t>(block_size);

        float settled_peak = 0.0f;
        for (std::size_t block = 0; block < blocks; ++block) {
            for (std::size_t sample = 0; sample < block_size; ++sample) {
                const auto absolute = block * block_size + sample;
                input[sample] = 0.5f * std::sin(
                    2.0 * 3.14159265358979323846 * frequency_hz
                    * static_cast<double>(absolute) / 48000.0);
            }
            const float* in_channels[] = {input.data()};
            float* out_channels[] = {output.data()};
            pulp::audio::BufferView<const float> in_view(
                in_channels, 1, block_size);
            pulp::audio::BufferView<float> out_view(
                out_channels, 1, block_size);
            r.proc->process(out_view, in_view, midi_in, midi_out, context);
            if (block * block_size >= static_cast<std::size_t>(
                    spectr::kSpectralLatency + spectr::kSpectralFftSize)) {
                for (const auto value : output)
                    settled_peak = std::max(settled_peak, std::abs(value));
            }
        }
        return settled_peak;
    };

    // All tones are FFT-bin-centred. With the HPF/LPF edge bands muted, the
    // first and last prove rejection below and above the isolated viewport,
    // while the middle tone proves the selected island still passes.
    CHECK(render_peak(187.5f) < 1.0e-6f);
    CHECK(render_peak(1500.0f) > 0.4f);
    CHECK(render_peak(6000.0f) < 1.0e-6f);
}

TEST_CASE("M9.5 bridge: malformed JSON returns error") {
    Rig r;
    const auto resp = r.dispatch(
                                                   "not json");
    CHECK(response_has_error(resp, "malformed JSON"));
}

TEST_CASE("M9.5 bridge: missing 'type' returns error") {
    Rig r;
    const auto resp = r.dispatch(
                                                   R"({"payload":{}})");
    CHECK(response_has_error(resp, "'type'"));
}

TEST_CASE("M9.5 bridge: unknown type returns error") {
    Rig r;
    const auto resp = r.dispatch(
                                                   R"({"type":"not_a_message"})");
    CHECK(response_has_error(resp, "unknown message type"));
}

TEST_CASE("M9.5 bridge paint: paint without paint_start is rejected") {
    Rig r;
    const auto resp = r.dispatch(
        R"({"type":"paint","payload":{"mode":"Sculpt","start_band":0,"start_value":0,
            "current_band":3,"current_value":-6,"n_visible":32}})");
    CHECK(response_has_error(resp, "paint without paint_start"));
}

TEST_CASE("M9.5 bridge paint: start → paint → end mutates the field") {
    Rig r;
    // Start with a neutral field.
    r.proc->field() = BandField{};

    REQUIRE(response_ok(r.dispatch(
            R"({"type":"paint_start"})")));

    // Sculpt drag from band 2 (0 dB) to band 5 (-6 dB).
    REQUIRE(response_ok(r.dispatch(
            R"({"type":"paint","payload":{"mode":"Sculpt","start_band":2,"start_value":0,
                "current_band":5,"current_value":-6,"n_visible":32}})")));

    // Bands 2..5 should now sit at -6 dB.
    for (std::size_t i = 2; i <= 5; ++i) {
        CHECK(r.proc->field().bands[i].gain_db == Approx(-6.0f));
    }
    // Bands outside the drag untouched.
    CHECK(r.proc->field().bands[0].gain_db == Approx(0.0f));

    REQUIRE(response_ok(r.dispatch(
            R"({"type":"paint_end"})")));

    // After end, a paint without a new start fails.
    const auto after = r.dispatch(
        R"({"type":"paint","payload":{"mode":"Sculpt","start_band":0,"start_value":0,
            "current_band":0,"current_value":-3,"n_visible":32}})");
    CHECK(response_has_error(after, "paint without paint_start"));
}

TEST_CASE("M9.5 bridge paint: unknown mode returns error without mutating") {
    Rig r;
    const auto before = r.proc->field().bands[0].gain_db;
    REQUIRE(response_ok(r.dispatch(
            R"({"type":"paint_start"})")));
    const auto resp = r.dispatch(
        R"({"type":"paint","payload":{"mode":"Blaster","start_band":0,"start_value":0,
            "current_band":3,"current_value":-6,"n_visible":32}})");
    CHECK(response_has_error(resp, "unknown edit mode"));
    CHECK(r.proc->field().bands[0].gain_db == Approx(before));
}

TEST_CASE("M9.5 bridge morph: clamps t and applies to live field") {
    Rig r;
    // Populate A with -10 dB flat, B with +10 dB flat.
    for (auto& b : r.proc->field().bands) b.gain_db = -10.0f;
    r.proc->field().bands[3].muted = false;
    r.proc->capture_snapshot(SnapshotBank::Slot::A);
    for (auto& b : r.proc->field().bands) b.gain_db = +10.0f;
    r.proc->field().bands[3].muted = true;
    r.proc->capture_snapshot(SnapshotBank::Slot::B);

    const auto midpoint = r.dispatch(
            R"({"type":"morph","payload":{"t":0.5,"revision":41}})");
    REQUIRE(response_ok(midpoint));
    CHECK(r.proc->field().bands[0].gain_db == Approx(0.0f));
    CHECK(r.proc->field().bands[3].muted); // B owns the exact midpoint.
    const auto midpoint_payload = choc::json::parse(midpoint);
    // The legacy `revision` field is not authoritative. Only
    // `expected_revision` participates in optimistic concurrency, and the
    // editor authority owns the monotonic response revision.
    CHECK(midpoint_payload["revision"].get<int64_t>() == 1);
    CHECK(midpoint_payload["muted"][3].getBool());
    CHECK(midpoint_payload["snapshots"]["A"]["populated"].getBool());
    CHECK(midpoint_payload["snapshots"]["B"]["populated"].getBool());

    // Out-of-range t clamps rather than erroring.
    REQUIRE(response_ok(r.dispatch(
            R"({"type":"morph","payload":{"t":5.0}})")));
    CHECK(r.proc->field().bands[0].gain_db == Approx(+10.0f));

    REQUIRE(response_ok(r.dispatch(
            R"({"type":"morph","payload":{"t":-2.0}})")));
    CHECK(r.proc->field().bands[0].gain_db == Approx(-10.0f));
}

TEST_CASE("M9.5 bridge capture_snapshot: slot string is required") {
    Rig r;
    r.proc->field().bands[10].gain_db = -4.0f;

    const auto bad = r.dispatch(
        R"({"type":"capture_snapshot"})");
    CHECK(response_has_error(bad, "'A' or 'B'"));

    const auto captured = r.dispatch(
            R"({"type":"capture_snapshot","payload":{"slot":"A","revision":7}})");
    REQUIRE(response_ok(captured));
    CHECK(r.proc->snapshots().has(SnapshotBank::Slot::A));
    CHECK(r.proc->snapshots().a.field.bands[10].gain_db == Approx(-4.0f));
    const auto captured_payload = choc::json::parse(captured);
    CHECK(captured_payload["revision"].get<int64_t>() == 1);
    CHECK(captured_payload["snapshots"]["A"]["populated"].getBool());

    REQUIRE(response_ok(r.dispatch(
            R"({"type":"capture_snapshot","payload":{"slot":"B"}})")));
    CHECK(r.proc->snapshots().has(SnapshotBank::Slot::B));
}

TEST_CASE("bridge band_group_set makes a group of the given bands for one LFO, and the payload lists it") {
    Rig r;
    CHECK(response_has_error(r.dispatch(R"({"type":"band_group_set"})"), "bands, lfo and on"));
    CHECK(response_has_error(r.dispatch(
        R"({"type":"band_group_set","payload":{"bands":[12,99],"lfo":1,"on":true}})"), "0..63"));
    CHECK(response_has_error(r.dispatch(
        R"({"type":"band_group_set","payload":{"bands":[12],"lfo":3,"on":true}})"), "1 or 2"));
    REQUIRE(response_ok(r.dispatch(
        R"({"type":"band_group_set","payload":{"bands":[12,13,14,15],"lfo":1,"on":true,"amount":0.8}})")));
    const auto groups = r.proc->band_groups();
    CHECK(groups[0].mask == (0xFull << 12));
    CHECK(groups[0].lfo[0].enabled);
    CHECK(groups[0].lfo[0].amount == Approx(0.8f));
    CHECK_FALSE(groups[0].lfo[1].enabled);
    // The live modulation payload carries the group as bands + per-LFO rows.
    const auto state = choc::json::parse(r.dispatch(R"({"type":"processing_state_get"})"));
    const auto& listed = state["modulation"]["groups"];
    REQUIRE(listed.isArray());
    REQUIRE(listed.size() == 1);
    CHECK(listed[0]["bands"].size() == 4);
    CHECK(listed[0]["bands"][0].get<int64_t>() == 12);
    CHECK(listed[0]["lfo"][0]["on"].getBool());
    CHECK(listed[0]["lfo"][0]["amount"].get<double>() == Approx(0.8));
    CHECK_FALSE(listed[0]["lfo"][1]["on"].getBool());
    // Switching the only LFO off forgets the group.
    REQUIRE(response_ok(r.dispatch(
        R"({"type":"band_group_set","payload":{"bands":[12,13,14,15],"lfo":1,"on":false}})")));
    CHECK(r.proc->band_groups()[0].mask == 0);
}

TEST_CASE("M9.5 bridge recall_snapshot restores field viewport and layout") {
    Rig r;
    r.proc->set_layout(spectr::Layout::Bands40);
    r.proc->viewport() = {280.0f, 340.0f};
    r.proc->field().bands[9] = {-13.0f, true};
    r.proc->capture_snapshot(SnapshotBank::Slot::A);

    r.proc->set_layout(spectr::Layout::Bands64);
    r.proc->viewport() = {20.0f, 20000.0f};
    r.proc->field().bands[9] = {8.0f, false};

    CHECK(response_has_error(r.dispatch(
        R"({"type":"recall_snapshot","payload":{"slot":"B"}})"), "empty"));
    const auto recalled = r.dispatch(
        R"({"type":"recall_snapshot","payload":{"slot":"A","revision":19}})");
    REQUIRE(response_ok(recalled));
    CHECK(r.proc->layout() == spectr::Layout::Bands40);
    CHECK(r.proc->viewport().min_hz == Approx(280.0f));
    CHECK(r.proc->viewport().max_hz == Approx(340.0f));
    CHECK(r.proc->field().bands[9].gain_db == Approx(-13.0f));
    CHECK(r.proc->field().bands[9].muted);
    const auto recalled_payload = choc::json::parse(recalled);
    CHECK(recalled_payload["revision"].get<int64_t>() == 1);
    CHECK(recalled_payload["n_visible"].get<int64_t>() == 40);
}

TEST_CASE("M9.5 bridge ab_toggle: flips active slot") {
    Rig r;
    CHECK(r.proc->snapshots().active == SnapshotBank::Slot::A);
    REQUIRE(response_ok(r.dispatch(
            R"({"type":"ab_toggle"})")));
    CHECK(r.proc->snapshots().active == SnapshotBank::Slot::B);
    REQUIRE(response_ok(r.dispatch(
            R"({"type":"ab_toggle"})")));
    CHECK(r.proc->snapshots().active == SnapshotBank::Slot::A);
}

TEST_CASE("M9.5 bridge load_pattern: applies by id, errors on unknown") {
    Rig r;
    // Flat factory pattern should land every band at 0 dB.
    for (auto& b : r.proc->field().bands) b.gain_db = -12.0f;

    REQUIRE(response_ok(r.dispatch(
            R"({"type":"load_pattern","payload":{"id":"factory:flat"}})")));
    CHECK(r.proc->field().bands[0].gain_db == Approx(0.0f));
    CHECK(r.proc->field().bands[63].gain_db == Approx(0.0f));

    const auto bad = r.dispatch(
        R"({"type":"load_pattern","payload":{"id":"factory:bogus"}})");
    CHECK(response_has_error(bad, "unknown pattern id"));

    const auto empty = r.dispatch(
        R"({"type":"load_pattern","payload":{}})");
    CHECK(response_has_error(empty, "pattern id missing"));
}

TEST_CASE("native pattern CRUD persists through the plugin state blob") {
    Rig r;
    r.proc->field().bands[4] = {-7.5f, true};

    auto response = r.dispatch(R"({"type":"save_current_pattern","payload":{}})");
    REQUIRE(response_ok(response));
    CHECK(response.find("PATTERN 01") != response.npos);
    REQUIRE(r.proc->patterns().user().size() == 1);
    const auto id = r.proc->patterns().user().front().id;

    response = r.dispatch(std::string{"{\"type\":\"rename_pattern\",\"payload\":{\"id\":\""}
        + id + R"(","name":"MY MASK"}})");
    REQUIRE(response_ok(response));
    CHECK(r.proc->patterns().user().front().name == "MY MASK");

    const auto bytes = r.proc->serialize_plugin_state();
    Rig reopened;
    REQUIRE(reopened.proc->deserialize_plugin_state(bytes));
    REQUIRE(reopened.proc->patterns().user().size() == 1);
    CHECK(reopened.proc->patterns().user().front().name == "MY MASK");
    CHECK(reopened.proc->patterns().user().front().gain_db[4] == Approx(-7.5f));
    CHECK(reopened.proc->patterns().user().front().muted[4]);

    response = reopened.dispatch(std::string{"{\"type\":\"delete_pattern\",\"payload\":{\"id\":\""}
        + id + R"("}})");
    REQUIRE(response_ok(response));
    CHECK(reopened.proc->patterns().user().empty());
}

// Both verbs below existed as PatternLibrary methods with ZERO production
// callers: the editor did each of them by writing its own React state, which
// the next command's response replaces wholesale from this library. So a
// duplicate or a default survived only until the user's next save. The loss is
// invisible to a row count -- a copy being dropped and a save landing cancel
// out in the total -- which is why these assert on ids.

TEST_CASE("native duplicate_pattern puts the copy in the library") {
    Rig r;
    r.proc->field().bands[6] = {-4.25f, false};
    REQUIRE(response_ok(r.dispatch(
        R"({"type":"save_current_pattern","payload":{"name":"SOURCE"}})")));
    REQUIRE(r.proc->patterns().user().size() == 1);
    const auto source_id = r.proc->patterns().user().front().id;

    const auto resp = r.dispatch(
        std::string{"{\"type\":\"duplicate_pattern\",\"payload\":{\"id\":\""}
        + source_id + R"("}})");
    REQUIRE(response_ok(resp));
    REQUIRE(r.proc->patterns().user().size() == 2);

    const auto& copy = r.proc->patterns().user().back();
    CHECK(copy.name == "SOURCE COPY");
    CHECK(copy.id != source_id);
    CHECK(copy.gain_db[6] == Approx(-4.25f));
    // The response names the new pattern, so the editor can select it without
    // guessing which of two same-named rows it just made.
    CHECK(resp.find(copy.id) != std::string::npos);

    // It is in the LIBRARY, not only in a response: it survives the state blob.
    const auto bytes = r.proc->serialize_plugin_state();
    Rig reopened;
    REQUIRE(reopened.proc->deserialize_plugin_state(bytes));
    REQUIRE(reopened.proc->patterns().user().size() == 2);
    CHECK(reopened.proc->patterns().user().back().name == "SOURCE COPY");

    CHECK_FALSE(response_ok(r.dispatch(
        R"({"type":"duplicate_pattern","payload":{"id":"user:nope"}})")));
    CHECK_FALSE(response_ok(r.dispatch(
        R"({"type":"duplicate_pattern","payload":{}})")));
}

TEST_CASE("native set_default_pattern survives a later pattern command") {
    Rig r;
    REQUIRE(response_ok(r.dispatch(
        R"({"type":"save_current_pattern","payload":{"name":"MINE"}})")));
    const auto id = r.proc->patterns().user().front().id;
    // The resting default is a FACTORY pattern, so the COUNT of defaults is
    // one before and after whatever happens. Only the id can see a revert.
    const auto at_rest = r.proc->patterns().default_id();
    CHECK(at_rest != id);

    REQUIRE(response_ok(r.dispatch(
        std::string{"{\"type\":\"set_default_pattern\",\"payload\":{\"id\":\""}
        + id + R"("}})")));
    CHECK(r.proc->patterns().default_id() == id);

    // The revert this exists to catch: one more pattern command used to
    // overwrite the editor's local default from a library that never heard
    // about it.
    REQUIRE(response_ok(r.dispatch(
        R"({"type":"save_current_pattern","payload":{"name":"OTHER"}})")));
    CHECK(r.proc->patterns().default_id() == id);

    const auto bytes = r.proc->serialize_plugin_state();
    Rig reopened;
    REQUIRE(reopened.proc->deserialize_plugin_state(bytes));
    CHECK(reopened.proc->patterns().default_id() == id);

    // Deleting the default returns it to the factory resting value rather
    // than leaving a dangling id nothing resolves.
    REQUIRE(response_ok(reopened.dispatch(
        std::string{"{\"type\":\"delete_pattern\",\"payload\":{\"id\":\""}
        + id + R"("}})")));
    CHECK(reopened.proc->patterns().default_id() == at_rest);

    CHECK_FALSE(response_ok(r.dispatch(
        R"({"type":"set_default_pattern","payload":{"id":"user:nope"}})")));
    CHECK_FALSE(response_ok(r.dispatch(
        R"({"type":"set_default_pattern","payload":{}})")));
}

// Obsolete under pulp#711: the EditorBridge framework takes the
// library by reference at handler registration, so there's no
// "nullptr library" code path to exercise. Unknown-pattern-id is
// the remaining error surface and it's covered by the test above.

// ── M9.5 slice 2 — save_preset / load_preset / param_set ─────────────

TEST_CASE("M9.5 bridge save_preset: returns the preset JSON in the response") {
    Rig r;
    r.store.set_value(spectr::kMix, 42.0f);
    r.proc->field().bands[3].gain_db = -9.0f;

    const auto resp = r.dispatch(
        R"({"type":"save_preset","payload":{"name":"Bridge Save","author":"Daniel"}})");
    REQUIRE(response_ok(resp));
    // Response embeds the preset JSON under "preset_json".
    CHECK(resp.find("preset_json") != std::string::npos);
    CHECK(resp.find("spectr.preset") != std::string::npos);  // format tag
    CHECK(resp.find("Bridge Save") != std::string::npos);    // metadata round-trips
}

TEST_CASE("M9.5 bridge load_preset: applies and echoes metadata") {
    // Build a preset from one rig, load it into another.
    Rig a;
    a.store.set_value(spectr::kMix, 18.0f);
    // Presets serialize the StateStore-authoritative processing state. Seed
    // the band through the same editor bridge used by the shipping UI rather
    // than mutating the processor's derived field cache behind that authority.
    REQUIRE(response_ok(a.dispatch(
        processing_state_envelope(32, 20.0f, 20000.0f, 10, -3.0f))));
    // A stale direct cache mutation must not override the authoritative value.
    a.proc->field().bands[10].gain_db = -11.0f;
    spectr::PresetMetadata meta;
    meta.name = "Bridge Load";
    meta.author = "Test";
    const auto preset = spectr::save_preset_to_string(*a.proc, meta);

    Rig b;
    // Escape the preset JSON inline via choc so the test doesn't have to
    // hand-escape quotes in a raw string.
    auto payload = choc::value::createObject("LoadPayload");
    payload.addMember("preset_json", preset);
    auto envelope = choc::value::createObject("Envelope");
    envelope.addMember("type", "load_preset");
    envelope.addMember("payload", payload);
    const auto envelope_json = choc::json::toString(envelope, /*useLineBreaks=*/false);

    const auto resp = b.dispatch(
                                                   envelope_json);
    REQUIRE(response_ok(resp));
    CHECK(resp.find("Bridge Load") != std::string::npos);
    CHECK(resp.find("\"author\": \"Test\"") != std::string::npos);
    CHECK(b.store.get_value(spectr::kMix) == Approx(18.0f));
    CHECK(b.proc->field().bands[10].gain_db == Approx(-3.0f));
}

TEST_CASE("M9.5 bridge load_preset: missing preset_json errors") {
    Rig r;
    const auto resp = r.dispatch(
        R"({"type":"load_preset","payload":{}})");
    CHECK(response_has_error(resp, "preset_json missing"));
}

TEST_CASE("M9.5 bridge load_preset: malformed preset surfaces the load error") {
    Rig r;
    const auto resp = r.dispatch(
        R"({"type":"load_preset","payload":{"preset_json":"not valid"}})");
    CHECK(response_has_error(resp, "JSON"));
}

TEST_CASE("M9.5 bridge param_set: writes to the StateStore") {
    Rig r;
    CHECK(r.store.get_value(spectr::kMix) == Approx(100.0f));   // default
    const auto resp = r.dispatch(
        R"({"type":"param_set","payload":{"id":1,"value":73.5}})");
    REQUIRE(response_ok(resp));
    CHECK(r.store.get_value(spectr::kMix) == Approx(73.5f));
}

TEST_CASE("M9.5 bridge param_set: missing id or value errors") {
    Rig r;
    const auto no_id = r.dispatch(
        R"({"type":"param_set","payload":{"value":0}})");
    CHECK(response_has_error(no_id, "param id missing"));

    const auto no_val = r.dispatch(
        R"({"type":"param_set","payload":{"id":1}})");
    CHECK(response_has_error(no_val, "param value missing"));
}

TEST_CASE("modulation target bridge accepts all and none target sets") {
    Rig r;
    const auto all = r.dispatch(
        R"({"type":"modulation_targets_set","payload":{"targets":["bank","snapshot-a","snapshot-b","morph"]}})");
    REQUIRE(response_ok(all));
    CHECK(r.proc->modulation_settings().target_mask == 0x0f);

    const auto none = r.dispatch(
        R"({"type":"modulation_targets_set","payload":{"targets":[]}})");
    REQUIRE(response_ok(none));
    CHECK(r.proc->modulation_settings().target_mask == 0x00);

    const auto unknown = r.dispatch(
        R"({"type":"modulation_targets_set","payload":{"targets":["sidechain"]}})");
    CHECK(response_has_error(unknown, "unknown modulation target"));
}

// ── M9.5 slice 2 — PatternLibrary persistence through plugin_state ──

TEST_CASE("M9.5 plugin_state: user patterns round-trip through serialize") {
    Rig a;
    // Save a user pattern with distinctive state.
    a.proc->field().bands[5].gain_db = -7.0f;
    a.proc->field().bands[6].gain_db = +2.0f;
    const auto p = a.proc->patterns().save_current(a.proc->field(), "BridgeRoundTrip");
    REQUIRE_FALSE(p.id.empty());

    const auto blob = a.proc->serialize_plugin_state();

    Rig b;
    // Fresh rig starts with only factory patterns.
    REQUIRE(b.proc->patterns().user().empty());
    REQUIRE(b.proc->deserialize_plugin_state(blob));
    // After load, the user pattern is back and factory presets are
    // still there (rebuilt at PatternLibrary construction).
    CHECK(b.proc->patterns().factory().size() == a.proc->patterns().factory().size());
    CHECK(b.proc->patterns().user().size() == 1);
    CHECK(b.proc->patterns().user().front().name == "BridgeRoundTrip");
    CHECK(b.proc->patterns().user().front().gain_db[5] == Approx(-7.0f));
    CHECK(b.proc->patterns().user().front().gain_db[6] == Approx(+2.0f));
}

TEST_CASE("M9.5 plugin_state: empty-span reset clears user patterns") {
    Rig r;
    r.proc->patterns().save_current(r.proc->field(), "Temp");
    REQUIRE_FALSE(r.proc->patterns().user().empty());
    // pulp#625 contract: empty span means "reset to defaults".
    REQUIRE(r.proc->deserialize_plugin_state({}));
    CHECK(r.proc->patterns().user().empty());
    // Factories still present (reconstructed by PatternLibrary()).
    CHECK_FALSE(r.proc->patterns().factory().empty());
}

TEST_CASE("M9.5 plugin_state: malformed pattern envelope is failure-atomic") {
    Rig r;
    const auto saved = r.proc->patterns().save_current(r.proc->field(), "KEEP");
    REQUIRE(r.proc->patterns().set_default(saved.id));

    for (const std::string json : {
        R"({"version":2,"patterns_json":17})",
        R"({"version":2,"patterns_json":"{\"format\":\"spectr.patterns\",\"version\":1,\"patterns\":[{\"id\":\"user:bad\",\"name\":\"BAD\",\"source\":\"user\",\"created_at\":\"now\",\"updated_at\":\"now\",\"gain_db\":[1e999],\"muted\":[false]}],\"default_id\":\"factory:flat\"}"})",
    }) {
        const std::vector<std::uint8_t> bytes(json.begin(), json.end());
        CHECK_FALSE(r.proc->deserialize_plugin_state(bytes));
        REQUIRE(r.proc->patterns().user().size() == 1);
        CHECK(r.proc->patterns().user().front().id == saved.id);
        CHECK(r.proc->patterns().user().front().name == "KEEP");
        CHECK(r.proc->patterns().default_id() == saved.id);
    }
}

TEST_CASE("plugin state migrates finite legacy gains without float overflow") {
    Rig r;

    const std::string live_overflow =
        R"({"version":1,"band_gain":[-36,1e100]})";
    const std::vector<std::uint8_t> live_bytes(
        live_overflow.begin(), live_overflow.end());
    REQUIRE(r.proc->deserialize_plugin_state(live_bytes));
    CHECK(r.proc->field().bands[0].gain_db == Approx(spectr::kBandGainMinDb));
    CHECK(r.proc->field().bands[1].gain_db == Approx(spectr::kBandGainMaxDb));
    CHECK(std::isfinite(r.proc->field().bands[1].gain_db));

    const std::string snapshot_overflow =
        R"({"version":2,"band_gain":[0],"snapshots":{"a":{"populated":true,"band_gain":[1e100]}}})";
    const std::vector<std::uint8_t> snapshot_bytes(
        snapshot_overflow.begin(), snapshot_overflow.end());
    REQUIRE(r.proc->deserialize_plugin_state(snapshot_bytes));
    CHECK(r.proc->snapshots().a.field.bands[0].gain_db
          == Approx(spectr::kBandGainMaxDb));
    CHECK(std::isfinite(r.proc->snapshots().a.field.bands[0].gain_db));
}

TEST_CASE("plugin state rejects non-finite gain encodings failure-atomically") {
    for (const std::string json : {
        R"({"version":2,"band_gain":[1e999]})",
        R"({"version":2,"band_gain":["Infinity"]})",
        R"({"version":2,"band_gain":[0],"snapshots":{"a":{"populated":true,"band_gain":[1e999]}}})",
    }) {
        Rig r;
        r.proc->field().bands[0].gain_db = 7.0f;
        r.proc->capture_snapshot(SnapshotBank::Slot::B);
        const auto before_b = r.proc->snapshots().b.field.bands[0].gain_db;
        const std::vector<std::uint8_t> bytes(json.begin(), json.end());
        CHECK_FALSE(r.proc->deserialize_plugin_state(bytes));
        CHECK(r.proc->field().bands[0].gain_db == Approx(7.0f));
        CHECK(r.proc->snapshots().b.field.bands[0].gain_db == Approx(before_b));
    }
}

TEST_CASE("freeze: hydration carries the toggle and the Length; freeze_length_set validates",
          "[bridge][freeze][freeze-length]") {
    Rig r;
    const auto hydrate = [&] {
        return spectr::make_editor_state_payload(*r.proc);
    };
    auto payload = hydrate();
    REQUIRE(payload.hasObjectMember("freeze"));
    CHECK_FALSE(payload["freeze"]["frozen"].getBool());
    // The old seconds setting is gone from the wire.
    CHECK_FALSE(payload["freeze"].hasObjectMember("hold_seconds"));
    const auto length = payload["freeze"]["length"];
    CHECK(length["preset"].getInt32() == spectr::kDefaultLengthPreset);
    CHECK(std::string(length["label"].getString()) == "1 bar");
    // The vocabulary comes from the model, one entry per canonical fraction.
    const auto fractions = payload["freeze"]["length_fractions"];
    REQUIRE(fractions.size() == spectr::kLengthFractions.size());
    for (std::uint32_t i = 0; i < fractions.size(); ++i)
        CHECK(fractions[i].getString() == spectr::kLengthFractions[i].text);
    const auto presets = payload["freeze"]["length_presets"];
    REQUIRE(presets.size() == spectr::kLengthPresets.size());
    CHECK(std::string(presets[0]["label"].getString()) == "1/32 bar");
    CHECK(std::string(presets[15]["label"].getString()) == "15/16 bar");
    CHECK(std::string(presets[16]["label"].getString()) == "1 bar");
    CHECK(std::string(presets[19]["label"].getString()) == "8 bars");
    CHECK(payload["freeze"]["length_max_bars"].getInt32() == 128);

    // The toggle is the host parameter, written the way the editor writes it.
    REQUIRE(response_ok(r.dispatch(
        R"({"type":"param_set","payload":{"id":3,"value":1}})")));
    CHECK(r.store.get_value(spectr::kParamFreeze) == 1.0f);
    CHECK(hydrate()["freeze"]["frozen"].getBool());

    // A common length selects its preset, as one complete host gesture so a
    // host recording in Touch / Latch / Write keeps it.
    std::vector<std::pair<char, pulp::state::ParamID>> gestures;
    r.store.set_gesture_callbacks(
        [&](pulp::state::ParamID id) { gestures.emplace_back('b', id); },
        [&](pulp::state::ParamID id) { gestures.emplace_back('e', id); });
    REQUIRE(response_ok(r.dispatch(
        R"({"type":"freeze_length_set","payload":{"bars":2,"fraction":"0"}})")));
    REQUIRE(gestures.size() == 2);
    CHECK(gestures[0] == std::pair<char, pulp::state::ParamID>{'b', spectr::kParamFreezeLength});
    CHECK(gestures[1] == std::pair<char, pulp::state::ParamID>{'e', spectr::kParamFreezeLength});
    CHECK(r.store.get_value(spectr::kParamFreezeLength) == 17.0f);
    CHECK(r.proc->freeze_length() == spectr::FreezeLength{2, spectr::LengthFraction::zero});
    // Anything else is the custom length, selected by "Custom".
    const auto custom = r.dispatch(
        R"({"type":"freeze_length_set","payload":{"bars":1,"fraction":"1/8"}})");
    REQUIRE(response_ok(custom));
    CHECK(custom.find("1 1/8 bars") != std::string::npos);
    CHECK(r.store.get_value(spectr::kParamFreezeLength)
          == static_cast<float>(spectr::kLengthPresetCustom));
    CHECK(r.proc->freeze_length() == spectr::FreezeLength{1, spectr::LengthFraction::f1_8});

    // Refused, and nothing moves.
    for (const char* bad : {
             R"({"type":"freeze_length_set","payload":{"bars":129,"fraction":"0"}})",
             R"({"type":"freeze_length_set","payload":{"bars":-1,"fraction":"1/8"}})",
             R"({"type":"freeze_length_set","payload":{"bars":0,"fraction":"0"}})",
             R"({"type":"freeze_length_set","payload":{"bars":1,"fraction":"1/5"}})",
             R"({"type":"freeze_length_set","payload":{"bars":1.5,"fraction":"0"}})",
             R"({"type":"freeze_length_set","payload":{"bars":"","fraction":"0"}})",
             R"({"type":"freeze_length_set","payload":{"bars":1}})"}) {
        INFO(bad);
        CHECK_FALSE(response_ok(r.dispatch(bad)));
        CHECK(r.proc->freeze_length() == spectr::FreezeLength{1, spectr::LengthFraction::f1_8});
    }
    CHECK(response_has_error(r.dispatch(
        R"({"type":"freeze_length_set","payload":{"bars":129,"fraction":"0"}})"), "128"));

    // The editor's preview: the model's label and verdict, nothing committed.
    const auto preview = r.dispatch(
        R"({"type":"freeze_length_describe","payload":{"bars":2,"fraction":"3/16"}})");
    REQUIRE(response_ok(preview));
    CHECK(preview.find("2 3/16 bars") != std::string::npos);
    CHECK(preview.find("\"valid\": true") != std::string::npos);
    const auto zero = r.dispatch(
        R"({"type":"freeze_length_describe","payload":{"bars":0,"fraction":"0"}})");
    REQUIRE(response_ok(zero));
    CHECK(zero.find("\"valid\": false") != std::string::npos);
    CHECK(zero.find("longer than 0") != std::string::npos);
    CHECK(r.proc->freeze_length() == spectr::FreezeLength{1, spectr::LengthFraction::f1_8});
}

// Settings' UPDATES group asks Pulp's update service through these messages.
// The editor code is shared by every format: with no service installed (every
// plug-in, and these tests) they must answer "not available" so the group
// renders nothing; with one installed (the standalone) they drive it.
#if __has_include(<pulp/format/app_updates.hpp>)
#include <pulp/format/app_updates.hpp>

namespace {
struct RecordingUpdateService final : pulp::format::AppUpdateService {
    int checks = 0;
    bool automatic = true;
    pulp::format::AppUpdateStatus status() const override {
        pulp::format::AppUpdateStatus s;
        s.available = true;
        s.can_check_now = true;
        s.automatic_checks = automatic;
        s.app_name = "Spectr";
        s.version = "1.0.7";
        s.installer = pulp::format::AppUpdateInstaller::package;
        s.releases_url = "https://github.com/danielraffel/spectr/releases";
        return s;
    }
    bool check_for_updates() override { ++checks; return true; }
    bool set_automatic_checks(bool on) override { automatic = on; return true; }
};
} // namespace

TEST_CASE("Editor bridge: update messages report unavailable without a service (plug-ins)",
          "[editor_bridge][updates]") {
    pulp::format::set_app_update_service(nullptr);
    Rig rig;
    const auto r = rig.dispatch(R"({"type":"pulp_updates_get","payload":{}})");
    REQUIRE(response_ok(r));
    CHECK(choc::json::parse(r)["available"].getBool() == false);
    const auto c = rig.dispatch(R"({"type":"pulp_updates_check","payload":{}})");
    CHECK(choc::json::parse(c)["started"].getBool() == false);
}

TEST_CASE("Editor bridge: update messages drive the standalone's update service",
          "[editor_bridge][updates]") {
    auto service = std::make_shared<RecordingUpdateService>();
    pulp::format::set_app_update_service(service);
    Rig rig;
    const auto r = choc::json::parse(rig.dispatch(R"({"type":"pulp_updates_get","payload":{}})"));
    CHECK(r["available"].getBool());
    CHECK(std::string(r["note"].getString()).find("administrator password") != std::string::npos);
    rig.dispatch(R"({"type":"pulp_updates_check","payload":{}})");
    CHECK(service->checks == 1);
    rig.dispatch(R"({"type":"pulp_updates_set_automatic","payload":{"on":false}})");
    CHECK_FALSE(service->automatic);
    pulp::format::set_app_update_service(nullptr);
}
#endif
