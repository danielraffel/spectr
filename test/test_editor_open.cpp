// Editor-open contract for plug-in hosts.
//
// A host builds the editor view synchronously and shows nothing of it until
// that call returns. In Logic the plug-in window is just Logic's header strip
// (power, preset, Editor, link) for the whole call, then grows to the editor's
// size. Evaluating the captured document inside that call made the header-only
// window last ~1.4 s on an M5 Max and much longer under load
// (tools/editor_open_probe.mm measures it through the real AU v2 Cocoa view).
//
// These tests pin the contract that removes that phase: inside a host's
// view-creation call create_view() hands back a correctly sized root whose
// session has NOT evaluated anything yet, and the document mounts on the
// view's second frame, at the size the host reported.
//
// Pulp owns this: ViewBridge holds view::ScopedDeferredDocumentLoad around
// create_view() for every plug-in format and the session evaluates from its
// second idle poll.

#include "spectr/spectr.hpp"
#include "spectr/editor_resize.hpp"
#include "spectr/param_surface.hpp"

#include <catch2/catch_test_macros.hpp>
#include <pulp/state/store.hpp>
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
#include "vellum_editor_harness.hpp"
#include "spectr_native_assets_data.hpp"
#include <choc/text/choc_JSON.h>
#include <vellum/view/layout_snapshot.hpp>
#include <vellum/view/widget_bridge.hpp>
#pragma push_macro("PULP_VIEW_HAS_AUDIO_WIDGETS")
#undef PULP_VIEW_HAS_AUDIO_WIDGETS
#include <vellum/view/widgets.hpp>
#pragma pop_macro("PULP_VIEW_HAS_AUDIO_WIDGETS")
#else
#include <pulp/view/frame_clock.hpp>
#include <pulp/view/layout_snapshot.hpp>
#include <pulp/view/scripted_ui.hpp>
#include <pulp/view/widget_bridge.hpp>
#include <pulp/view/widgets.hpp>
#endif

#include <memory>
#include <optional>
#include <string_view>

namespace {

using spectr::editor_view::View;

const spectr::editor_view::Label* find_label(const View& view, std::string_view text) {
    if (const auto* label = dynamic_cast<const spectr::editor_view::Label*>(&view);
        label != nullptr && label->text() == text)
        return label;
    for (std::size_t index = 0; index < view.child_count(); ++index)
        if (const auto* match = find_label(*view.child_at(index), text))
            return match;
    return nullptr;
}

struct EditorHarness {
    pulp::state::StateStore store;
    spectr::Spectr processor;
    spectr::editor_view::FrameClock clock;
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
    std::optional<pulp::format::StateStoreParamPort> port;
    std::optional<spectr_test::VellumContext> context;
    std::unique_ptr<pulp::format::Editor> editor;
    spectr::vellum_editor::RootView* root = nullptr;
#else
    std::unique_ptr<View> root;
#endif

    EditorHarness() {
        processor.set_state_store(&store);
        processor.define_parameters(store);
        pulp::format::PrepareContext prepare;
        prepare.sample_rate = 48000.0;
        prepare.max_buffer_size = 256;
        prepare.input_channels = 2;
        prepare.output_channels = 2;
        processor.prepare(prepare);
    }
    ~EditorHarness() { close(); }

    void close() {
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
        editor.reset();
        root = nullptr;
#else
        if (root) processor.on_view_closed(*root);
        root.reset();
#endif
    }

    auto* session() {
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
        return processor.native_scripted_ui();
#else
        return processor.active_scripted_ui();
#endif
    }

    void resize(std::uint32_t w, std::uint32_t h) {
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
        REQUIRE(editor->set_size({w, h, 1.0}));
#else
        processor.on_view_resized(*root, w, h);
#endif
    }
    // `deferred` opens the view the way a plug-in host does: inside the
    // view-creation guard Pulp's ViewBridge holds for hosted editors.
    void open_view(bool deferred = false) {
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
        port.emplace(store);
        context.emplace(*port);
        context->kind = deferred ? pulp::format::EditorHostKind::plugin
                                 : pulp::format::EditorHostKind::standalone;
        auto* factory = pulp::vellum::generated::SpectrVellumEditor();
        editor = factory->create(processor, *context, pulp::format::EditorRole::editor);
        REQUIRE(editor != nullptr);
        root = dynamic_cast<spectr::vellum_editor::RootView*>(processor.native_editor_root());
        REQUIRE(root != nullptr);
        root->set_frame_clock(&clock);
        root->editor_opened();
#else
        std::optional<pulp::view::ScopedDeferredDocumentLoad> guard;
        if (deferred) guard.emplace();
        root = processor.create_view();
        REQUIRE(root != nullptr);
        root->set_bounds({0, 0, 1320, 860});
        root->set_frame_clock(&clock);
        root->layout_children();
        processor.on_view_opened(*root);
#endif
    }
    // One host frame: the idle pump polls the session, then the frame clock
    // ticks -- the order ViewBridge's idle pump and the GPU host run them.
    void frame() {
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
        editor->idle();
#else
        if (auto* ui = session()) ui->poll();
#endif
        clock.tick(1.0f / 60.0f);
    }
    spectr::editor_view::WidgetBridge* bridge() {
        auto* ui = session();
        return ui ? ui->bridge() : nullptr;
    }
};

}  // namespace

TEST_CASE("the editor reports its full preferred size before it has evaluated anything",
          "[editor-open]") {
    // The size a host sizes its window to is a compile-time constant, never
    // something the document computes, so it is correct at view creation.
    EditorHarness h;
    const auto size = h.processor.view_size();
    CHECK(size.preferred_width >= 990u);
    CHECK(size.preferred_height >= 645u);
}

TEST_CASE("a deferred editor returns unevaluated and mounts on its second frame",
          "[editor-open]") {
    EditorHarness h;
    h.open_view(/*deferred=*/true);

    // Returned to the host before any script ran: a session exists (the
    // adapter needs it to wire the GPU surface), its realm does not.
    REQUIRE(h.session() != nullptr);
    CHECK(h.bridge() == nullptr);
    CHECK(find_label(*h.root, "CLEAR") == nullptr);

    // Host resizes before the first frame are kept, not dropped.
    h.resize(990, 645);
    CHECK(h.bridge() == nullptr);

    // Frame 1 paints the empty editor; nothing is evaluated yet.
    h.frame();
    CHECK(h.bridge() == nullptr);

    // Frame 2 evaluates the document.
    h.frame();
    REQUIRE(h.bridge() != nullptr);
    for (int frame = 0; frame < 16; ++frame) h.frame();
    CHECK(find_label(*h.root, "CLEAR") != nullptr);
    // Under the pinned viewport the root stays at the authored box whatever
    // host size was reported before the document existed.
    CHECK(h.root->bounds().width == static_cast<float>(spectr::kEditorDesignWidth));
    CHECK(h.root->bounds().height == static_cast<float>(spectr::kEditorDesignHeight));
}

TEST_CASE("a deferred editor closed before its second frame tears down cleanly",
          "[editor-open]") {
    EditorHarness h;
    h.open_view(/*deferred=*/true);
    h.frame();
    h.close();
    // The analyzer subscription went with the editor; ticking must not reach
    // a stale load.
    h.clock.tick(1.0f / 60.0f);
    h.clock.tick(1.0f / 60.0f);
    CHECK(h.session() == nullptr);

    // And a reopen evaluates normally.
    h.open_view(/*deferred=*/true);
    h.frame();
    h.frame();
    CHECK(h.bridge() != nullptr);
}

TEST_CASE("without deferral the document is mounted when create_view returns",
          "[editor-open]") {
    // The default every in-process harness relies on (tests, native-shot).
    EditorHarness h;
    h.open_view();
    CHECK(h.bridge() != nullptr);
}

#if !defined(SPECTR_VELLUM_EDITOR_PACKAGE)
#include <pulp/view/js_engine.hpp>
#endif

TEST_CASE("an editor open evaluates the document once and a reopen reuses its bytecode",
          "[editor-open]") {
    // Counts, not wall time: a first load must not also evaluate the
    // document on a throwaway probe realm, and a reopen in the same process
    // must read the runtime bundle's compiled bytecode instead of parsing it.
    EditorHarness h;
    h.open_view(/*deferred=*/true);
    h.frame();
    h.frame();
    REQUIRE(h.bridge() != nullptr);
    CHECK(h.session()->probe_realm_evaluations() == 0);

    h.close();
    const auto before = spectr::editor_view::script_bytecode_cache_stats();
    h.open_view(/*deferred=*/true);
    h.frame();
    h.frame();
    REQUIRE(h.bridge() != nullptr);
    const auto after = spectr::editor_view::script_bytecode_cache_stats();
    CHECK(after.hits > before.hits);
    CHECK(after.compiles == before.compiles);
    CHECK(h.session()->probe_realm_evaluations() == 0);
}

namespace {
// load_script returns nothing, so a value rides back as an exception's text.
std::string read_js(spectr::editor_view::WidgetBridge& bridge, const std::string& expr) {
    try {
        bridge.load_script("throw new Error('PULPVALUE:' + (" + expr + ") + ':PULPEND');",
                           "spectr-editor-open-read");
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        const auto at = msg.find("PULPVALUE:");
        const auto end = msg.find(":PULPEND", at);
        if (at != std::string::npos && end != std::string::npos)
            return msg.substr(at + 10, end - at - 10);
        return "error:" + msg;
    }
    return "no-value";
}

long read_js_int(spectr::editor_view::WidgetBridge& bridge, const std::string& expr) {
    const auto text = read_js(bridge, "String(" + expr + ")");
    try {
        return std::stol(text);
    } catch (...) {
        FAIL("not an integer: " << expr << " -> " << text);
    }
    return -1;
}
}  // namespace

TEST_CASE("an editor open commits nothing after the document mounts",
          "[editor-open]") {
    // Counts, not wall time. Every React commit that touches a host node
    // re-applies the captured document (20-45 ms each on this one), and the
    // open used to make six after the mount: a promise-driven modulation
    // read (2), build info (1), the hydrate frame (1), a passive effect that
    // handed the hydrate to the bank (1) and the tracing badge (1). The
    // editor now reads the processor's state for its first render
    // (tools/patch_materialized_hydrate_before_first_render.py) and the late
    // mounts happen in the mount's layout pass, so nothing is left to commit.
    // Counters: tools/patch_materialized_runtime_commit_stats.py.
    EditorHarness h;
    h.open_view(/*deferred=*/true);
    for (int frame = 0; frame < 120; ++frame) h.frame();
    REQUIRE(h.bridge() != nullptr);
    auto& bridge = *h.bridge();
    const auto stats = read_js(bridge, "JSON.stringify(globalThis.__pulpCommitStats__)");
    INFO("commit stats: " << stats);
    const long mount = read_js_int(bridge, "globalThis.__pulpCommitStats__.mount_commits");
    const long commits = read_js_int(bridge, "globalThis.__pulpCommitStats__.commits");
    const long reapplies = read_js_int(bridge, "globalThis.__pulpCommitStats__.reapplies");
    const long full = read_js_int(bridge, "globalThis.__pulpCommitStats__.full_reapplies");
    REQUIRE(mount >= 1);
    // The mount itself: the root render plus its layout-effect flush.
    CHECK(mount <= 2);
    CHECK(commits - mount <= 1);
    CHECK(reapplies <= mount + 1);
    // Only the mount's own first commit re-applies the whole document.
    CHECK(full == 1);
    // The open's whole-subtree walks stay linear in the registry: the
    // Settings scroll upgrade asked "children of X" by filtering the whole
    // registry per element (866 filters x ~400 nodes), and captured-state
    // resolution match-tested every node once per atlas state (~4,000 tests).
    // tools/patch_materialized_runtime_linear_scroll_upgrade.py,
    // tools/patch_materialized_runtime_batched_state_resolution.py.
    const long registry = read_js_int(bridge, "globalThis.__pulpReactDomRegistry__.size");
    REQUIRE(registry > 100);
    INFO("scroll upgrade: " << read_js(bridge,
        "JSON.stringify(globalThis.__spectrScrollUpgradeStats__)"));
    INFO("state resolution: " << read_js(bridge,
        "JSON.stringify(globalThis.__spectrStateResolutionStats__)"));
    const long upgrades = read_js_int(bridge, "globalThis.__spectrScrollUpgradeStats__.upgrades");
    REQUIRE(upgrades >= 1);
    CHECK(read_js_int(bridge, "globalThis.__spectrScrollUpgradeStats__.visited")
          <= 3 * registry * upgrades);
    const long passes = read_js_int(bridge, "globalThis.__spectrStateResolutionStats__.passes");
    REQUIRE(passes >= 1);
    // Fewer match tests per resolution than ONE full scan of the registry.
    CHECK(read_js_int(bridge, "globalThis.__spectrStateResolutionStats__.match_tests")
          < registry * passes);
    // And the editor is hydrated, not merely quiet.
    CHECK(read_js(bridge,
        "String(globalThis.__spectrTestHooks && globalThis.__spectrTestHooks.appState"
        " ? globalThis.__spectrTestHooks.appState().nativeHydrated : 'no-hooks')") == "true");
}

TEST_CASE("an editor opens showing a non-default session without a hydrate commit",
          "[editor-open]") {
    // The first render reads the processor, so a session that is not the
    // default still mounts showing it -- not defaults that a later hydrate
    // corrects -- and still commits nothing after the mount.
    EditorHarness h;
    h.store.set_value(spectr::kParamBandCount, 48.0f);
    h.store.set_value(spectr::band_gain_param_id(0), 12.0f);
    REQUIRE(h.processor.apply_surface_params(false));
    h.open_view(/*deferred=*/true);
    for (int frame = 0; frame < 120; ++frame) h.frame();
    REQUIRE(h.bridge() != nullptr);
    auto& bridge = *h.bridge();
    INFO("commit stats: " << read_js(bridge, "JSON.stringify(globalThis.__pulpCommitStats__)"));
    CHECK(read_js_int(bridge, "globalThis.__pulpCommitStats__.commits")
          - read_js_int(bridge, "globalThis.__pulpCommitStats__.mount_commits") <= 1);
    INFO("processor n: " << read_js(bridge, "JSON.parse(globalThis.__spectrEditorDispatch(JSON.stringify({type:'processing_state_get',payload:{},id:'t'}))).n_visible"));
    CHECK(read_js_int(bridge, "globalThis.__spectrTestHooks.appState().settings.bandCount") == 48);
    CHECK(read_js_int(bridge, "globalThis.__spectrTestHooks.renderState().nVisible") == 48);
    CHECK(read_js(bridge,
        "globalThis.__spectrTestHooks.renderState().targetGains[0].toFixed(3)") == "0.500");
}

#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
TEST_CASE("Vellum factory mounts Spectr's authored editor and exposes its commands",
          "[editor-open][vellum]") {
    EditorHarness h;
    h.open_view(true);
    CHECK(h.editor->size().width == 990);
    CHECK(h.editor->size().height == 645);
    CHECK(h.editor->size_hints().design_width == 1320);
    CHECK(h.editor->size_hints().design_height == 860);
    REQUIRE(h.session() != nullptr);

    std::vector<std::string> script_errors;
    const auto log = h.session()->add_log_callback(
        [&](std::string_view level, std::string_view text) {
            if (level == "error") script_errors.emplace_back(text);
        });
    for (int frame = 0; frame < 20; ++frame) h.frame();
    REQUIRE(h.bridge() != nullptr);
    h.session()->remove_log_callback(log);
    for (const auto& error : script_errors) WARN(error);
    CHECK(script_errors.empty());

    auto& bridge = *h.bridge();
    CHECK(read_js(bridge, R"js(
        JSON.parse(__spectrEditorDispatch('{"type":"build_info_get"}')).ok
           && JSON.parse(__spectrEditorDispatch('{"type":"processing_state_get"}')).ok
           && JSON.parse(__spectrEditorDispatch('{"type":"output_levels_get"}')).ok
    )js") == "true");
    CHECK(read_js(bridge, R"js(
        JSON.parse(__spectrEditorDispatch('{"type":"__unknown_test_command__"}')).ok
    )js") == "false");

    // The authored knobs route through the Spectr command schema, so the
    // document has no declarative bindWidgetToParam() bindings.
    CHECK(bridge.params().resolve(std::to_string(spectr::kMix)).valid());
    CHECK(bridge.param_binding_count() == 0);
    const auto document = choc::json::parse(std::string_view(
        reinterpret_cast<const char*>(spectr_native::materialized_document_runtime_json),
        spectr_native::materialized_document_runtime_json_size));
    const auto expected_canvases = document["canvas_bindings"].size();
    REQUIRE(expected_canvases > 0);
    CHECK(read_js_int(bridge,
        "__pulpMaterializedCanvasBindingsReady__.filter(Boolean).length") == expected_canvases);
    CHECK(read_js_int(bridge, R"js(
        ['mix','intensity','output-trim','auto-gain'].filter(
            name => document.querySelector('[data-spectr-' + name + ']')).length
    )js") == 4);
    CHECK(read_js(bridge, R"js(
        JSON.parse(__spectrEditorDispatch('{"type":"param_edit","payload":{"id":1,"value":37}}')).ok
    )js") == "true");
    CHECK(h.store.get_value(spectr::kMix) == 37.0f);
    for (int frame = 0; frame < 20; ++frame) h.frame();
    CHECK(read_js(bridge,
        "document.querySelector('[data-spectr-mix]').getAttribute('aria-valuenow')") == "37");
}
#endif

// The header's zoom readout and the CPU/GPU mode chip are two separate
// elements that share the header's right edge; the chip is pinned to it, the
// readout is laid out from the left. The readout's painted text must not run
// under the chip. Both editors host the same authored document, so the same
// check runs against each.
TEST_CASE("the header zoom readout stays clear of the mode chip", "[editor-open][header]") {
    EditorHarness h;
    h.open_view();
    for (int frame = 0; frame < 20; ++frame) h.frame();
    const auto snapshot = spectr::editor_view::dump_layout_tree(*h.root);
    const auto tree = choc::json::parse(snapshot);
    REQUIRE(tree.isObject());

    struct Box { double x = 0, y = 0, w = 0, h = 0; };
    const auto read_box = [](const choc::value::ValueView& rect) {
        const auto num = [&](const char* key) {
            const auto& v = rect[key];
            return v.isInt() ? double(v.getInt64()) : v.getFloat64();
        };
        return Box{num("x"), num("y"), num("w"), num("h")};
    };
    const auto contains = [](const Box& outer, const Box& inner) {
        return outer.x <= inner.x && outer.y <= inner.y
            && outer.x + outer.w >= inner.x + inner.w
            && outer.y + outer.h >= inner.y + inner.h;
    };

    constexpr double kHeaderBottom = 60.0;
    std::optional<Box> readout, caption;
    const auto& nodes = tree["nodes"];
    for (std::uint32_t i = 0; i < nodes.size(); ++i) {
        const auto& boxes = nodes[i]["measured_text_boxes"];
        for (std::uint32_t b = 0; b < boxes.size(); ++b) {
            const std::string text = boxes[b]["text"].toString();
            const auto rect = read_box(boxes[b]["rect"]);
            if (rect.y > kHeaderBottom) continue;
            if (!readout && text.size() >= 4 && text.compare(text.size() - 4, 4, "ZOOM") == 0)
                readout = rect;
            if (!caption && (text == "CPU" || text == "GPU")) caption = rect;
        }
    }
    REQUIRE(readout.has_value());
    REQUIRE(caption.has_value());

    std::optional<Box> chip;
    for (std::uint32_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i]["kind"].toString() != "View") continue;
        const auto rect = read_box(nodes[i]["rect"]);
        if (rect.y >= kHeaderBottom || rect.w >= 160 || !contains(rect, *caption)) continue;
        if (!chip || rect.w * rect.h < chip->w * chip->h) chip = rect;
    }
    REQUIRE(chip.has_value());

    const auto gap = chip->x - (readout->x + readout->w);
    INFO("zoom text ends at " << readout->x + readout->w << ", chip starts at " << chip->x);
    CHECK(gap >= 2.0);

    // Control: the same comparison must see an overlap when the readout is
    // moved under the chip.
    const auto planted_gap = chip->x - (readout->x + 40.0 + readout->w);
    CHECK(planted_gap < 2.0);
}
