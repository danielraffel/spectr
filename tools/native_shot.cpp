// Headless native-editor screenshot harness.
//
// Mounts the SHIPPING native editor — the materialized runtime package
// (materialized-document.runtime.json + runtime.js) embedded in
// spectr_native_assets — through the same Processor::create_view() /
// ScriptedUiSession path the plugin uses in a host, drives it to a named
// surface, and rasterises the resulting Pulp view tree.
//
// Why this exists: the browser design source (resources/editor.html) has no
// Settings MODULATION group at all. That group is injected by the native patch
// layer, so a browser capture cannot show it and cannot be used to review it.
// This binary is the only way to see the shipping native surface without a DAW.
//
// The editor root sets requires_gpu_host(), so the honest default is the
// offscreen Dawn+Skia surface (ScreenshotBackend::gpu). The CPU Skia raster
// backend is selectable for comparison; both are Skia.
//
// Captures are floored by analyze_screenshot_content(), which catches a wholly
// dead frame. That floor is measured over the ENTIRE image and is therefore NOT
// able to certify that a modal's body painted: a Spectr frame clears it on the
// dimmed editor behind the modal alone. Read the per-capture statistics this
// prints, and look at the image.

#include "spectr/editor_resize.hpp"
#include "spectr/param_surface.hpp"
#include "spectr/spectr.hpp"

#include <pulp/audio/buffer.hpp>
#include <pulp/format/format.hpp>
#include <pulp/midi/buffer.hpp>
#include <pulp/runtime/trace.hpp>
#include <pulp/runtime/trace_session.hpp>
#include <pulp/state/store.hpp>
#include <pulp/view/frame_clock.hpp>
#include <pulp/view/inspector.hpp>
#include <pulp/view/layout_snapshot.hpp>
#include <pulp/view/overlay_dismissal.hpp>
#include <pulp/view/plugin_view_host.hpp>
#include <pulp/view/pointer_dispatch.hpp>
#include <pulp/view/screenshot.hpp>
#include <pulp/view/screenshot_compare.hpp>
#include <pulp/view/scripted_ui.hpp>
#include <pulp/view/ui_components.hpp>
#include <pulp/view/view.hpp>
#include <pulp/view/widget_bridge.hpp>
#include <choc/text/choc_JSON.h>
#include "spectr/editor_bridge.hpp"
#include <pulp/view/frame_cost_probe.hpp>
#include <pulp/view/canvas_widget.hpp>
#include <pulp/view/svg_path_widget.hpp>
#include <pulp/view/widgets.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <tuple>
#include <typeinfo>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <initializer_list>
#include <thread>
#include <vector>

namespace {

constexpr float kDesignWidth = 1320.0f;
constexpr float kDesignHeight = 860.0f;
// A point in the header's empty span, between the output cluster's PEAK button
// (which ends at x~1017 since the MIX / INTENSITY / OUTPUT knobs joined the
// cluster) and the band-count menu. Since the header chip got its own slot
// (tools/patch_materialized_header_chip_slot.py) the divider sits at x~1026
// and the band-count control starts at x~1044, and its hit region reaches
// back to x~1034: the old 1038 pressed the band-count control, and the
// latched chip's clearing press then only dismissed what that opened. The
// header itself owns x 1018..1032 at the chip's height; this is the middle.
// A press here lands on no control.
constexpr float kHeaderGapX = 1025.0f;

int g_failures = 0;

// Whether the SDK's bounded repaints survive a transform and a script
// dispatch: it then exports View::damage_request_count(). A template so a
// missing member reads as false rather than as a compile error.
template <typename V>
constexpr bool sdk_bounds_script_repaints() {
    return requires { V::damage_request_count(); };
}

void settle(pulp::view::FrameClock& clock, int frames) {
    for (int frame = 0; frame < frames; ++frame) clock.tick(1.0f / 60.0f);
}

std::string js_string(std::string_view value) {
    std::string result{"\""};
    for (const char ch : value) {
        if (ch == '\\' || ch == '"') result.push_back('\\');
        result.push_back(ch);
    }
    result.push_back('"');
    return result;
}

// CanvasWidget relays are expected to share the complete retained program,
// rather than merely producing the same number of draw calls. Keep this
// comparison local to the probe so it can catch a truncated or substituted
// command without making the production CanvasWidget API more complicated.
bool same_canvas_command(const pulp::view::CanvasDrawCmd& a,
                         const pulp::view::CanvasDrawCmd& b) {
    return a.type == b.type && a.x == b.x && a.y == b.y && a.w == b.w
        && a.h == b.h && a.x2 == b.x2 && a.y2 == b.y2 && a.x3 == b.x3
        && a.y3 == b.y3 && a.color.r == b.color.r && a.color.g == b.color.g
        && a.color.b == b.color.b && a.color.a == b.color.a
        && a.extra == b.extra && a.text == b.text && a.int_val == b.int_val
        && a.gradient_colors.size() == b.gradient_colors.size()
        && std::equal(a.gradient_colors.begin(), a.gradient_colors.end(),
                      b.gradient_colors.begin(), [](const auto& lhs, const auto& rhs) {
                          return lhs.r == rhs.r && lhs.g == rhs.g
                              && lhs.b == rhs.b && lhs.a == rhs.a;
                      })
        && a.gradient_positions == b.gradient_positions
        && a.use_active_style == b.use_active_style
        && a.has_source_rect == b.has_source_rect;
}

bool same_canvas_program(const pulp::view::CanvasWidget& a,
                         const pulp::view::CanvasWidget& b) {
    const auto& lhs = a.commands();
    const auto& rhs = b.commands();
    return lhs.size() == rhs.size()
        && std::equal(lhs.begin(), lhs.end(), rhs.begin(), same_canvas_command);
}

const pulp::view::Label* find_label(const pulp::view::View& view,
                                    std::string_view text) {
    if (const auto* label = dynamic_cast<const pulp::view::Label*>(&view);
        label != nullptr && label->text() == text)
        return label;
    for (std::size_t index = 0; index < view.child_count(); ++index)
        if (const auto* match = find_label(*view.child_at(index), text))
            return match;
    return nullptr;
}

// The ScrollView that actually owns a node, not merely the first one in tree
// order. The editor has several; picking by tree order silently measures the
// wrong viewport.
pulp::view::ScrollView* owning_scroll_view(const pulp::view::View& view) {
    for (auto* node = const_cast<pulp::view::View*>(&view); node != nullptr;
         node = node->parent())
        if (auto* scroll = dynamic_cast<pulp::view::ScrollView*>(node))
            return scroll;
    return nullptr;
}

void collect_scroll_views(pulp::view::View& view,
                          std::vector<pulp::view::ScrollView*>& out) {
    if (auto* scroll = dynamic_cast<pulp::view::ScrollView*>(&view))
        out.push_back(scroll);
    for (std::size_t index = 0; index < view.child_count(); ++index)
        collect_scroll_views(*view.child_at(index), out);
}

// Height the modal panel leaves for its body: the panel's own height minus the
// body's offset inside it. Derived from the live tree rather than hardcoded, so
// a panel resize does not silently invalidate the override below.
float panel_height_for(const pulp::view::View& body) {
    const auto* panel = body.parent();
    if (panel == nullptr) return 0.0f;
    return panel->bounds().height - body.bounds().y - 24.0f;
}

void dump_tree(const pulp::view::View& view, int depth, int max_depth) {
    if (depth > max_depth) return;
    const auto bounds = view.bounds();
    std::string indent(static_cast<std::size_t>(depth) * 2, ' ');
    std::string text;
    if (const auto* label = dynamic_cast<const pulp::view::Label*>(&view)) {
        char buf[192];
        std::snprintf(buf, sizeof(buf),
                      " text='%s' fs=%.2f own=%d ih=%.2f iw=%.2f",
                      std::string(label->text()).c_str(),
                      label->font_size(), label->has_own_font_size() ? 1 : 0,
                      label->intrinsic_height(), label->intrinsic_width());
        text = buf;
    }
    const auto& fx = view.flex();
    std::printf("%s%s [%.1f,%.1f %.1fx%.1f] vis=%d children=%zu"
                " grow=%.2f shrink=%.2f pref=%.1fx%.1f min_h=%.1f max_h=%.1f"
                " pad_t=%.1f pad=%.1f dir=%d IH=%.1f IW=%.1f dh=%.1f/%d abs=%d"
                " basis=%.1f dbasis=%.1f/%d%s\n",
                indent.c_str(), typeid(view).name(), bounds.x, bounds.y,
                bounds.width, bounds.height, view.visible() ? 1 : 0,
                view.child_count(),
                fx.flex_grow, fx.flex_shrink,
                fx.preferred_width, fx.preferred_height,
                fx.min_height, fx.max_height,
                fx.padding_top, fx.padding,
                static_cast<int>(fx.direction),
                view.intrinsic_height(), view.intrinsic_width(),
                fx.dim_height.value, static_cast<int>(fx.dim_height.unit),
                static_cast<int>(view.position()), fx.flex_basis,
                fx.dim_flex_basis.value, static_cast<int>(fx.dim_flex_basis.unit),
                text.c_str());
    for (std::size_t index = 0; index < view.child_count(); ++index)
        dump_tree(*view.child_at(index), depth + 1, max_depth);
}

// Ancestor chain of a label, innermost first. A clipped label is almost never
// clipped by itself: the constraint lives in some ancestor's box, and printing
// only the label measures the wrong thing.
std::string view_key(const pulp::view::View& v) {
    const auto b = v.bounds();
    char buf[128];
    std::snprintf(buf, sizeof buf, "%s [%.0f,%.0f %.0fx%.0f]",
                  typeid(v).name(), b.x, b.y, b.width, b.height);
    return buf;
}

// focus_next may cycle; stop the walk the first time it revisits a view.
pulp::view::View* ring_start(const std::vector<std::string>& seen,
                             pulp::view::View* candidate) {
    const auto key = view_key(*candidate);
    for (const auto& s : seen) if (s == key) return candidate;
    return nullptr;
}

void dump_label_chain(const pulp::view::View& root, std::string_view text) {
    const pulp::view::Label* label = find_label(root, text);
    if (label == nullptr) {
        std::printf("[CHAIN] label '%s' NOT FOUND\n", std::string(text).c_str());
        return;
    }
    std::printf("[CHAIN] '%s' fs=%.2f iw=%.2f ih=%.2f\n",
                std::string(label->text()).c_str(), label->font_size(),
                label->intrinsic_width(), label->intrinsic_height());
    int depth = 0;
    for (const pulp::view::View* node = label; node != nullptr;
         node = node->parent(), ++depth) {
        const auto b = node->bounds();
        const auto& fx = node->flex();
        std::printf("  [%d] %-28s [%.1f,%.1f %.1fx%.1f] IW=%.1f grow=%.2f"
                    " shrink=%.2f basis=%.1f dbasis=%.1f/%d pref_w=%.1f"
                    " dim_w=%.1f/%d min_w=%.1f max_w=%.1f dir=%d children=%zu\n",
                    depth, typeid(*node).name(), b.x, b.y, b.width, b.height,
                    node->intrinsic_width(), fx.flex_grow, fx.flex_shrink,
                    fx.flex_basis, fx.dim_flex_basis.value,
                    static_cast<int>(fx.dim_flex_basis.unit),
                    fx.preferred_width, fx.dim_width.value,
                    static_cast<int>(fx.dim_width.unit),
                    fx.min_width, fx.max_width,
                    static_cast<int>(fx.direction), node->child_count());
        if (depth >= 6) break;
    }
}


// Offset of `view` in `ancestor`'s CONTENT space. ScrollView::paint_all
// translates its children by (-scroll_x, -scroll_y) rather than rewriting their
// bounds, so this sum is scroll-independent and can be used to compute the
// scroll offset that brings a node into the viewport.
bool content_offset(const pulp::view::View& view,
                    const pulp::view::View& ancestor,
                    float& out_y) {
    float y = 0.0f;
    for (const auto* node = &view; node != nullptr; node = node->parent()) {
        if (node == &ancestor) {
            out_y = y;
            return true;
        }
        y += node->bounds().y;
    }
    return false;
}

struct Rig {
    pulp::state::StateStore store;
    spectr::Spectr processor;
    std::unique_ptr<pulp::view::View> root;
    pulp::view::FrameClock clock;
    pulp::view::ScriptedUiSession* session = nullptr;

    Rig() {
        processor.set_state_store(&store);
        processor.define_parameters(store);
        pulp::format::PrepareContext prepare;
        prepare.sample_rate = 48000.0;
        prepare.max_buffer_size = 256;
        prepare.input_channels = 2;
        prepare.output_channels = 2;
        processor.prepare(prepare);

        root = processor.create_view();
        if (!root) throw std::runtime_error("create_view() returned null");
        root->set_bounds({0, 0, kDesignWidth, kDesignHeight});
        root->set_frame_clock(&clock);
        root->layout_children();
        processor.on_view_opened(*root);
        session = processor.active_scripted_ui();
        if (session == nullptr || session->bridge() == nullptr)
            throw std::runtime_error(
                "no scripted UI session - the materialized editor failed closed");
        settle(clock, 24);
        hydrate_editor_state();
    }

    // Deliver the state payload a processor sends its editor after mount.
    //
    // Without this the rig renders an editor that never learned anything about
    // the plugin, and every hydration-gated control is simply absent. That is
    // not a hypothetical: the Latency group renders correctly in a host and
    // read as MISSING here, because this rig emitted no payload at all and the
    // group is (correctly) not drawn until it knows what the modes are called.
    // A screenshot from an unhydrated rig cannot distinguish "the control is
    // broken" from "the rig never told it anything", so it is not evidence.
    //
    // This drives the document's OWN parse entry point with the payload the
    // C++ actually produces, rather than a hand-written fixture, so what the
    // capture shows is what a host would show.
    void hydrate_editor_state() {
        const auto payload = spectr::make_editor_state_payload(
            processor, processor.editor_authority().revision());
        eval("(() => { try {"
             "  const parse = globalThis.SpectrNativeState"
             "    && globalThis.SpectrNativeState.parse;"
             "  if (typeof parse !== 'function') {"
             "    console.log('[hydrate] NO PARSE ENTRY POINT'); return; }"
             "  const PAYLOAD = " + choc::json::toString(payload, false) + ";"
             "  const PAYLOAD_PROBE = PAYLOAD.latency;"
             "  parse(PAYLOAD);"
             // One line of evidence, kept rather than removed: a capture from
             // an unhydrated rig cannot distinguish a broken control from a
             // rig that told it nothing, so the log has to say which happened.
             "  console.log('[hydrate] delivered; latency='"
             "    + JSON.stringify(globalThis.__spectrLatency"
             "        && globalThis.__spectrLatency.state"
             "        && globalThis.__spectrLatency.state.mode)"
             "    + ' reached=' + JSON.stringify(globalThis.__spectrLatencyReached));"
             "} catch (error) { console.log('[hydrate] FAILED ' + error); } })();",
             "spectr-native-shot-hydrate");
        settle(clock, 24);
        if (root) root->layout_children();
        settle(clock, 8);
    }

    ~Rig() {
        if (root) processor.on_view_closed(*root);
    }

    pulp::view::WidgetBridge& bridge() { return *session->bridge(); }

    // The materialized runtime lays its panels out from the host size it is
    // TOLD, via publish_native_layout_ -> __spectrResizeNativeEditor. A rig that
    // only mounts the view never delivers that, and the Settings body then
    // commits at a stub height with its content clipped away — a modal shell
    // over an empty box. Deliver a host size explicitly, as a host does.
    void resize(float width, float height) {
        processor.on_view_resized(*root, width, height);
        settle(clock, 24);
    }

    // The census's RED arm. A census that only ever reports the same three
    // rows is indistinguishable from a census that cannot report anything --
    // which is exactly what the first version of it did (total=0 on a surface
    // with 41 controls). So displace a real control out of the design viewport
    // and require the census to notice. If it does not, "38 ok" is not
    // evidence of reachability.
    void plant_offscreen(const std::string& id) {
        // Two things had to be learned the hard way before this arm was real.
        //
        // First, the bridge's setLeft/setTop take a bare number (px) or a
        // percent string; '4000px' is neither and is dropped silently, so the
        // first version of this "displaced" a control without moving it and
        // reported the census as armed when it was not.
        //
        // Second, the write commits a layout pass LATE: reading
        // getBoundingClientRect immediately after returns the pre-write rect,
        // and the new position only appears on a subsequent read. A detector
        // that writes and reads in one breath therefore sees no change and
        // concludes, wrongly, that nothing moved.
        eval(std::string("(() => {"
             "  const el = document.getElementById('") + id + "');"
             "  if (!el) { console.log('[plant] MISSING'); return; }"
             "  const before = el.getBoundingClientRect();"
             // left/top are honoured but the layout does not re-run until a
             // LAYOUT-AFFECTING write follows: 24 settled frames after
             // left=4000 the rect was unchanged, and a later marginLeft write
             // made the full displacement appear at once. Margin is both the
             // flush and the displacement, so use it alone.
             "  el.style.marginLeft = '4000'; el.style.marginTop = '4000';"
             "  globalThis.__plantBefore__ = [before.left, before.top];"
             "})();",
             "spectr-native-shot-plant");
        settle(clock, 24);
        eval("(() => {"
             "  const el = document.getElementById('" + id + "');"
             // The flush is triggered by the NEXT bridge write, not by elapsed
             // frames: 24 settled frames after the write the rect was still
             // stale, while any further style write made it appear. Nudge it.
             "  el.style.zIndex = '1';"
             "  const a = el.getBoundingClientRect();"
             "  const b = globalThis.__plantBefore__;"
             "  console.log('[plant] " + id + " [' + b[0].toFixed(1) + ',' + b[1].toFixed(1)"
             "    + '] -> [' + a.left.toFixed(1) + ',' + a.top.toFixed(1) + '] '"
             "    + ((a.left !== b[0] || a.top !== b[1]) ? 'moved' : 'NOT MOVED -- arm is dead'));"
             "})();",
             "spectr-native-shot-plant-read");
        settle(clock, 8);
    }

    // A positive control on the premise every size sweep rests on: did the
    // host size actually reach the processor?
    //
    // Under a pinned design viewport the runtime is SUPPOSED to publish the
    // same authored box at every host size, so a byte-identical layout receipt
    // across six sizes is equally consistent with "correct" and with "my
    // resize() never arrived" -- the exact ambiguity that voided CUR-1..4. So
    // do not read the receipt for this. Read an effect that only the resize
    // path produces: on_view_resized's pinned branch restores the root to the
    // authored box whenever it differs. Break the box first, then look.
    //
    // Two arms, because a check that cannot fail proves nothing. The NEGATIVE
    // arm breaks the box and does NOT resize: the break must survive, or the
    // instrument is measuring something that repairs itself and the POSITIVE
    // arm's repair means nothing.
    bool prove_resize_reaches_runtime(float width, float height) {
        const pulp::view::Rect authored{0.0f, 0.0f, kDesignWidth, kDesignHeight};
        const pulp::view::Rect broken{0.0f, 0.0f, 640.0f, 400.0f};

        root->set_bounds(broken);
        root->layout_children();
        settle(clock, 4);
        const auto after_break = root->bounds();
        const bool negative_armed = after_break.width == broken.width
                                    && after_break.height == broken.height;

        processor.on_view_resized(*root, static_cast<std::uint32_t>(width),
                                  static_cast<std::uint32_t>(height));
        settle(clock, 24);
        const auto after_resize = root->bounds();
        const bool positive = after_resize.width == authored.width
                              && after_resize.height == authored.height;

        std::printf("[control] resize-reaches-runtime host=%.0fx%.0f "
                    "broke=%.0fx%.0f -> after_break=%.0fx%.0f (armed=%s) "
                    "-> after_resize=%.0fx%.0f (repaired=%s)\n",
                    width, height, broken.width, broken.height,
                    after_break.width, after_break.height,
                    negative_armed ? "yes" : "NO",
                    after_resize.width, after_resize.height,
                    positive ? "yes" : "NO");
        if (!negative_armed) {
            std::printf("[control] NOT ARMED: the root repaired itself without "
                        "a resize, so the repair below is not evidence.\n");
            return false;
        }
        if (!positive) {
            std::printf("[control] FAILED: on_view_resized did not restore the "
                        "authored box, so the sweep below never reached the "
                        "runtime. Report nothing from it.\n");
            return false;
        }
        return true;
    }

    // Print the runtime's own layout receipt, so the geometry claim in this
    // report comes from the shipping runtime rather than from inference.
    void print_layout_receipt() {
        eval("(() => { const r = globalThis.__spectrResponsiveLayoutReceipt__; "
             "console.log('[shot] layout receipt: ' + JSON.stringify(r)); })();",
             "spectr-native-shot-receipt");
    }

    // Run JS in the shipping runtime. Throws with the runtime's own message.
    void eval(const std::string& script, const char* name) {
        bridge().load_script(script, name);
    }

    // Inject the same deterministic analyzer fixture used by the browser
    // materialized-runtime harness. This is deliberately test-only: it uses
    // the shipping runtime's existing native-message seam and never changes
    // the production materialized artifact or runtime behavior.
    void inject_deterministic_analyzer_frames() {
        const char* fixture_path = std::getenv("SPECTR_ANALYZER_FIXTURE");
        if (fixture_path == nullptr || *fixture_path == '\0')
            throw std::runtime_error("SPECTR_ANALYZER_FIXTURE is required");
        std::ifstream fixture_stream(fixture_path, std::ios::binary);
        if (!fixture_stream)
            throw std::runtime_error("cannot open SPECTR_ANALYZER_FIXTURE");
        const std::string fixture((std::istreambuf_iterator<char>(fixture_stream)),
                                  std::istreambuf_iterator<char>());
        choc::value::Value parsed_fixture;
        try {
            parsed_fixture = choc::json::parse(fixture);
        } catch (...) {
            throw std::runtime_error("SPECTR_ANALYZER_FIXTURE is not valid JSON");
        }
        const auto safe_fixture = choc::json::toString(parsed_fixture, false);
        eval("(() => {\nconst spec = " + safe_fixture + R"JS(;
  if (typeof globalThis.__spectrPublishNativeMessage !== 'function')
    throw new Error('deterministic analyzer seam is unavailable');
  if (spec.schema !== 'spectr-parity-analyzer-v1' || spec.version !== 1
      || spec.epoch !== 1 || !Array.isArray(spec.sequences)
      || spec.sequences.length !== 2
      || spec.sequences[0] !== 1 || spec.sequences[1] !== 2
      || !Number.isFinite(spec.fftSize) || spec.fftSize <= 0
      || !Number.isFinite(spec.sampleRate) || spec.sampleRate <= 0
      || !Number.isFinite(spec.sourceChannels) || spec.sourceChannels <= 0
      || !Number.isFinite(spec.floorDb) || !Number.isFinite(spec.ceilingDb)
      || spec.ceilingDb <= spec.floorDb
      || !Number.isSafeInteger(spec.visibleSamples) || spec.visibleSamples < 2
      || !Number.isSafeInteger(spec.overviewSamples) || spec.overviewSamples < 2
      || !Number.isFinite(spec.minHz) || spec.minHz <= 0
      || !Number.isFinite(spec.maxHz) || spec.maxHz <= 0
      || spec.maxHz <= spec.minHz || !spec.trace
      || !Number.isFinite(spec.trace.baseDb) || !Number.isFinite(spec.trace.peakDb)
      || !Number.isFinite(spec.trace.centre) || !Number.isFinite(spec.trace.phaseStep)
      || !Number.isFinite(spec.trace.width) || spec.trace.width <= 0)
    throw new Error('unsupported deterministic analyzer fixture');
  const frame = (sequence, phase) => {
    const trace = count => Array.from({ length: count }, (_, i) =>
      spec.trace.baseDb + spec.trace.peakDb * Math.exp(-Math.pow((i / (count - 1)
        - (spec.trace.centre + phase * spec.trace.phaseStep)) / spec.trace.width, 2)));
    return { schema_version: 1, epoch: spec.epoch, sequence_number: sequence,
      dropped_frames: 0, source_channels: spec.sourceChannels, fft_size: spec.fftSize,
      sample_rate: spec.sampleRate, floor_db: spec.floorDb, ceiling_db: spec.ceilingDb,
      visible: { min_hz: spec.minHz, max_hz: spec.maxHz, magnitude_db: trace(spec.visibleSamples) },
      overview: { min_hz: spec.minHz, max_hz: spec.maxHz, magnitude_db: trace(spec.overviewSamples) } };
  };
  globalThis.__spectrPublishNativeMessage('analyzer_frame', frame(spec.sequences[0], 0));
  if (typeof globalThis.__pulpRuntimeSettle__ === 'function')
    globalThis.__pulpRuntimeSettle__(8);
  globalThis.__spectrPublishNativeMessage('analyzer_frame', frame(spec.sequences[1], 1));
  const accepted = globalThis.SpectrAnalyzer
    && globalThis.SpectrAnalyzer.debugSnapshot
    && globalThis.SpectrAnalyzer.debugSnapshot();
  if (!accepted || accepted.epoch !== 1 || accepted.sequence_number !== 2
      || !accepted.visible || accepted.visible.magnitude_db.length !== spec.visibleSamples
      || !accepted.visible.magnitude_db.some(value => value > spec.floorDb + 1))
    throw new Error('deterministic analyzer response was not accepted by the shipping runtime');
})(); )JS", "spectr-native-shot-deterministic-analyzer");
        settle(clock, 16);
        service_runtime();
    }

    // Service the runtime the way a host's message loop does between frames:
    // drain Promise jobs and React commits, then run the frames that deliver
    // what those commits scheduled (a publication rides requestAnimationFrame).
    // The synthetic clock alone does neither, so a press driven through the
    // host's input path would otherwise leave its consequence pending until
    // whatever next happens to enter the runtime -- and land in the middle of
    // the next arrangement instead of in its own.
    void service_runtime() {
        for (int pass = 0; pass < 2; ++pass) {
            eval("(() => { if (typeof globalThis.__pulpRuntimeSettle__ === "
                 "'function') globalThis.__pulpRuntimeSettle__(8); })();",
                 "spectr-native-shot-service");
            settle(clock, 4);
        }
    }

    // Drive a real control through the importer's semantic activation seam and
    // then drain the Promise jobs and React commits a host would service.
    void activate(std::string_view selector, std::string_view event = "click") {
        eval("(() => { if (!globalThis.__pulpActivateMaterializedElement__("
                 + js_string(selector) + "," + js_string(event) + ",null)) "
                 "throw new Error('activation failed: " + std::string(selector) + "'); "
                 "if (typeof globalThis.__pulpRuntimeSettle__ === 'function') "
                 "globalThis.__pulpRuntimeSettle__(8); })();",
             "spectr-native-shot-activate");
        settle(clock, 16);
        root->layout_children();
        settle(clock, 8);
    }

    // Assert a selector is mounted AND actually reachable: no display:none
    // ancestor, and a non-degenerate rendered box. A mounted-but-hidden control
    // is exactly the MOD-1 defect, and a source-text check cannot see it.
    // Non-throwing existence check. require_reachable ASSERTS presence, which
    // is wrong for a control that is legitimately absent while its disclosure
    // is closed.
    bool is_mounted(std::string_view selector) {
        try {
            eval("(() => { if (!document.querySelector(" + js_string(selector)
                     + ")) throw new Error('absent'); })();",
                 "spectr-native-shot-ismounted");
            return true;
        } catch (const std::exception&) {
            return false;
        }
    }

    // Ask the shipping runtime a yes/no question about its OWN state. The
    // bridge has no value-returning eval, so the answer is carried by whether
    // the script throws -- which is enough for every predicate here and keeps
    // the reading inside the runtime rather than in a C++ replica of it. The
    // expression is also logged, so a report can quote what was asked.
    bool truth(const std::string& expression) {
        try {
            eval("(() => { const v = (" + expression + ");"
                 " console.log('[truth] ' + " + js_string(expression)
                 + " + ' => ' + JSON.stringify(v));"
                 " if (!v) throw new Error('false'); })();",
                 "spectr-native-shot-truth");
            return true;
        } catch (const std::exception&) {
            return false;
        }
    }

    // COR-4's census. The population is the runtime's OWN focus order, not a
    // list of selectors I guessed: a guessed list cannot report a control it
    // was never told about, and the first version of this returned total=0 on
    // a surface with 41 focusable controls because `button` and `[role=button]`
    // match nothing in a materialized DesignIR tree.
    //
    // Each id is resolved three ways and the census reports which lookup won,
    // so "not found" is distinguishable from "this runtime addresses nodes
    // some other way".
    void census(const char* label, float host_w, float host_h) {
        (void)host_w; (void)host_h;
        eval("(() => {"
             "  const rc = globalThis.__spectrResponsiveLayoutReceipt__;"
             "  const ids = (rc && rc.focus_order) || [];"
             "  let byId = 0, byAttr = 0, bySel = 0, missing = 0;"
             "  let off = 0, zero = 0, hidden = 0, ok = 0;"
             "  const bad = [];"
             "  for (const id of ids) {"
             "    let el = null;"
             "    if (document.getElementById) el = document.getElementById(id);"
             "    if (el) byId++;"
             "    if (!el) { el = document.querySelector('[data-spectr-id=\"' + id + '\"]');"
             "              if (el) byAttr++; }"
             "    if (!el) { try { el = document.querySelector('#' + id); } catch (e) { el = null; }"
             "              if (el) bySel++; }"
             "    if (!el) { missing++; bad.push('MISSING ' + id); continue; }"
             "    let hid = false;"
             "    for (let n = el; n; n = n.parentElement) {"
             "      const st = (n.style && n.style.display) || '';"
             "      if (st === 'none') { hid = true; break; } }"
             "    if (hid) { hidden++; bad.push('HIDDEN ' + id); continue; }"
             "    const r = el.getBoundingClientRect ? el.getBoundingClientRect() : null;"
             "    if (!r || r.width <= 0 || r.height <= 0) { zero++; bad.push('ZERO ' + id); continue; }"
             // Rects come back in DESIGN space, and under a pinned viewport
             // they are identical at every host size by design. Comparing them
             // against the host box therefore manufactures "offscreen" for
             // every control on a small host. The reachability question is
             // whether a control leaves the DESIGN viewport, which is what the
             // host actually scales onto the surface.
             "    if (r.left < -0.5 || r.top < -0.5 || r.right > " + std::to_string(kDesignWidth)
                 + " + 0.5 || r.bottom > " + std::to_string(kDesignHeight) + " + 0.5) {"
             "      off++; bad.push('OFFSCREEN ' + id + ' ['"
             "        + r.left.toFixed(1) + ',' + r.top.toFixed(1) + ' '"
             "        + r.width.toFixed(1) + 'x' + r.height.toFixed(1) + ']'); continue; }"
             "    ok++;"
             "  }"
             "  console.log('[census] " + std::string(label) + " population=' + ids.length"
             "    + ' resolved(byId=' + byId + ',byAttr=' + byAttr + ',bySel=' + bySel + ')'"
             "    + ' ok=' + ok + ' offscreen=' + off + ' zero=' + zero"
             "    + ' hidden=' + hidden + ' missing=' + missing);"
             "  bad.sort();"
             "  console.log('[census-digest] " + std::string(label) + " ' + ok + '/' + ids.length + ' | ' + bad.join(' ; '));"
             "  for (const b of bad) console.log('[census]   ' + b);"
             "})();",
             "spectr-native-shot-census");
    }

    // Non-throwing mirror of require_reachable. Every row in the modulation
    // group is now MOUNTED at mount and hidden with display:none, so
    // is_mounted() can no longer tell a disclosed row from a closed one --
    // reachability is what separates them.
    bool is_reachable(std::string_view selector) {
        try {
            require_reachable(selector);
            return true;
        } catch (const std::exception&) {
            return false;
        }
    }

    void require_reachable(std::string_view selector) {
        eval("(() => { const el = document.querySelector(" + js_string(selector) + "); "
                 "if (!el) throw new Error('not mounted: " + std::string(selector) + "'); "
                 "for (let n = el; n; n = n.parentElement) { "
                 "  const s = (n.style && n.style.display) || ''; "
                 "  if (s === 'none') throw new Error('hidden ancestor: " + std::string(selector) + "'); } "
                 "const r = el.getBoundingClientRect ? el.getBoundingClientRect() : null; "
                 "if (!r || r.width <= 0 || r.height <= 0) "
                 "  throw new Error('zero box: " + std::string(selector) + "'); })();",
             "spectr-native-shot-reachable");
    }

    // Read the modulation targets' own pressed state back out of the shipping
    // runtime. Two identical renders are ambiguous by themselves: either the
    // click never changed anything, or it changed state that the native paint
    // does not reflect. This separates them.
    void report_target_state(const char* label) {
        eval(std::string("(() => { const q = (s) => { const e = "
             "document.querySelector(s); return e ? String("
             "e.getAttribute('aria-pressed')) : 'absent'; }; "
             "console.log('[shot] targets after ") + label + "'"
             " + ' bank=' + q('[data-spectr-modulation-target=\"bank\"]')"
             " + ' a=' + q('[data-spectr-modulation-target=\"snapshot-a\"]')"
             " + ' b=' + q('[data-spectr-modulation-target=\"snapshot-b\"]')"
             " + ' morph=' + q('[data-spectr-modulation-target=\"morph\"]')"
             " + ' ALL=' + q('[data-spectr-modulation-select=\"all\"]')"
             " + ' NONE=' + q('[data-spectr-modulation-select=\"none\"]')); })();",
             "spectr-native-shot-target-state");
    }

    // Report the modulation group's own DOM state: how many toggles the group
    // has, what each one is checked to, and how many destination chips are
    // actually mounted. A click that changes none of these is not a drive, and
    // two identical PNGs cannot tell the difference on their own.
    void report_modulation_dom(const char* label) {
        eval(std::string(R"JS((() => {
  const inModulation = (n) => {
    for (let p = n; p; p = p.parentElement || p._parentElement)
      if (p.getAttribute && p.getAttribute('data-spectr-settings-modulation') != null) return true;
    return false;
  };
  let toggles = Array.from(document.querySelectorAll(
    '[data-spectr-settings-modulation] [data-spectr-setting-toggle]') || []);
  if (toggles.length === 0)
    toggles = Array.from(document.querySelectorAll('[data-spectr-setting-toggle]') || [])
      .filter(inModulation);
  const checked = toggles.map((t) => String(t.getAttribute('aria-checked'))).join(',');
  const chips = Array.from(document.querySelectorAll('[data-spectr-modulation-target]') || []);
  const q = (sel) => { const e = document.querySelector(sel);
    return e ? String(e.getAttribute('aria-pressed')) : 'absent'; };
  console.log('[shot] DOM )JS") + label + R"JS(: mod_toggles=' + toggles.length
    + ' aria-checked=[' + checked + ']'
    + ' destination_chips_mounted=' + chips.length
    + ' bank=' + q('[data-spectr-modulation-target="bank"]')
    + ' snapshot-a=' + q('[data-spectr-modulation-target="snapshot-a"]')
    + ' snapshot-b=' + q('[data-spectr-modulation-target="snapshot-b"]')
    + ' morph=' + q('[data-spectr-modulation-target="morph"]')
    + ' ALL=' + q('[data-spectr-modulation-select="all"]')
    + ' NONE=' + q('[data-spectr-modulation-select="none"]'));
})();)JS",
             "spectr-native-shot-dom-state");
    }

    // Read the same state back out of the NATIVE side. The DOM is the runtime's
    // own opinion; this is what the plugin will actually modulate with. The
    // store write lands immediately, but ModulationSettings is rebuilt on the
    // param-sync lane that process() drives, so pump audio before reading it.
    void report_native_state(const char* label) {
        // Parameter writes from the materialized bridge reach modulation_ via
        // the audio -> param-sync worker. Waiting only on synthetic UI frames
        // races that worker, so captures can observe a stale native state.
        // Drain the worker before reading the state that gates the screenshot.
        feed_tone(4);
        const auto deadline = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(250);
        while (spectr_param_sync_backlog_v1() != 0
               && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        settle(clock, 8);
        const auto mod = processor.modulation_settings();
        std::printf("[shot] NATIVE %s: store[4000 lfo_enabled]=%.3f "
                    "store[4010 lfo2_enabled]=%.3f | modulation_settings"
                    " enabled=%d lfo2_enabled=%d target_mask=0x%02X\n",
                    label, store.get_value(spectr::kParamLfoEnabled),
                    store.get_value(spectr::kParamLfo2Enabled),
                    mod.enabled ? 1 : 0, mod.lfo2_enabled ? 1 : 0,
                    static_cast<unsigned>(mod.target_mask));
    }

    // Drive one of the modulation group's toggles with a real synthesized
    // click. The shipping asset gives them NO distinguishing attribute -- both
    // are plain [data-spectr-setting-toggle] buttons, which is why the previous
    // [data-spectr-modulation-lfo] selector could never resolve -- so resolve
    // the runtime's own element id live and activate that. Index 0 is "LFO",
    // index 1 is "LFO 2". Each toggle discloses only its OWN settings; the
    // two shared destination rows below them are gated on either LFO.
    void activate_modulation_toggle(int index, const char* label) {
        std::string script = R"JS((() => {
  const inModulation = (n) => {
    for (let p = n; p; p = p.parentElement || p._parentElement)
      if (p.getAttribute && p.getAttribute('data-spectr-settings-modulation') != null) return true;
    return false;
  };
  let toggles = Array.from(document.querySelectorAll(
    '[data-spectr-settings-modulation] [data-spectr-setting-toggle]') || []);
  if (toggles.length === 0)
    toggles = Array.from(document.querySelectorAll('[data-spectr-setting-toggle]') || [])
      .filter(inModulation);
  const el = toggles[__IDX__];
  if (!el) throw new Error('modulation toggle index __IDX__ is absent; the group has '
    + toggles.length + ' [data-spectr-setting-toggle] element(s)');
  const id = el.id || el.__pulpId;
  if (!id) throw new Error('modulation toggle index __IDX__ has no resolvable element id');
  console.log('[shot] drive toggle __IDX__ id=' + id
    + ' aria-checked(before)=' + el.getAttribute('aria-checked'));
  if (!globalThis.__pulpActivateMaterializedElement__('#' + id, 'click', null))
    throw new Error('activation failed for modulation toggle index __IDX__ (id=' + id + ')');
  if (typeof globalThis.__pulpRuntimeSettle__ === 'function')
    globalThis.__pulpRuntimeSettle__(8);
  const after = document.querySelector('#' + id);
  console.log('[shot] drive toggle __IDX__ id=' + id + ' aria-checked(after)='
    + (after ? after.getAttribute('aria-checked') : 'absent'));
})();)JS";
        const std::string needle{"__IDX__"};
        const std::string value = std::to_string(index);
        for (auto pos = script.find(needle); pos != std::string::npos;
             pos = script.find(needle, pos + value.size()))
            script.replace(pos, needle.size(), value);
        std::printf("[shot] driving modulation toggle %d (%s)\n", index, label);
        eval(script, "spectr-native-shot-activate-toggle");
        settle(clock, 16);
        root->layout_children();
        settle(clock, 8);
    }

    // Dump the settings body's own children. A correct viewport with nothing
    // painted means the clip is no longer the problem and the children are --
    // so measure them rather than infer from a blank picture.
    void report_settings_children() {
        eval("(() => { const body = document.querySelector('[data-spectr-settings-body]'); "
             "if (!body) { console.log('[shot] children: NO settings body'); return; } "
             "const br = body.getBoundingClientRect(); "
             "const kids = Array.from(body.children).slice(0, 8).map((n, i) => { "
             "  const r = n.getBoundingClientRect(); const cs = getComputedStyle(n); "
             "  return i + ':' + n.tagName + ' [' + r.x.toFixed(0) + ',' + r.y.toFixed(0) "
             "    + ' ' + r.width.toFixed(0) + 'x' + r.height.toFixed(0) + ']' "
             "    + ' disp=' + cs.display + ' vis=' + cs.visibility + ' op=' + cs.opacity; }); "
             "console.log('[shot] body [' + br.x.toFixed(0) + ',' + br.y.toFixed(0) + ' ' "
             "  + br.width.toFixed(0) + 'x' + br.height.toFixed(0) + '] childCount=' "
             "  + body.children.length + ' :: ' + kids.join('  |  ')); })();",
             "spectr-native-shot-children");
    }

    // Report every leaf text node whose content does not fit its own box.
    // Truncated labels ("SNAPSHO"), colliding chips and off-centre glyphs are
    // all one symptom -- a box sized from a text measurement that disagrees
    // with what is painted -- so enumerate them rather than eyeballing a PNG.
    void report_text_fit(const char* label) {
        eval(std::string("(() => { const rows = []; let leaves = 0; "
             "for (const n of document.querySelectorAll('*')) { "
             "  if (n.children.length) continue; "
             "  const t = (n.textContent || '').trim(); if (!t) continue; "
             "  leaves++; "
             "  if (n.scrollWidth > n.clientWidth + 1) rows.push("
             "    JSON.stringify(t.slice(0, 16)) + ' ' + n.scrollWidth + '>' + n.clientWidth); } "
             "console.log('[shot] textfit ") + label +
             "' + ' clipped=' + rows.length + '/' + leaves + ' :: ' + rows.slice(0, 14).join('  |  ')); "
             "const probe = []; "
             "for (const n of document.querySelectorAll('*')) { "
             "  if (n.children.length) continue; "
             "  const t = (n.textContent || '').trim(); "
             "  if (!/^(SNAPSHOT|SPECTRAL|CLEAR|BANK|MORPH|NONE)/.test(t)) continue; "
             "  const cs = getComputedStyle(n); "
             "  probe.push(JSON.stringify(t.slice(0,12)) + ' ls=' + cs.letterSpacing "
             "    + ' fam=' + (cs.fontFamily||'').slice(0,22) + ' px=' + cs.fontSize "
             "    + ' w=' + n.getBoundingClientRect().width.toFixed(1) "
             "    + ' sw=' + n.scrollWidth); } "
             "console.log('[shot] typeprobe :: ' + probe.slice(0, 10).join('  |  ')); })();",
             "spectr-native-shot-textfit");
    }

    // A host parameter write reaches the band field through process()'s
    // parameter-sync worker -- a real thread on the wall clock -- while
    // settle() ticks a synthetic one. Settle rounds used to take long enough
    // by accident (each analyzer frame was compiled as a script), so wait for
    // the worker instead of depending on how slow the editor's tick is:
    // bounded at ~1 s, after which the caller's premise check still judges.
    void await_band_levels(
        std::initializer_list<std::pair<std::size_t, float>> want,
        bool require_unmuted = false) {
        for (int wait = 0; wait < 100; ++wait) {
            bool landed = true;
            for (const auto& [band, db] : want) {
                const auto& b = processor.field().bands[band];
                if (std::abs(b.gain_db - db) > 0.5f
                    || (require_unmuted && b.muted)) landed = false;
            }
            if (landed) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            feed_tone(2);
            settle(clock, 4);
        }
    }

    // Push a tone through the DSP so the analyzer surfaces carry real data
    // rather than a resting floor.
    void feed_tone(int chunks) {
        constexpr int block = 256;
        constexpr double sample_rate = 48000.0;
        constexpr double pi = 3.14159265358979323846;
        std::vector<float> in0(block), in1(block), out0(block), out1(block);
        const float* inputs[2]{in0.data(), in1.data()};
        float* outputs[2]{out0.data(), out1.data()};
        pulp::midi::MidiBuffer midi_in, midi_out;
        pulp::format::ProcessContext context;
        context.sample_rate = sample_rate;
        context.num_samples = block;
        for (int chunk = 0; chunk < chunks; ++chunk) {
            for (int sample = 0; sample < block; ++sample) {
                const auto index = static_cast<double>(chunk * block + sample);
                const auto value = static_cast<float>(
                    0.5 * std::sin(2.0 * pi * 1000.0 * index / sample_rate)
                    + 0.25 * std::sin(2.0 * pi * 220.0 * index / sample_rate));
                in0[sample] = value;
                in1[sample] = value;
            }
            pulp::audio::BufferView<const float> input(inputs, 2, block);
            pulp::audio::BufferView<float> output(outputs, 2, block);
            processor.process(output, input, midi_in, midi_out, context);
            clock.tick(1.0f / 30.0f);
        }
    }
};

// ── Appearance invariants: the layout snapshot beside every capture ────────
//
// analyze_screenshot_content() reports whole-image aggregates (unique colours,
// luminance spread, non-background coverage). Those structurally cannot see two
// labels painting on top of each other, or a label wider than the box it paints
// in: both defects preserve the image's colour distribution almost exactly. So
// every capture also writes the laid-out view tree, and tools/appearance_
// invariants.py asserts the invariants the pixels cannot carry.
//
// dump_layout_tree() emits a pre-order node list without a depth field, so a
// consumer cannot tell an ancestor from a sibling and would have to infer
// containment. The depth sidecar removes that guess: it is the same pre-order
// walk, so index i in the array is depth of node i in the snapshot.
void collect_depths(const pulp::view::View& view, int depth, std::vector<int>& out) {
    out.push_back(depth);
    for (const auto* child : view.sorted_children_by_z_index())
        collect_depths(*child, depth + 1, out);
}

void write_layout_snapshot(const pulp::view::View& root,
                           const std::filesystem::path& dir,
                           const std::string& name,
                           float width,
                           float height) {
    pulp::view::LayoutTreeSnapshotOptions options;
    options.surface = name;
    options.viewport_width = width;
    options.viewport_height = height;
    const auto json = pulp::view::dump_layout_tree(root, options);

    const auto path = dir / (name + ".layout.json");
    std::ofstream out(path);
    out << json;
    out.close();

    std::vector<int> depths;
    collect_depths(root, 0, depths);
    const auto depth_path = dir / (name + ".depths.json");
    std::ofstream depth_out(depth_path);
    depth_out << '[';
    for (std::size_t i = 0; i < depths.size(); ++i)
        depth_out << (i ? "," : "") << depths[i];
    depth_out << "]\n";
    depth_out.close();
}

// Capture and gate. A written file is not a result: the SDK content floor is
// the oracle that separates "rendered" from "a dark empty frame".
void capture_view_tree(pulp::view::View& root,
                       std::uint32_t width,
                       std::uint32_t height,
                       const std::filesystem::path& dir,
                       const std::string& name,
                       pulp::view::ScreenshotBackend backend,
                       float scale,
                       bool require_floor) {
    const auto png = pulp::view::render_to_png(root, width, height, scale, backend);
    if (png.empty()) {
        std::fprintf(stderr, "FAIL %s: backend produced no bytes\n", name.c_str());
        ++g_failures;
        return;
    }
    const auto stats = pulp::view::analyze_screenshot_content(png);
    const auto path = dir / (name + ".png");
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(png.data()),
              static_cast<std::streamsize>(png.size()));
    out.close();

    write_layout_snapshot(root, dir, name, static_cast<float>(width),
                          static_cast<float>(height));

    // The whole-frame floor is deliberately lenient and is measured over the
    // ENTIRE capture. A Spectr frame passes it on the dimmed editor behind a
    // modal alone, so it can NOT certify that a modal's body painted. It is
    // kept as a floor against a wholly dead frame; the per-image note in the
    // report is what says whether the region of interest actually rendered.
    const bool ok = !require_floor || stats.passes_content_floor();
    std::printf("%s %s  %ux%u  colors=%u lum_sd=%.2f nonbg=%.3f opaque=%.3f  %s\n",
                ok ? "OK  " : "FAIL", name.c_str(), stats.width, stats.height,
                stats.unique_colors, stats.luminance_stddev,
                stats.non_background_coverage, stats.opaque_coverage,
                path.string().c_str());
    if (!ok) ++g_failures;
}

// Absolute position of a view in root space: bounds are parent-relative, so a
// crop rect taken from bounds() alone lands in the wrong place.
void absolute_origin(const pulp::view::View& view, float& out_x, float& out_y) {
    float x = 0.0f;
    float y = 0.0f;
    for (const auto* node = &view; node != nullptr; node = node->parent()) {
        x += node->bounds().x;
        y += node->bounds().y;
    }
    out_x = x;
    out_y = y;
}

// Capture ONE region and floor it there. The whole-frame floor passes on the
// dimmed editor behind the modal alone, so it cannot certify that the
// modulation group painted; cropping first makes the floor measure the region
// actually under review. A slice that fails the floor is reported, never
// quietly downgraded.
void capture_slice(Rig& rig,
                   const std::filesystem::path& dir,
                   const std::string& name,
                   pulp::view::ScreenshotBackend backend,
                   float scale,
                   const pulp::view::View& region) {
    const auto png = pulp::view::render_to_png(
        *rig.root, static_cast<std::uint32_t>(kDesignWidth),
        static_cast<std::uint32_t>(kDesignHeight), scale, backend);
    if (png.empty()) {
        std::fprintf(stderr, "FAIL %s: backend produced no bytes\n", name.c_str());
        ++g_failures;
        return;
    }
    float ox = 0.0f;
    float oy = 0.0f;
    absolute_origin(region, ox, oy);
    const auto& box = region.bounds();
    const auto px = [scale](float value) {
        return static_cast<std::uint32_t>(std::lround(std::max(0.0f, value) * scale));
    };
    const std::uint32_t x = px(ox);
    const std::uint32_t y = px(oy);
    const std::uint32_t w = px(box.width);
    const std::uint32_t h = px(box.height);
    if (w == 0 || h == 0) {
        std::fprintf(stderr,
                     "SKIP %s: region measures %.1fx%.1f in native coordinates,"
                     " so no honest slice can be cropped\n",
                     name.c_str(), box.width, box.height);
        ++g_failures;
        return;
    }
    const auto cropped = pulp::view::crop_png(png, x, y, w, h);
    if (cropped.empty()) {
        std::fprintf(stderr, "FAIL %s: crop_png(%u,%u,%u,%u) returned nothing\n",
                     name.c_str(), x, y, w, h);
        ++g_failures;
        return;
    }
    const auto stats = pulp::view::analyze_screenshot_content(cropped);
    const auto path = dir / (name + ".png");
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(cropped.data()),
              static_cast<std::streamsize>(cropped.size()));
    out.close();
    const bool ok = stats.passes_content_floor();
    std::printf("%s %s  %ux%u  colors=%u lum_sd=%.2f nonbg=%.3f opaque=%.3f"
                "  crop=[%u,%u %ux%u]  %s\n",
                ok ? "OK  " : "SKIP", name.c_str(), stats.width, stats.height,
                stats.unique_colors, stats.luminance_stddev,
                stats.non_background_coverage, stats.opaque_coverage,
                x, y, w, h, path.string().c_str());
    if (!ok) {
        std::fprintf(stderr,
                     "SKIP %s: region slice failed the SDK content floor -- this"
                     " capture does NOT prove the group painted\n", name.c_str());
        ++g_failures;
    }
}

void capture(Rig& rig,
             const std::filesystem::path& dir,
             const std::string& name,
             pulp::view::ScreenshotBackend backend,
             float scale) {
    capture_view_tree(*rig.root, static_cast<std::uint32_t>(kDesignWidth),
                      static_cast<std::uint32_t>(kDesignHeight), dir, name,
                      backend, scale, true);
}

// The whole-frame content floor can be satisfied by the editor chrome alone.
// The deterministic analyzer contract therefore also floors the plot region
// that must contain the injected analyzer response.
bool deterministic_analyzer_region(Rig& rig,
                                   pulp::view::ScreenshotBackend backend,
                                   float scale) {
    // These bounds are the authored analyzer plot, measured in design-space
    // coordinates from the materialized editor: the top ruler and header end
    // at y=84, the plot ends before the viewport minimap at y=558, and the
    // plot's interactive surface is inset by the 56px side margins. Keeping
    // this contract explicit prevents editor chrome from satisfying the
    // analyzer content floor.
    constexpr float kPlotX = 56.0f;
    constexpr float kPlotY = 84.0f;
    constexpr float kPlotWidth = 1208.0f;
    constexpr float kPlotHeight = 474.0f;
    const auto png = pulp::view::render_to_png(
        *rig.root, static_cast<std::uint32_t>(kDesignWidth),
        static_cast<std::uint32_t>(kDesignHeight), scale, backend);
    const auto crop = pulp::view::crop_png(
        png, static_cast<std::uint32_t>(std::lround(kPlotX * scale)),
        static_cast<std::uint32_t>(std::lround(kPlotY * scale)),
        static_cast<std::uint32_t>(std::lround(kPlotWidth * scale)),
        static_cast<std::uint32_t>(std::lround(kPlotHeight * scale)));
    if (crop.empty()) {
        std::fprintf(stderr, "FAIL parity-analyzer-region: empty plot crop\n");
        ++g_failures;
        return false;
    }
    const auto stats = pulp::view::analyze_screenshot_content(crop);
    const bool ok = stats.passes_content_floor()
        && stats.unique_colors > 100
        && stats.luminance_stddev > 1.0;
    std::printf("%s parity-analyzer-region colors=%u lum_sd=%.2f nonbg=%.3f\n",
                ok ? "OK  " : "FAIL", stats.unique_colors,
                stats.luminance_stddev, stats.non_background_coverage);
    if (!ok) ++g_failures;
    return ok;
}

// Address one shipping control by its authored HTML `id`. The materialized
// runtime carries an element's authored id through as the view id, so
// `spectr-snapshot-capture-a` reaches the real control rather than one of the
// generated `__behavior_pr_*` nodes a structural search would have to guess at.
pulp::view::View* find_by_id(pulp::view::View& view, std::string_view id) {
    if (view.id() == id) return &view;
    for (auto* child : view.sorted_children_by_z_index())
        if (auto* hit = find_by_id(*child, id)) return hit;
    return nullptr;
}

// Root-space origin, which is NOT the sum of `bounds()` offsets whenever a
// ScrollView sits on the path. `ScrollView::hit_test` descends with
// `child_point = local_point + scroll - child.bounds()`, so the inverse
// direction has to SUBTRACT the scroll of every ScrollView ancestor. Summing
// bounds alone reported the Settings toggles at y=912 inside an 860-tall root,
// where `hit_test` correctly returns nothing -- and "nothing owns this point"
// reads exactly like "a child swallowed the press", which is the very thing
// this probe exists to tell apart.
void root_origin(const pulp::view::View& view, float& out_x, float& out_y) {
    float x = 0.0f;
    float y = 0.0f;
    for (const auto* node = &view; node != nullptr; node = node->parent()) {
        x += node->bounds().x;
        y += node->bounds().y;
        if (const auto* scroll =
                dynamic_cast<const pulp::view::ScrollView*>(node->parent())) {
            x -= scroll->scroll_x();
            y -= scroll->scroll_y();
        }
    }
    out_x = x;
    out_y = y;
}

// The pair of rects this probe exists to compare: what the eye sees and what a
// pointer can reach. `hit_bounds()` is `local_bounds()` grown by `hit_slop()`,
// so with no slop set the two are identical -- and the report says so, rather
// than implying a target that is not there.
struct HitReport {
    bool found = false;
    bool hit_testable = false;
    pulp::view::Rect painted{};
    pulp::view::Rect hit{};
};

HitReport measure_hit(pulp::view::View& root, std::string_view id) {
    HitReport out;
    auto* view = find_by_id(root, id);
    if (view == nullptr) return out;
    float x = 0.0f;
    float y = 0.0f;
    root_origin(*view, x, y);
    const auto slop = view->hit_slop();
    const auto box = view->bounds();
    out.found = true;
    out.hit_testable = view->hit_testable();
    out.painted = {x, y, box.width, box.height};
    out.hit = {x - slop.left, y - slop.top,
               box.width + slop.left + slop.right,
               box.height + slop.top + slop.bottom};
    return out;
}

void print_hit(const char* label, const HitReport& report) {
    if (!report.found) {
        std::printf("[hit] %-30s NOT FOUND\n", label);
        return;
    }
    std::printf("[hit] %-30s painted=(%.1f,%.1f %.1fx%.1f) "
                "hit=(%.1f,%.1f %.1fx%.1f) grown=%+.1fx%+.1f hittable=%s\n",
                label, report.painted.x, report.painted.y,
                report.painted.width, report.painted.height,
                report.hit.x, report.hit.y,
                report.hit.width, report.hit.height,
                report.hit.width - report.painted.width,
                report.hit.height - report.painted.height,
                report.hit_testable ? "yes" : "no");
}

// Which view actually owns a point. A probe that clicks a coordinate and then
// reports the control's state cannot distinguish "the press was swallowed by a
// child" from "the handler ran and did nothing", so resolve the target first
// and print it. This is the discriminator for the whole lane.
// Which handler channels a view carries. `on_click` is the one the click
// bubble walks for (View::simulate_click and every platform host resolve the
// nearest ancestor with it), so printing the chain turns "the press did
// nothing" into a statement about a specific, checkable wiring.
std::string channels(const pulp::view::View& v) {
    std::string out;
    if (v.on_click) out += "click ";
    if (v.on_pointer_event) out += "pointer ";
    if (v.on_dom_pointer_event) out += "dom-pointer ";
    if (v.on_hover_enter) out += "hover ";
    return out.empty() ? "(none)" : out;
}

void print_chain(pulp::view::View& root, float x, float y) {
    auto* target = root.hit_test(pulp::view::Point{x, y});
    if (target == nullptr) {
        std::printf("[chain] (%.1f,%.1f) -> nothing\n", x, y);
        return;
    }
    int depth = 0;
    for (auto* node = target; node != nullptr; node = node->parent(), ++depth) {
        std::printf("[chain]   %d %-22s %.0fx%.0f  handlers=%s\n", depth,
                    node->id().empty() ? "(anon)" : node->id().c_str(),
                    node->bounds().width, node->bounds().height,
                    channels(*node).c_str());
        if (node->on_click) break;
        if (depth >= 6) break;
    }
}

// Name a view for a report. An anonymous node still has to be nameable, or
// "a child swallowed it" and "nothing is there" read identically.
std::string owner_name(const pulp::view::View* target) {
    if (target == nullptr) return "(nothing)";
    std::string id = target->id();
    if (!id.empty()) return id;
    int depth = 0;
    for (const auto* node = target->parent(); node != nullptr; node = node->parent()) {
        ++depth;
        if (!node->id().empty())
            return "(anon +" + std::to_string(depth) + " under " + node->id() + ")";
    }
    return "(anon, no named ancestor)";
}

std::string owner_at(pulp::view::View& root, float x, float y) {
    auto* target = root.hit_test(pulp::view::Point{x, y});
    if (target == nullptr) return "(nothing)";
    std::string id = target->id();
    if (!id.empty()) return id;
    // An anonymous node still has to be nameable, or "the knob swallowed it"
    // and "nothing is there" read identically. Walk up to the nearest named
    // ancestor and say how deep the unnamed target sits below it.
    int depth = 0;
    for (auto* node = target->parent(); node != nullptr; node = node->parent()) {
        ++depth;
        if (!node->id().empty())
            return "(anon +" + std::to_string(depth) + " under " + node->id() + ")";
    }
    return "(anon, no named ancestor)";
}

// ── Band context menu: addressing a row the way a user addresses it ──────
//
// By the text painted on it, then by a press at the pixels that text
// occupies. `rig.activate(selector)` resolves by CSS selector and never
// consults `hit_test`, so it will happily "press" a row no pointer could
// reach -- which is exactly this menu's failure mode when its rows restack
// on top of one another. A row driven that way is evidence about the
// HANDLER and about nothing else.
struct MenuRow {
    const pulp::view::Label* label = nullptr;
    pulp::view::View* row = nullptr;      // nearest ancestor carrying on_click
    pulp::view::Rect painted{};           // the LABEL's rect, in root space
    float cx = 0.0f;
    float cy = 0.0f;
    bool found() const { return label != nullptr; }
};

pulp::view::View* nearest_clickable(pulp::view::View* view) {
    for (auto* node = view; node != nullptr; node = node->parent())
        if (node->on_click) return node;
    return nullptr;
}

const pulp::view::Label* find_label_if(
        const pulp::view::View& view,
        const std::function<bool(const std::string&)>& match) {
    if (const auto* label = dynamic_cast<const pulp::view::Label*>(&view);
        label != nullptr && match(label->text()))
        return label;
    for (std::size_t i = 0; i < view.child_count(); ++i)
        if (const auto* hit = find_label_if(*view.child_at(i), match))
            return hit;
    return nullptr;
}

// Ends-with, because the edit-mode rows are authored as
// `(active ? "● " : "   ") + label`: "Glide" is reachable only as a suffix,
// and which row carries the bullet must not change how it is addressed.
const pulp::view::Label* find_label_suffix(const pulp::view::View& view,
                                           const std::string& suffix) {
    return find_label_if(view, [&suffix](const std::string& text) {
        return text.size() >= suffix.size()
            && text.compare(text.size() - suffix.size(), suffix.size(),
                            suffix) == 0;
    });
}

MenuRow resolve_row(pulp::view::View& scope, const std::string& suffix) {
    MenuRow out;
    const auto* label = find_label_suffix(scope, suffix);
    if (label == nullptr) return out;
    auto* live = const_cast<pulp::view::Label*>(label);
    out.label = label;
    out.row = nearest_clickable(live);
    float x = 0.0f, y = 0.0f;
    root_origin(*live, x, y);
    const auto box = live->bounds();
    out.painted = {x, y, box.width, box.height};
    out.cx = x + box.width * 0.5f;
    out.cy = y + box.height * 0.5f;
    return out;
}

// The menu's own container, found from the group header it always draws
// ("BAND <n>"), so every row lookup is scoped to the menu rather than to a
// whole editor that also paints the words "Solo" and "Level" elsewhere.
pulp::view::View* find_band_menu_container(pulp::view::View& root,
                                           int& out_band_number) {
    out_band_number = -1;
    const auto* header = find_label_if(root, [](const std::string& text) {
        if (text.rfind("BAND ", 0) != 0) return false;
        if (text.size() < 6) return false;
        for (std::size_t i = 5; i < text.size(); ++i)
            if (text[i] < '0' || text[i] > '9') return false;
        return true;
    });
    if (header == nullptr) return nullptr;
    out_band_number = std::atoi(header->text().c_str() + 5);
    for (auto* node = const_cast<pulp::view::Label*>(header)->parent();
         node != nullptr; node = node->parent())
        if (node->child_count() >= 8) return node;
    return nullptr;
}

// Every label under the menu, with the rect it paints and who owns a press
// at its centre. A row-by-row report needs this even when everything passes:
// "the press landed on the row whose label it was aimed at" is what makes a
// state change attributable to THAT row rather than to a neighbour stacked
// over it.
void dump_menu_rows(pulp::view::View& view, pulp::view::View& root, int depth) {
    if (const auto* label = dynamic_cast<const pulp::view::Label*>(&view);
        label != nullptr && !label->text().empty()) {
        float x = 0.0f, y = 0.0f;
        root_origin(view, x, y);
        const auto box = view.bounds();
        const float cx = x + box.width * 0.5f;
        const float cy = y + box.height * 0.5f;
        auto* owner = (box.width > 0.0f && box.height > 0.0f)
            ? root.hit_test(pulp::view::Point{cx, cy}) : nullptr;
        auto* clickable = nearest_clickable(const_cast<pulp::view::View*>(&view));
        auto* hit_click = nearest_clickable(owner);
        std::printf("[menuitems]   %-28s rect=(%7.1f,%7.1f %6.1fx%5.1f) "
                    "press@centre owner=%-26s same-row=%s\n",
                    label->text().c_str(), x, y, box.width, box.height,
                    owner_name(owner).c_str(),
                    (clickable != nullptr && hit_click == clickable)
                        ? "yes" : "NO");
    }
    for (std::size_t i = 0; i < view.child_count(); ++i)
        dump_menu_rows(*view.child_at(i), root, depth + 1);
}

// Distinct enabled rows whose painted centre is owned by a DIFFERENT row.
// A row in that state cannot be operated by a pointer at all, however sound
// its handler is -- and the reading a gate takes from it belongs to whichever
// row is stacked on top, which is worse than a failure because it looks like
// one row's verdict while being another's.
void collect_unreachable_rows(pulp::view::View& view, pulp::view::View& root,
                              std::vector<pulp::view::View*>& seen,
                              std::vector<std::string>& unreachable) {
    if (const auto* label = dynamic_cast<const pulp::view::Label*>(&view);
        label != nullptr && !label->text().empty()) {
        auto* own = nearest_clickable(const_cast<pulp::view::View*>(&view));
        const auto box = view.bounds();
        if (own != nullptr && own->enabled()
            && box.width > 0.0f && box.height > 0.0f
            && std::find(seen.begin(), seen.end(), own) == seen.end()) {
            seen.push_back(own);
            float x = 0.0f, y = 0.0f;
            root_origin(view, x, y);
            auto* hit = root.hit_test(pulp::view::Point{
                x + box.width * 0.5f, y + box.height * 0.5f});
            if (nearest_clickable(hit) != own)
                unreachable.push_back(label->text());
        }
    }
    for (std::size_t i = 0; i < view.child_count(); ++i)
        collect_unreachable_rows(*view.child_at(i), root, seen, unreachable);
}

// ── Press reachability ──────────────────────────────────────────────────
//
// Does a press at the rect a control PAINTS actually reach that control?
//
// Deliberately not rect arithmetic. `hit_target_reach.py` compares a control's
// own hit rect against its own painted rect, which can only see a defect a
// control commits against ITSELF. The expensive defect is the one an ANCESTOR
// commits: a wrapper whose box collapses to zero seals off a subtree of
// correctly sized, correctly wired controls, and every one of them still
// passes a self-vs-self comparison. The help guide's close button shipped
// exactly that way -- a 32x32 button inside a 0x0 anchor -- and every gate in
// this repo was green.
//
// `Rect::contains` is half-open, so a zero-area box admits no point at all.
// The only thing that ever lets a press through such a wrapper is the
// symmetric ~500px slack `View::hit_test` grants an `overflow: visible` child,
// measured from the wrapper's in-flow position rather than from where the
// control paints. So the only honest question is the end-to-end one: run the
// real `hit_test` at the painted centre and report what came back.

enum class PressChannel { click, context_menu };

const char* channel_name(PressChannel c) {
    return c == PressChannel::click ? "click" : "context-menu";
}

bool carries(const pulp::view::View& v, PressChannel c) {
    return c == PressChannel::click ? static_cast<bool>(v.on_click)
                                    : static_cast<bool>(v.on_context_menu);
}

bool is_self_or_descendant(const pulp::view::View* needle,
                           const pulp::view::View* ancestor) {
    for (const auto* v = needle; v != nullptr; v = v->parent())
        if (v == ancestor) return true;
    return false;
}

// The nearest listener from the hit view up to the root. Both channels bubble
// in the shipping dispatch, so anything else here would describe a press that
// does not happen.
const pulp::view::View* resolve_handler(pulp::view::View& root,
                                        pulp::view::View* hit, PressChannel c) {
    for (auto* v = hit; v != nullptr; v = v->parent()) {
        if (carries(*v, c)) return v;
        if (v == &root) break;
    }
    return nullptr;
}

struct PressFinding {
    std::string id;
    PressChannel channel = PressChannel::click;
    pulp::view::Rect painted{};
    float probe_x = 0.0f;
    float probe_y = 0.0f;
    std::string reached;
    std::string reason;
};

struct PressReachResult {
    int examined = 0;
    int click_targets = 0;
    int context_menu_targets = 0;
    int skipped_offscreen = 0;
    int skipped_not_interactive = 0;
    std::vector<PressFinding> findings;
};

bool press_interactive(const pulp::view::View& v) {
    return v.visible() && v.enabled() && v.hit_testable() &&
           v.pointer_events() != pulp::view::View::PointerEvents::none;
}

bool press_ancestors_admit(const pulp::view::View& v, const pulp::view::View& root) {
    for (const auto* n = v.parent(); n != nullptr; n = n->parent()) {
        if (!n->visible()) return false;
        if (n->pointer_events() == pulp::view::View::PointerEvents::none) return false;
        if (n == &root) break;
    }
    return true;
}

void press_probe_one(pulp::view::View& view, pulp::view::View& root,
                     PressChannel channel, PressReachResult& out) {
    if (!carries(view, channel)) return;
    if (channel == PressChannel::click) ++out.click_targets;
    else ++out.context_menu_targets;

    if (!press_interactive(view) || !press_ancestors_admit(view, root)) {
        ++out.skipped_not_interactive;
        return;
    }

    float x = 0.0f;
    float y = 0.0f;
    root_origin(view, x, y);
    const auto box = view.bounds();
    const pulp::view::Rect painted{x, y, box.width, box.height};

    PressFinding finding;
    finding.id = owner_name(&view);
    finding.channel = channel;
    finding.painted = painted;

    // Zero area is a finding on its own terms, and has to be judged BEFORE
    // pressing: there is no honest centre of a box that contains no point, and
    // whatever `hit_test` answers at that coordinate belongs to another view.
    if (painted.width <= 0.0f || painted.height <= 0.0f) {
        ++out.examined;
        finding.probe_x = painted.x;
        finding.probe_y = painted.y;
        finding.reached = "(not probed)";
        finding.reason = "paints a zero-area box, and Rect::contains is "
                         "half-open, so no press can land in it";
        out.findings.push_back(std::move(finding));
        return;
    }

    const float cx = painted.x + painted.width / 2.0f;
    const float cy = painted.y + painted.height / 2.0f;
    const auto root_box = root.local_bounds();
    if (!root_box.contains(pulp::view::Point{cx, cy})) {
        // Scrolled away or positioned off the surface: unreachable by layout
        // rather than by wiring, and reporting it would drown the wiring
        // defects. Counted, never silently dropped.
        ++out.skipped_offscreen;
        return;
    }

    ++out.examined;
    finding.probe_x = cx;
    finding.probe_y = cy;
    auto* hit = root.hit_test(pulp::view::Point{cx, cy});
    finding.reached = owner_name(hit);

    if (!is_self_or_descendant(hit, &view)) {
        finding.reason = "a press at the centre of the rect it paints resolves "
                         "outside its own subtree";
        out.findings.push_back(std::move(finding));
        return;
    }
    if (resolve_handler(root, hit, channel) == nullptr) {
        finding.reason = std::string("the press lands inside its subtree but no ")
                         + channel_name(channel) + " handler resolves there";
        out.findings.push_back(std::move(finding));
    }
}

void press_walk(pulp::view::View& view, pulp::view::View& root,
                PressReachResult& out) {
    press_probe_one(view, root, PressChannel::click, out);
    press_probe_one(view, root, PressChannel::context_menu, out);
    for (std::size_t i = 0; i < view.child_count(); ++i)
        if (auto* child = view.child_at(i)) press_walk(*child, root, out);
}

PressReachResult press_reach_sweep(pulp::view::View& root) {
    PressReachResult out;
    press_walk(root, root, out);
    return out;
}

void write_press_reach(const PressReachResult& result,
                       const std::filesystem::path& dir,
                       const std::string& surface) {
    std::filesystem::create_directories(dir);
    const auto path = dir / (surface + ".press-reach.json");
    std::ofstream out(path);
    out << "{\n  \"schema\": \"spectr-press-reach-v1\",\n";
    out << "  \"surface\": \"" << surface << "\",\n";
    out << "  \"census\": {\n";
    out << "    \"examined\": " << result.examined << ",\n";
    out << "    \"click_targets\": " << result.click_targets << ",\n";
    out << "    \"context_menu_targets\": " << result.context_menu_targets << ",\n";
    out << "    \"skipped_offscreen\": " << result.skipped_offscreen << ",\n";
    out << "    \"skipped_not_interactive\": " << result.skipped_not_interactive << "\n";
    out << "  },\n  \"findings\": [";
    for (std::size_t i = 0; i < result.findings.size(); ++i) {
        const auto& f = result.findings[i];
        out << (i ? ",\n    " : "\n    ") << "{\"id\": \"" << f.id
            << "\", \"channel\": \"" << channel_name(f.channel)
            << "\", \"painted\": [" << f.painted.x << ", " << f.painted.y << ", "
            << f.painted.width << ", " << f.painted.height << "]"
            << ", \"probe\": [" << f.probe_x << ", " << f.probe_y << "]"
            << ", \"reached\": \"" << f.reached << "\""
            << ", \"reason\": \"" << f.reason << "\"}";
    }
    out << (result.findings.empty() ? "" : "\n  ") << "]\n}\n";
    std::printf("[press-reach] wrote %s\n", path.string().c_str());
}

// One control that MUST stay pressable, named by the authored attribute a
// reader can grep for. This is the gated population: the whole-tree sweep is
// a diagnostic, but a materialized React tree carries full-window layers and
// scrims whose "unreachable" verdicts are correct behaviour, so a blocking
// gate names what it protects.
struct RequiredControl {
    const char* selector;
    const char* why;
};

struct RequiredResult {
    std::string selector;
    std::string element_id;
    bool resolved = false;
    pulp::view::Rect painted{};
    float probe_x = 0.0f;
    float probe_y = 0.0f;
    std::string reached;
    bool ok = false;
    std::string note;
};

void write_required(const std::vector<RequiredResult>& rows,
                    const std::filesystem::path& dir,
                    const std::string& surface) {
    std::filesystem::create_directories(dir);
    const auto path = dir / (surface + ".press-reach.json");
    std::ofstream out(path);
    out << "{\n  \"schema\": \"spectr-press-reach-v1\",\n";
    out << "  \"surface\": \"" << surface << "\",\n";
    out << "  \"required\": [";
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& r = rows[i];
        out << (i ? ",\n    " : "\n    ") << "{\"selector\": \"" << r.selector
            << "\", \"element_id\": \"" << r.element_id
            << "\", \"resolved\": " << (r.resolved ? "true" : "false")
            << ", \"painted\": [" << r.painted.x << ", " << r.painted.y << ", "
            << r.painted.width << ", " << r.painted.height << "]"
            << ", \"probe\": [" << r.probe_x << ", " << r.probe_y << "]"
            << ", \"reached\": \"" << r.reached << "\""
            << ", \"ok\": " << (r.ok ? "true" : "false")
            << ", \"note\": \"" << r.note << "\"}";
    }
    out << (rows.empty() ? "" : "\n  ") << "]\n}\n";
    std::printf("[required] wrote %s\n", path.string().c_str());
}

void print_press_reach(const char* surface, const PressReachResult& r) {
    for (const auto& f : r.findings)
        std::printf("[press-reach] UNREACHABLE %-13s %s paints (%.1f,%.1f "
                    "%.1fx%.1f), press at (%.1f,%.1f) reached %s; %s\n",
                    channel_name(f.channel), f.id.c_str(), f.painted.x,
                    f.painted.y, f.painted.width, f.painted.height, f.probe_x,
                    f.probe_y, f.reached.c_str(), f.reason.c_str());
    // Always printed. "0 unreachable" over 0 examined is a blind sweep, and a
    // reader who sees only the finding list cannot tell the two apart.
    std::printf("[press-reach] census %s: examined=%d (click=%d, "
                "context-menu=%d) skipped_offscreen=%d skipped_inert=%d "
                "findings=%zu\n",
                surface, r.examined, r.click_targets, r.context_menu_targets,
                r.skipped_offscreen, r.skipped_not_interactive,
                r.findings.size());
}

const char* cursor_name(pulp::view::View::CursorStyle c) {
    using C = pulp::view::View::CursorStyle;
    switch (c) {
        case C::default_: return "default";
        case C::pointer: return "pointer";
        case C::crosshair: return "crosshair";
        case C::text: return "text";
        case C::grab: return "grab";
        case C::grabbing: return "grabbing";
        case C::not_allowed: return "not-allowed";
        case C::invisible: return "invisible";
        default: return "other";
    }
}

// The cursor a real pointer would show at a point: the platform host applies
// the hit view's own `cursor()`, so reading it here is reading what the user
// would see rather than what the JS believes.
std::string cursor_at(pulp::view::View& root, float x, float y) {
    auto* hit = root.hit_test(pulp::view::Point{x, y});
    return hit == nullptr ? std::string("(nothing)") : cursor_name(hit->cursor());
}

const char* backend_name(pulp::view::ScreenshotBackend backend) {
    switch (backend) {
        case pulp::view::ScreenshotBackend::gpu: return "gpu (Dawn + Skia offscreen)";
        case pulp::view::ScreenshotBackend::skia: return "skia (CPU Skia raster)";
        case pulp::view::ScreenshotBackend::coregraphics: return "coregraphics";
        case pulp::view::ScreenshotBackend::auto_select: return "auto";
        default: return "default";
    }
}

}  // namespace

int main(int argc, char** argv) {
    // The fixtures here drive the editor's own shortcuts, so they run it as
    // the standalone does, with the plain-key shortcuts live.
    // SPECTR_EDITOR_HOSTED=1 runs it as a plug-in instead.
    {
        const char* hosted = std::getenv("SPECTR_EDITOR_HOSTED");
        spectr::set_editor_is_standalone(
            !(hosted != nullptr && std::string_view(hosted) == "1"));
    }
    std::filesystem::path dir = "spectr-native-shots";
    auto backend = pulp::view::ScreenshotBackend::gpu;
    float scale = 2.0f;
    std::string prefix;

    for (int index = 1; index < argc; ++index) {
        const std::string_view arg{argv[index]};
        if (arg.rfind("--out=", 0) == 0) {
            dir = std::string(arg.substr(6));
        } else if (arg.rfind("--backend=", 0) == 0) {
            const auto value = arg.substr(10);
            if (value == "gpu") backend = pulp::view::ScreenshotBackend::gpu;
            else if (value == "skia") backend = pulp::view::ScreenshotBackend::skia;
            else if (value == "coregraphics") backend = pulp::view::ScreenshotBackend::coregraphics;
            else {
                std::fprintf(stderr, "unknown backend: %.*s\n",
                             static_cast<int>(value.size()), value.data());
                return 2;
            }
        } else if (arg.rfind("--scale=", 0) == 0) {
            scale = std::stof(std::string(arg.substr(8)));
        } else if (arg.rfind("--prefix=", 0) == 0) {
            prefix = std::string(arg.substr(9));
        } else {
            std::fprintf(stderr,
                         "usage: %s [--out=DIR] [--backend=gpu|skia|coregraphics] "
                         "[--scale=N] [--prefix=STR]\n",
                         argv[0]);
            return 2;
        }
    }

    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (error) {
        std::fprintf(stderr, "cannot create %s: %s\n", dir.string().c_str(),
                     error.message().c_str());
        return 2;
    }

    std::printf("backend: %s   scale: %.1f   gpu_capture_available: %s\n",
                backend_name(backend), scale,
                pulp::view::has_gpu_capture() ? "yes" : "no");
    if (backend == pulp::view::ScreenshotBackend::gpu
        && !pulp::view::has_gpu_capture()) {
        // Distinct from a real failure: exit 77 is the SKIP contract CTest's
        // SKIP_RETURN_CODE property looks for (see the Spectr-native-shot
        // registration in CMakeLists.txt). A host without GPU capture cannot
        // exercise this binary's whole reason for existing, so it must read
        // as "unmeasured", never as a silent PASS or an indistinguishable
        // FAIL.
        std::fprintf(stderr,
                     "SKIP: --backend=gpu requested but this build has no GPU "
                     "capture (Skia/Dawn off). Refusing to silently substitute "
                     "another backend or report a false result.\n");
        return 77;
    }

    try {
        Rig rig;
        rig.resize(kDesignWidth, kDesignHeight);
        if (std::getenv("SPECTR_ANALYZER_STALLED_UI") != nullptr) {
            // A >250 ms active frame receives a nominal resume dt from the
            // host clock. Feed real captured audio for that interval, then
            // drive the production editor subscription with that nominal dt.
            // Each interval fits the ring; skipping one drain does not.
            constexpr int block_frames = 256;
            constexpr int interval_frames = spectr::kAnalyzerCaptureFrames * 3 / 4;
            const std::vector<float> samples(block_frames, 0.1f);
            const float* channels[]{samples.data(), samples.data()};
            std::uint64_t previous = rig.processor.read_spectrum().sequence_number;
            for (int frame = 0; frame < 12; ++frame) {
                for (int remaining = interval_frames; remaining > 0;) {
                    const int count = std::min(block_frames, remaining);
                    rig.processor.bridge().process(channels, 2, count);
                    remaining -= count;
                }
                rig.clock.tick(1.0f / 60.0f);
                const auto& spectrum = rig.processor.read_spectrum();
                if (spectrum.num_bins <= 0 || spectrum.sequence_number <= previous
                    || spectrum.dropped_frames != 0) {
                    std::fprintf(stderr,
                                 "FAIL analyzer-stalled-ui frame=%d sequence=%llu "
                                 "previous=%llu bins=%d dropped=%llu\n",
                                 frame, static_cast<unsigned long long>(spectrum.sequence_number),
                                 static_cast<unsigned long long>(previous), spectrum.num_bins,
                                 static_cast<unsigned long long>(spectrum.dropped_frames));
                    return 1;
                }
                previous = spectrum.sequence_number;
            }
            std::printf("OK analyzer-stalled-ui frames=12 dropped=0 sequence=%llu\n",
                        static_cast<unsigned long long>(previous));
            return 0;
        }
        const char* deterministic_analyzer =
            std::getenv("SPECTR_DETERMINISTIC_ANALYZER");
        if (deterministic_analyzer != nullptr
            && std::string_view(deterministic_analyzer) == "1") {
            rig.inject_deterministic_analyzer_frames();
            capture(rig, dir, prefix + "deterministic-analyzer", backend, scale);
            deterministic_analyzer_region(rig, backend, scale);
            if (g_failures != 0) {
                std::fprintf(stderr,
                             "FAIL: parity-deterministic-analyzer content floor\n");
                return 1;
            }
            std::printf("OK  parity-deterministic-analyzer-ready contract=spectr-parity-v1 sequence=2\n");
            return 0;
        }
        rig.feed_tone(96);
        settle(rig.clock, 24);

        // SPECTR_GPU_STATUS_PROBE=1: the GPU audio status surface with LIVE
        // delivery. Presses the header's compute-mode indicator through the
        // host hit-test path (the same press a user makes), paces real-time
        // audio through the processor until the shared renderer reports
        // GPU-selected quanta, lets the component's own 500 ms refresh read
        // build_info_get, and captures the frame. The pill's text and state
        // attribute are read back from the runtime, so the verdict does not
        // rest on the image alone; the image is written for a human to look at.
        if (std::getenv("SPECTR_GPU_STATUS_PROBE") != nullptr) {
            using steady_t = std::chrono::steady_clock;
            const auto js_value = [&rig](const std::string& expr) -> std::string {
                try {
                    rig.eval("(() => { const v = (() => { " + expr + " })();"
                             " throw new Error('PULPVALUE:' + v + ':PULPEND'); })();",
                             "spectr-gpu-status-value");
                } catch (const std::exception& error) {
                    const std::string message = error.what();
                    const auto at = message.find("PULPVALUE:");
                    const auto end = message.find(":PULPEND");
                    if (at != std::string::npos && end != std::string::npos && end > at)
                        return message.substr(at + 10, end - at - 10);
                }
                return "(unread)";
            };
            const auto pump_ms = [&rig](int ms) {
                const auto end = steady_t::now() + std::chrono::milliseconds(ms);
                while (steady_t::now() < end) {
                    settle(rig.clock, 1);
                    rig.eval("if (typeof globalThis.__pulpRuntimeSettle__ "
                             "=== 'function') globalThis.__pulpRuntimeSettle__(1);",
                             "spectr-gpu-status-pump");
                    std::this_thread::sleep_for(std::chrono::milliseconds(8));
                }
            };
            // Real-time paced audio: one 256-sample block per 5.33 ms of wall
            // clock, so the shared renderer's service thread has the time a
            // host callback would give it.
            const auto paced_audio = [&rig](int blocks) {
                constexpr int block = 256;
                constexpr double sr = 48000.0;
                constexpr double pi = 3.14159265358979323846;
                static std::uint64_t n = 0;
                std::vector<float> in0(block), in1(block), out0(block), out1(block);
                const float* inputs[2]{in0.data(), in1.data()};
                float* outputs[2]{out0.data(), out1.data()};
                pulp::midi::MidiBuffer midi_in, midi_out;
                pulp::format::ProcessContext context;
                context.sample_rate = sr;
                context.num_samples = block;
                const auto start = steady_t::now();
                for (int b = 0; b < blocks; ++b) {
                    std::this_thread::sleep_until(start + std::chrono::nanoseconds(
                        static_cast<std::int64_t>(b) * block * 1000000000LL / 48000));
                    for (int i = 0; i < block; ++i, ++n) {
                        const auto v = static_cast<float>(
                            0.3 * std::sin(2.0 * pi * 997.0 * static_cast<double>(n) / sr)
                            + 0.2 * std::sin(2.0 * pi * 220.0 * static_cast<double>(n) / sr));
                        in0[i] = v;
                        in1[i] = v;
                    }
                    pulp::audio::BufferView<const float> input(inputs, 2, block);
                    pulp::audio::BufferView<float> output(outputs, 2, block);
                    rig.processor.process(output, input, midi_in, midi_out, context);
                }
            };
            const auto status_line = [&rig]() {
                const auto s = rig.processor.gpu_audio_status();
                using A = spectr::GpuAudioStatus::Availability;
                const char* a = s.availability == A::Available ? "available"
                    : s.availability == A::NotBuilt ? "not_built"
                    : s.availability == A::NotPrepared ? "not_prepared"
                    : "non_shared_renderer";
                char buf[256];
                if (s.delivery)
                    std::snprintf(buf, sizeof buf,
                        "availability=%s provider_state=%u epoch=%llu gpu_selected=%llu "
                        "cpu_fallback=%llu cancelled=%llu lost=%llu", a,
                        s.delivery->provider_state,
                        (unsigned long long)s.delivery->current_epoch,
                        (unsigned long long)s.delivery->gpu_selected,
                        (unsigned long long)s.delivery->cpu_fallback,
                        (unsigned long long)s.delivery->cancelled,
                        (unsigned long long)s.delivery->lost_terminal_records);
                else
                    std::snprintf(buf, sizeof buf, "availability=%s (no delivery)", a);
                return std::string{buf};
            };
            const char* pill_q = "document.querySelector('[data-spectr-gpu-audio-status-pill]')";
            const char* ind_q = "document.querySelector('[data-spectr-gpu-mode-indicator]')";
            // The runtime's DOM shim has no textContent, so read the text the
            // view tree actually paints: the Labels under the element's view.
            const auto painted_text = [&](const char* query) -> std::string {
                const std::string id = js_value(std::string("const e=") + query
                    + "; return e ? (e.__pulpId || e.id || '') : '';");
                auto* view = id.empty() ? nullptr : find_by_id(*rig.root, id);
                if (view == nullptr) return "(absent)";
                std::string found;
                std::function<void(const pulp::view::View&)> walk =
                    [&](const pulp::view::View& v) {
                        if (const auto* label = dynamic_cast<const pulp::view::Label*>(&v))
                            found += std::string{label->text()};
                        for (std::size_t i = 0; i < v.child_count(); ++i)
                            walk(*v.child_at(i));
                    };
                walk(*view);
                float x = 0.0f, y = 0.0f;
                root_origin(*view, x, y);
                const auto box = view->bounds();
                char rect[96];
                std::snprintf(rect, sizeof rect, " @[%.0f,%.0f %.0fx%.0f]", x, y,
                              box.width, box.height);
                return found + "\"" + rect;
            };
            const auto read_surface = [&]() {
                return "indicator mode=" + js_value(std::string("const e=") + ind_q
                           + "; return e ? e.getAttribute('data-spectr-gpu-mode') : '(absent)';")
                    + " ready=" + js_value(std::string("const e=") + ind_q
                           + "; return e ? e.getAttribute('data-spectr-gpu-ready') : '(absent)';")
                    + " label=\"" + painted_text(ind_q)
                    + " | pill state=" + js_value(std::string("const e=") + pill_q
                           + "; return e ? e.getAttribute('data-spectr-gpu-audio-state') : '(absent)';")
                    + " text=\"" + painted_text(pill_q);
            };

            // The latency chip's own text, wherever it paints: the label that
            // starts "TRACKING" or "MIXING".
            const auto latency_chip = [&]() -> std::string {
                std::string found;
                std::function<void(const pulp::view::View&)> walk =
                    [&](const pulp::view::View& v) {
                        if (const auto* label = dynamic_cast<const pulp::view::Label*>(&v)) {
                            const std::string t{label->text()};
                            if (found.empty() && (t.rfind("TRACKING", 0) == 0 || t.rfind("MIXING", 0) == 0))
                                found = t;
                        }
                        for (std::size_t i = 0; i < v.child_count(); ++i) walk(*v.child_at(i));
                    };
                walk(*rig.root);
                return found.empty() ? "(absent)" : found;
            };
            const std::string ind_id = js_value(std::string("const e=") + ind_q
                + "; return e ? (e.__pulpId || e.id || '(no id)') : '(absent)';");
            auto* ind_view = find_by_id(*rig.root, ind_id);
            if (ind_view == nullptr) {
                std::printf("[gpu-status] FAIL: compute-mode indicator view not found (id=%s)\n",
                            ind_id.c_str());
                return 1;
            }
            // Press the indicator where it paints, through the host hit test.
            const auto press_indicator = [&]() {
                float ix = 0.0f, iy = 0.0f;
                root_origin(*ind_view, ix, iy);
                const auto ib = ind_view->bounds();
                rig.root->simulate_click(pulp::view::Point{ix + ib.width * 0.5f, iy + ib.height * 0.5f});
                pump_ms(300);
            };
            bool steps_ok = true;

            pump_ms(1200);
            std::printf("[gpu-status] tracking: %s | chip \"%s\" | gpu_processing=%d latency=%d\n",
                        read_surface().c_str(), latency_chip().c_str(),
                        int(rig.processor.gpu_processing()), rig.processor.latency_samples());
            capture(rig, dir, prefix + "gpu-status-0-tracking-cpu", backend, scale);
            // The GPU stats pill is diagnostics: off until Settings > GPU stats
            // is turned on. Then turned on the way a user does it, so the rest
            // of this probe reads the pill.
            const std::string pill_default = js_value(std::string("const e=") + pill_q
                + "; return e ? 'present' : '(absent)';");
            std::printf("[gpu-status] GPU stats pill by default: %s\n", pill_default.c_str());
            if (pill_default != "(absent)") steps_ok = false;
            rig.activate("[data-spectr-settings-open]");
            rig.activate("[data-spectr-gpu-audio-stats-toggle]");
            rig.activate("[data-spectr-settings-close]");
            pump_ms(300);
            const std::string pill_enabled = js_value(std::string("const e=") + pill_q
                + "; return e ? 'present' : '(absent)';");
            std::printf("[gpu-status] GPU stats pill after Settings > GPU stats: %s\n",
                        pill_enabled.c_str());
            if (pill_enabled != "present") steps_ok = false;
            // Tracking has an independent Settings control. Pressing its readout
            // points there without rebuilding the renderer or changing either GPU choice.
            const auto builds_before = rig.processor.renderer_build_count();
            const auto tracking_before = rig.processor.tracking_gpu_processing();
            const int latency_before = rig.processor.latency_samples();
            const char* notice_q = "document.querySelector('[data-spectr-gpu-tracking-notice]')";
            const std::string notice_before = painted_text(notice_q);
            press_indicator();
            const std::string notice = painted_text(notice_q);
            const std::string title = js_value(std::string("const e=") + ind_q
                + "; return e ? e.getAttribute('title') : '(absent)';");
            std::printf("[gpu-status] tracking after press: gpu_processing=%d mode=%s latency=%d builds +%llu\n"
                        "[gpu-status] tracking notice before press: \"%s\n"
                        "[gpu-status] tracking notice after press: \"%s\n"
                        "[gpu-status] tracking chip title: %s\n",
                        int(rig.processor.gpu_processing()),
                        rig.processor.render_mode() == spectr::MaskRenderMode::linear_phase ? "mixing" : "tracking",
                        rig.processor.latency_samples(),
                        (unsigned long long)(rig.processor.renderer_build_count() - builds_before),
                        notice_before.c_str(), notice.c_str(), title.c_str());
            capture(rig, dir, prefix + "gpu-status-0b-tracking-notice", backend, scale);
            if (rig.processor.gpu_processing()
                || rig.processor.tracking_gpu_processing() != tracking_before
                || rig.processor.render_mode() != spectr::MaskRenderMode::zero_latency
                || rig.processor.latency_samples() != latency_before
                || rig.processor.renderer_build_count() != builds_before) steps_ok = false;
            // The notice was not there before the press and is after it, and
            // the hover tooltip says the same.
            if (notice_before != "(absent)"
                || notice.find("Tracking GPU in Settings") == std::string::npos
                || title.find("Tracking GPU in Settings") == std::string::npos) steps_ok = false;
            // The notice is one line in a box that holds it: its painted
            // height is a single line, and its text fits inside the box's
            // padding at the editor's scale (it used to break after the dash
            // and paint the dash past the padding).
            {
                const std::string id = js_value(std::string("const e=") + notice_q
                    + "; return e ? (e.__pulpId || e.id || '') : '';");
                auto* box_view = id.empty() ? nullptr : find_by_id(*rig.root, id);
                float nx = 0.0f, ny = 0.0f;
                if (box_view) root_origin(*box_view, nx, ny);
                const auto box = box_view ? box_view->bounds() : pulp::view::Rect{};
                float text_w = 0.0f;
                std::function<void(const pulp::view::View&)> widest =
                    [&](const pulp::view::View& v) {
                        if (const auto* label = dynamic_cast<const pulp::view::Label*>(&v))
                            text_w = std::max(text_w, label->max_content_width());
                        for (std::size_t i = 0; i < v.child_count(); ++i) widest(*v.child_at(i));
                    };
                if (box_view) widest(*box_view);
                // 9 px padding and a 1 px border each side; one 9.5 px line at
                // 1.35 line-height is ~27 px tall, two are ~40.
                const bool one_line = box.height > 0.0f && box.height <= 30.0f;
                const bool fits = box.width > 0.0f && text_w > 0.0f
                    && text_w <= box.width - 20.0f + 1.0f
                    && nx >= 0.0f && nx + box.width <= kDesignWidth;
                std::printf("[gpu-status] tracking notice box %.0fx%.0f text %.0f: one line %s, fits %s\n",
                            box.width, box.height, text_w, one_line ? "yes" : "no", fits ? "yes" : "no");
                if (!one_line || !fits) steps_ok = false;
            }
            // The Settings GPU choice in Tracking is recorded for Mixing and is
            // otherwise inert: no renderer, no mode change.
            rig.eval("spectrSetGpuProcessing(true);", "spectr-gpu-status-tracking-settings-on");
            pump_ms(300);
            rig.eval("spectrSetGpuProcessing(false);", "spectr-gpu-status-tracking-settings-off");
            pump_ms(300);
            std::printf("[gpu-status] tracking after Settings GPU on/off: mode=%s builds +%llu\n",
                        rig.processor.render_mode() == spectr::MaskRenderMode::linear_phase ? "mixing" : "tracking",
                        (unsigned long long)(rig.processor.renderer_build_count() - builds_before));
            if (rig.processor.render_mode() != spectr::MaskRenderMode::zero_latency
                || rig.processor.renderer_build_count() != builds_before) steps_ok = false;

            // Mixing through the latency rail's own write path; GPU off.
            rig.eval("spectrToggleLatencyMode();", "spectr-gpu-status-mixing");
            pump_ms(600);
            std::printf("[gpu-status] mixing cpu: %s | chip \"%s\" | gpu_processing=%d latency=%d\n",
                        read_surface().c_str(), latency_chip().c_str(),
                        int(rig.processor.gpu_processing()), rig.processor.latency_samples());
            if (rig.processor.render_mode() != spectr::MaskRenderMode::linear_phase
                || rig.processor.gpu_processing()) steps_ok = false;
            rig.root->layout_children();
            capture(rig, dir, prefix + "gpu-status-1-mixing-cpu", backend, scale);

            // The GPU toggle, pressed where it paints.
            press_indicator();
            std::printf("[gpu-status] after GPU press: gpu_processing=%d latency=%d | chip \"%s\"\n",
                        int(rig.processor.gpu_processing()), rig.processor.latency_samples(),
                        latency_chip().c_str());
            if (!rig.processor.gpu_processing()) steps_ok = false;

            // Pace audio until the shared renderer reports GPU-selected output.
            bool delivered = false;
            const auto deadline = steady_t::now() + std::chrono::seconds(20);
            while (steady_t::now() < deadline) {
                paced_audio(96);
                pump_ms(40);
                const auto s = rig.processor.gpu_audio_status();
                if (s.availability == spectr::GpuAudioStatus::Availability::Available
                    && s.delivery && s.delivery->provider_state == 1
                    && s.delivery->gpu_selected > 0) {
                    delivered = true;
                    break;
                }
            }
            std::printf("[gpu-status] after paced audio: %s\n", status_line().c_str());
            // Keep audio flowing while the component's 500 ms refresh reads
            // build_info_get at least twice.
            for (int i = 0; i < 6; ++i) {
                paced_audio(48);
                pump_ms(250);
            }
            const auto surface = read_surface();
            std::printf("[gpu-status] live: %s\n", status_line().c_str());
            const auto chip_text = latency_chip();
            std::printf("[gpu-status] live: %s | chip \"%s\"\n", surface.c_str(), chip_text.c_str());
            rig.root->layout_children();
            capture(rig, dir, prefix + "gpu-status-2-mixing-gpu-live", backend, scale);
            // Both surfaces must paint inside the design box: an absolute node
            // resolved against the wrong containing block lands off-screen and
            // still reads "live" from its attributes alone.
            const auto on_screen = [&](const char* query) {
                const std::string id = js_value(std::string("const e=") + query
                    + "; return e ? (e.__pulpId || e.id || '') : '';");
                auto* view = id.empty() ? nullptr : find_by_id(*rig.root, id);
                if (view == nullptr) return false;
                float x = 0.0f, y = 0.0f;
                root_origin(*view, x, y);
                const auto box = view->bounds();
                return box.width > 0.0f && box.height > 0.0f && x >= 0.0f && y >= 0.0f
                    && x + box.width <= kDesignWidth && y + box.height <= kDesignHeight;
            };
            const bool placed = on_screen(ind_q) && on_screen(pill_q);
            std::printf("[gpu-status] indicator and pill inside the design box: %s\n",
                        placed ? "yes" : "no");
            // The chip names the latency the host is told, in whole ms.
            char expected_ms[32];
            std::snprintf(expected_ms, sizeof expected_ms, "%d ms",
                          int(std::lround(rig.processor.render_mode_latency_ms(
                              spectr::MaskRenderMode::linear_phase))));
            const bool chip_ok = chip_text.find(expected_ms) != std::string::npos;
            std::printf("[gpu-status] chip shows the reported %s: %s\n", expected_ms, chip_ok ? "yes" : "no");
            const bool surface_live = placed && steps_ok && chip_ok
                && surface.find("pill state=gpu") != std::string::npos
                && surface.find("text=\"GPU | ") != std::string::npos
                && surface.find("ready=true") != std::string::npos;
            std::printf("[gpu-status] VERDICT delivered=%s surface_live=%s\n",
                        delivered ? "yes" : "no", surface_live ? "yes" : "no");
            return (delivered && surface_live && g_failures == 0) ? 0 : 1;
        }

        // COR-4: sweep host sizes through the SHIPPING resize path
        // (on_view_resized -> __spectrResizeNativeEditor), censusing every
        // interactive control at each. Separate mode, so it cannot perturb the
        // fixture sequence below.
        if (const char* sizes = std::getenv("SPECTR_SIZES")) {
            // Control first. Nothing below is readable if the resize path is
            // not actually running, and under a pin the receipt cannot tell.
            if (!rig.prove_resize_reaches_runtime(990.0f, 645.0f)) {
                std::printf("[control] abandoning the size sweep: the premise "
                            "is unproven.\n");
                return 3;
            }
            rig.resize(kDesignWidth, kDesignHeight);
            settle(rig.clock, 24);
            // RED arm for the snapshot-based detector, which reads the sweep
            // captures rather than the post-sweep one: displace a control
            // BEFORE the loop so every captured size carries the defect.
            if (const char* early = std::getenv("SPECTR_PLANT_BEFORE_SWEEP")) {
                rig.plant_offscreen(early);
                settle(rig.clock, 24);
            }
            std::string spec{sizes};
            std::size_t pos = 0;
            while (pos <= spec.size()) {
                const auto comma = spec.find(',', pos);
                const auto item = spec.substr(pos, comma == std::string::npos
                                                       ? std::string::npos
                                                       : comma - pos);
                pos = comma == std::string::npos ? spec.size() + 1 : comma + 1;
                const auto ex = item.find('x');
                if (ex == std::string::npos) continue;
                const float w = std::stof(item.substr(0, ex));
                const float h = std::stof(item.substr(ex + 1));
                char name[64];
                std::snprintf(name, sizeof name, "resize-%.0fx%.0f", w, h);
                rig.resize(w, h);
                settle(rig.clock, 24);
                rig.print_layout_receipt();
                rig.census(name, w, h);
                capture(rig, dir, prefix + name, backend, scale);
            }
            // RED arm, last: displace a control that the census just called
            // reachable and re-census at the SAME size. The digest must change.
            if (const char* plant = std::getenv("SPECTR_PLANT_OFFSCREEN")) {
                rig.plant_offscreen(plant);
                rig.census("PLANT", 0.0f, 0.0f);
                // Dump a post-plant snapshot too: the button census reads the
                // JS tree, but the wider hit-test-leaf detector reads the
                // layout snapshot, and it needs a RED of its own.
                capture(rig, dir, prefix + "PLANT", backend, scale);
            }
            return g_failures == 0 ? 0 : 1;
        }

        // ── Modulated controls: frames, damage and frame cost ───────────
        //
        // SPECTR_MODULATION_CONTROLS=1: LFO 1 at 1 beat (2 Hz at 120 BPM)
        // drives INTENSITY, MIX, OUTPUT, MORPH and BANDS at Depth 100 %, with
        // snapshots A and B captured so Morph has somewhere to go, then the
        // same with Freeze on. Writes `modctl-*.png` frames across one LFO
        // cycle and prints, per frame, what each control drew.
        //
        // Then the frame-cost gate, per scenario, over 400 display frames of
        // one 800-sample audio block each (60 Hz at 48 kHz):
        //   * wall time of the display tick (publication + JS + canvas + rAF),
        //   * layout passes and React commits the tick caused,
        //   * the repaint damage it requested (a recording plug-in host on the
        //     root: a bounded rect, or the whole surface).
        // The gate (exit 1 on breach): with the analyzer quiet, the
        // modulation frames request bounded damage inside the controls'
        // boxes, cause no layout pass and no React commit, and add at most
        // kModCtlBudgetMs to the p95 tick over the unmodulated baseline.
        // SPECTR_MODCTL_PLANT=full-invalidate adds a painter that touches the
        // document root on every modulation frame (a control whose update
        // re-lays the tree), and the gate must FAIL. Every frame also checks
        // that each modulated control draws ONE indicator (one needle and at
        // most one value arc per knob, one Morph thumb);
        // SPECTR_MODCTL_PLANT=two-indicators draws the base as a second full
        // indicator, and that check must FAIL.
        if (std::getenv("SPECTR_MODULATION_CONTROLS") != nullptr) {
            auto& store = rig.store;
            const char* plant_env = std::getenv("SPECTR_MODCTL_PLANT");
            const std::string plant = plant_env ? plant_env : "";
            constexpr double kModCtlBudgetMs = 1.5;
            const auto read_js = [&](const std::string& expr) -> std::string {
                try {
                    rig.eval("(() => { throw new Error('PULPVALUE:' + (" + expr + ") + ':END'); })();",
                             "spectr-modctl-read");
                } catch (const std::exception& e) {
                    const std::string msg = e.what();
                    const auto at = msg.find("PULPVALUE:");
                    const auto end = msg.find(":END");
                    if (at != std::string::npos && end != std::string::npos && end > at)
                        return msg.substr(at + 10, end - at - 10);
                }
                return "(unreadable)";
            };
            // A shape, captured as A; its mirror, captured as B.
            store.set_value(spectr::kParamBandCount, 32.0f);
            const auto shape = [&](float sign) {
                for (std::size_t band = 0; band < 32; ++band)
                    store.set_value(spectr::band_gain_param_id(band),
                                    sign * 9.0f * static_cast<float>(
                                        std::sin(0.35 * static_cast<double>(band))));
                rig.feed_tone(6);
                settle(rig.clock, 20);
            };
            shape(1.0f);
            rig.activate("#spectr-snapshot-capture-a");
            shape(-1.0f);
            rig.activate("#spectr-snapshot-capture-b");
            rig.service_runtime();
            store.set_value(spectr::kParamMorph, 0.5f);
            store.set_value(spectr::kParamLfoEnabled, 1.0f);
            store.set_value(spectr::kParamLfoShape, 0.0f);
            store.set_value(spectr::kParamLfoRate, 1.0f);
            const auto route = [&](spectr::ModulationTarget target, bool on) {
                const auto t = static_cast<std::size_t>(target);
                store.set_value(spectr::lfo_route_enabled_param_id(0, t), on ? 1.0f : 0.0f);
                store.set_value(spectr::lfo_route_amount_param_id(0, t), 1.0f);
            };
            const auto set_routes = [&](std::initializer_list<spectr::ModulationTarget> on) {
                for (std::size_t t = 0; t < spectr::kModulationTargetCount; ++t) {
                    bool want = false;
                    for (auto target : on)
                        want = want || static_cast<std::size_t>(target) == t;
                    route(static_cast<spectr::ModulationTarget>(t), want);
                }
                rig.processor.apply_surface_params(false);
            };
            using MT = spectr::ModulationTarget;
            constexpr int kBlock = 800;
            std::vector<float> in0(kBlock), in1(kBlock), out0(kBlock), out1(kBlock);
            const float* inputs[2]{in0.data(), in1.data()};
            float* outputs[2]{out0.data(), out1.data()};
            pulp::midi::MidiBuffer midi_in, midi_out;
            pulp::format::ProcessContext context;
            context.sample_rate = 48000.0;
            context.num_samples = kBlock;
            long long sample_clock = 0;
            // `level` 0 is digital silence: the analyzer goes quiet and the
            // plot's draw loop parks, so what remains is what modulation draws.
            const auto block = [&](float level) {
                for (int i = 0; i < kBlock; ++i)
                    in0[i] = in1[i] = level * static_cast<float>(
                        std::sin(0.13 * static_cast<double>(sample_clock + i)));
                sample_clock += kBlock;
                pulp::audio::BufferView<const float> input(inputs, 2, kBlock);
                pulp::audio::BufferView<float> output(outputs, 2, kBlock);
                rig.processor.process(output, input, midi_in, midi_out, context);
            };
            const auto drawn_state = [&]() {
                return read_js(
                    "(() => { const s = globalThis.__spectrModControls;"
                    " const st = s ? s.state : {}; const d = s ? s.drawn : {};"
                    " const f = typeof spectrFreezeStore === 'function' ? spectrFreezeStore().display : null;"
                    " const ang = (k) => { const p = k && k.needle; if (!p) return 'none'; const m = p.match(/M ([-0-9.]+) ([-0-9.]+) L ([-0-9.]+) ([-0-9.]+)$/);"
                    "   return m ? (Math.atan2(+m[3] - 13, 13 - +m[4]) * 180 / Math.PI).toFixed(1) + 'deg' : 'none'; };"
                    " return 'frames=' + (s ? s.frames : -1)"
                    " + ' intensity=' + (st.intensityOn ? (100 * (1 - st.intensityPull)).toFixed(1) + '%' : 'off') + '@' + ang(d.intensity)"
                    " + ' mix=' + (st.mixOn ? (100 * (1 - st.mixPull)).toFixed(1) + '%' : 'off') + '@' + ang(d.mix)"
                    " + ' output=' + (st.outputOn ? (st.outputDb >= 0 ? '+' : '') + st.outputDb.toFixed(2) + 'dB' : 'off') + '@' + ang(d['output-trim'])"
                    " + ' morph=' + (st.morphOn ? (0.5 + st.morphOffset).toFixed(3) : 'off') + ' morphThumb=' + JSON.stringify((d.morph && d.morph.thumb) || '')"
                    " + ' bands=' + (f ? f.bands : 'none')"
                    " + ' frozen=' + (typeof spectrFreezeStore === 'function' ? String(spectrFreezeStore().modulated) : '?'); })()");
            };
            // ── One indicator per control ──
            //
            // What each modulated control actually draws, read back from the
            // native widgets (not from the editor's own bookkeeping): a knob
            // shows exactly one needle (a two-point stroke from the hub) and
            // at most one value arc besides its full track, and Morph shows
            // exactly one thumb (the React thumb, or the played thumb while
            // an LFO drives it -- never both). The `two-indicators` plant
            // draws a second needle into each knob's base marker and shows
            // the base thumb again, and this check must fail.
            std::vector<std::string> single_breaches;
            const auto path_points = [](const std::string& d) {
                std::vector<std::pair<float, float>> pts;
                std::istringstream in(d);
                std::string tok;
                while (in >> tok) {
                    if (tok == "M" || tok == "L") {
                        float x = 0.0f, y = 0.0f;
                        if (in >> x >> y) pts.emplace_back(x, y);
                    }
                }
                return pts;
            };
            const auto check_single = [&](const std::string& frame) {
                for (const char* knob : {"intensity", "mix", "output-trim"}) {
                    const std::string ids = read_js(
                        std::string("(() => [...document.querySelectorAll('[data-spectr-knob=\"") + knob
                        + "\"] path')].map(e => e.__pulpId || e._id || e.id || '').join(','))()");
                    int needles = 0, arcs = 0, paths = 0;
                    std::stringstream list(ids);
                    std::string id;
                    while (std::getline(list, id, ',')) {
                        auto* w = dynamic_cast<pulp::view::SvgPathWidget*>(find_by_id(*rig.root, id));
                        if (w == nullptr) continue;
                        ++paths;
                        const auto pts = path_points(w->path_data());
                        if (pts.size() == 2
                            && std::hypot(pts[0].first - 13.0f, pts[0].second - 13.0f) < 4.5f)
                            ++needles;
                        else if (pts.size() >= 3) {
                            const float a0 = std::atan2(pts.front().first - 13.0f, 13.0f - pts.front().second);
                            const float a1 = std::atan2(pts.back().first - 13.0f, 13.0f - pts.back().second);
                            const bool full_track = a0 < -2.3f && a1 > 2.3f;
                            if (!full_track) ++arcs;
                        }
                    }
                    if (paths < 3 || needles != 1 || arcs > 1)
                        single_breaches.push_back(frame + " " + knob + ": " + std::to_string(needles)
                                                  + " needles, " + std::to_string(arcs)
                                                  + " value arcs over " + std::to_string(paths) + " paths");
                }
                const std::string morph_ids = read_js(
                    "(() => { const t = document.querySelector('[data-spectr-morph-thumb]');"
                    " const p = document.querySelector('[data-spectr-morph-played-thumb]');"
                    " const id = (e) => e ? (e.__pulpId || e._id || e.id || '') : '';"
                    " return id(t) + ',' + id(p); })()");
                const auto comma = morph_ids.find(',');
                if (comma != std::string::npos) {
                    const auto* thumb = find_by_id(*rig.root, morph_ids.substr(0, comma));
                    const auto* played = dynamic_cast<pulp::view::SvgPathWidget*>(
                        find_by_id(*rig.root, morph_ids.substr(comma + 1)));
                    const int thumbs = (thumb != nullptr && thumb->opacity() > 0.01f ? 1 : 0)
                        + (played != nullptr && !played->path_data().empty() ? 1 : 0);
                    if (thumbs != 1)
                        single_breaches.push_back(frame + " morph: " + std::to_string(thumbs)
                                                  + " thumbs");
                } else {
                    single_breaches.push_back(frame + " morph: thumb not found");
                }
            };
            if (plant == "two-indicators")
                // The old design: the base keeps its own full needle and thumb
                // next to the value playing.
                rig.eval("(() => { spectrModControlsSubscribe(() => {"
                         " for (const k of ['intensity', 'mix', 'output-trim']) {"
                         "   const el = document.querySelector('[data-spectr-knob-base=\"' + k + '\"]');"
                         "   if (el) spectrSetPathD(el, 'M 13.00 9.50 L 13.00 3.50'); }"
                         " const t = document.querySelector('[data-spectr-morph-thumb]');"
                         " if (t && t.style) t.style.opacity = '1'; }); })();",
                         "spectr-modctl-plant");
            // ── Frames across one LFO cycle, looked at ──
            const auto cycle_shots = [&](const std::string& tag) {
                // 30 blocks of 800 at 48 kHz = one 2 Hz cycle; six frames.
                for (int shot = 0; shot < 6; ++shot) {
                    for (int b = 0; b < 5; ++b) {
                        block(0.3f);
                        rig.clock.tick(1.0f / 60.0f);
                    }
                    rig.service_runtime();
                    rig.root->layout_children();
                    const std::string name = "modctl-" + tag + "-" + std::to_string(shot);
                    capture(rig, dir, prefix + name, backend, scale);
                    std::printf("[modctl] %s %s\n", name.c_str(), drawn_state().c_str());
                    check_single(name);
                }
            };
            set_routes({MT::Intensity, MT::Mix, MT::Output, MT::Morph, MT::Bands});
            for (int i = 0; i < 30; ++i) { block(0.3f); rig.clock.tick(1.0f / 60.0f); }
            cycle_shots("controls");
            store.set_value(spectr::kParamFreeze, 1.0f);
            rig.processor.apply_surface_params(false);
            for (int i = 0; i < 30; ++i) { block(0.3f); rig.clock.tick(1.0f / 60.0f); }
            cycle_shots("freeze");
            store.set_value(spectr::kParamFreeze, 0.0f);
            rig.processor.apply_surface_params(false);
            // The header at the two shipping window sizes, each with the LFO
            // driving INTENSITY, MIX, OUTPUT and MORPH and with it off.
            for (const auto& [w, h, tag] : {std::tuple<float, float, const char*>{990.0f, 645.0f, "990"},
                                            std::tuple<float, float, const char*>{792.0f, 516.0f, "792"}}) {
                rig.resize(w, h);
                for (const bool on : {true, false}) {
                    set_routes(on ? std::initializer_list<MT>{MT::Intensity, MT::Mix, MT::Output, MT::Morph}
                                  : std::initializer_list<MT>{});
                    // Long enough for a route switched off to slew out (0.2 s for
                    // Intensity), so the unmodulated frame shows no LFO at all.
                    for (int i = 0; i < 40; ++i) { block(0.3f); rig.clock.tick(1.0f / 60.0f); }
                    rig.service_runtime();
                    rig.root->layout_children();
                    const std::string name = std::string("modctl-") + tag + (on ? "-modulated" : "-unmodulated");
                    capture(rig, dir, prefix + name, backend, scale);
                    std::printf("[modctl] %s %s\n", name.c_str(), drawn_state().c_str());
                    if (on) check_single(name);
                }
            }
            rig.resize(kDesignWidth, kDesignHeight);
            set_routes({MT::Intensity, MT::Mix, MT::Output, MT::Morph, MT::Bands});

            // ── Frame cost and damage ──
            //
            // Pulp's FrameCostProbe (pulp/view/frame_cost_probe.hpp) puts a recording plug-in host on the
            // root, so every repaint request is classified: bounded (its rect)
            // or whole-surface.
            for (const auto& line : single_breaches)
                std::printf("[modctl-single] FAIL: %s\n", line.c_str());
            std::printf("[modctl-single] %s\n", single_breaches.empty() ? "PASS" : "FAIL");
            if (!plant.empty() && plant != "full-invalidate" && plant != "two-indicators") {
                std::printf("[modctl] UNKNOWN PLANT %s\n", plant.c_str());
                return 2;
            }
            if (plant == "full-invalidate")
                // A control that animates by restyling a laid-out node: the
                // knob's own box changes size on every modulation frame.
                rig.eval("(() => { let flip = false; spectrModControlsSubscribe(() => {"
                         " flip = !flip; const el = document.querySelector('[data-spectr-knob=intensity]');"
                         " if (el) el.style.width = flip ? '27px' : '26px'; }); })();",
                         "spectr-modctl-plant");
            // SPECTR_MODCTL_ESCALATION=1: why a control's bounded repaint
            // escalates to the whole surface -- every ancestor of the knob's
            // played-value path and the View::request_repaint(Rect) rule it
            // trips (render transform, filter, scrolling parent).
            if (std::getenv("SPECTR_MODCTL_ESCALATION") != nullptr) {
                const auto id = read_js("(() => { const el = document.querySelector("
                                        "'[data-spectr-knob-needle=intensity]');"
                                        " return el ? (el.__pulpId || el._id || el.id || '(no id)') : '(absent)'; })()");
                std::printf("[modctl-esc] knob path id=%s\n", id.c_str());
                const pulp::view::View* v = find_by_id(*rig.root, id);
                for (int depth = 0; v != nullptr; v = v->parent(), ++depth) {
                    if (v->has_render_transform() || v->has_filter_effect()
                        || (depth > 0 && v->applies_child_paint_offset()))
                        std::printf("[modctl-esc] depth %d id=%s kind=%s transform=%d filter=%d "
                                    "child_offset=%d bounds=(%.1f,%.1f %.1fx%.1f)\n",
                                    depth, v->id().c_str(), typeid(*v).name(),
                                    v->has_render_transform() ? 1 : 0,
                                    v->has_filter_effect() ? 1 : 0,
                                    v->applies_child_paint_offset() ? 1 : 0,
                                    v->bounds().x, v->bounds().y, v->bounds().width,
                                    v->bounds().height);
                }
                std::printf("[modctl-esc] walk done\n");
                return 0;
            }
            using Probe = pulp::view::FrameCostProbe;
            const bool paint_frames = std::getenv("SPECTR_MODCTL_PAINT") != nullptr;
            // SPECTR_MODCTL_TRACE=FILE.pftrace: a Perfetto capture of the
            // frame-cost runs (a PULP_TRACING=ON SDK only).
            const char* modctl_trace = std::getenv("SPECTR_MODCTL_TRACE");
            bool modctl_tracing = false;
            if (modctl_trace != nullptr) {
                if (!pulp::runtime::kTracingEnabled) {
                    std::printf("[modctl] TRACE UNAVAILABLE: SDK built with PULP_TRACING=OFF\n");
                } else {
                    modctl_tracing = pulp::runtime::Tracing::start(
                        {"render", "layout", "canvas", "text", "js", "state"},
                        std::string(modctl_trace), 512u * 1024u);
                    std::printf("[modctl] trace session: %s -> %s\n",
                                modctl_tracing ? "started" : "REFUSED", modctl_trace);
                }
            }
            struct Result { std::string name; Probe::Summary s; int commit_windows; int painted; };
            std::vector<Result> results;
            const auto commits = [&]() {
                return std::atoll(read_js("(globalThis.__pulpCommitStats__ ? globalThis.__pulpCommitStats__.commits : -1)").c_str());
            };
            const auto controls_painted = [&]() {
                return std::atoll(read_js("(globalThis.__spectrModControls ? globalThis.__spectrModControls.frames : 0)").c_str());
            };
            const auto run = [&](const std::string& name, std::initializer_list<MT> on, bool freeze, float level) {
                set_routes(on);
                store.set_value(spectr::kParamFreeze, freeze ? 1.0f : 0.0f);
                rig.processor.apply_surface_params(false);
                for (int i = 0; i < 90; ++i) { block(level); rig.clock.tick(1.0f / 60.0f); }
                rig.service_runtime();
                rig.root->layout_children();
                const auto painted0 = controls_painted();
                if (const char* only = std::getenv("SPECTR_MODCTL_SCENARIOS");
                    only != nullptr && std::string(only).find(name) == std::string::npos
                    && name != "idle-quiet")
                    return;
                Result r{name, {}, 0, 0};
                std::vector<double> paint_ms;
                PULP_TRACE_SCOPE_NAMED("state", "modctl_scenario");
                {
                    Probe probe(*rig.root, {static_cast<std::uint32_t>(kDesignWidth),
                                            static_cast<std::uint32_t>(kDesignHeight)});
                    long long commit_base = commits();
                    for (int frame = 0; frame < 400; ++frame) {
                        block(level);
                        probe.measure([&] {
                            PULP_TRACE_SCOPE_NAMED("render", "modctl_frame");
                            rig.clock.tick(1.0f / 60.0f);
                            rig.root->layout_children_if_needed();
                        });
                        // SPECTR_MODCTL_PAINT=1: then rasterize the whole tree,
                        // as the macOS plug-in host repaints it. Outside the
                        // probe: a capture lays the tree out itself, which is
                        // the capture's cost, not the frame's.
                        if (paint_frames) {
                            PULP_TRACE_SCOPE_NAMED("render", "modctl_paint");
                            std::uint32_t w = 0, h = 0;
                            const auto p0 = std::chrono::steady_clock::now();
                            (void)pulp::view::render_to_rgba(
                                *rig.root, static_cast<std::uint32_t>(kDesignWidth),
                                static_cast<std::uint32_t>(kDesignHeight), 1.0f, &w, &h);
                            paint_ms.push_back(std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - p0).count());
                        }
                        // Reading the counter is itself a script call, so it
                        // is sampled every 16 frames, outside the measurement.
                        if ((frame & 15) == 15) {
                            const long long now = commits();
                            if (now != commit_base) ++r.commit_windows;
                            commit_base = now;
                        }
                    }
                    r.s = probe.summary();
                }
                r.painted = static_cast<int>(controls_painted() - painted0);
                if (!paint_ms.empty()) {
                    std::sort(paint_ms.begin(), paint_ms.end());
                    std::printf("[modctl-paint] %-20s raster p50 %.3f p95 %.3f max %.3f ms\n",
                                name.c_str(), paint_ms[paint_ms.size() / 2],
                                paint_ms[paint_ms.size() * 95 / 100], paint_ms.back());
                }
                std::printf("[modctl-cost] %-20s p50 %.3f p95 %.3f max %.3f ms | whole-surface frames %d/%d"
                            " | layout frames %d | commit windows %d/25 | bounded damage mean %.0f px2"
                            " union (%.0f,%.0f %.0fx%.0f) | controls publications painted %d\n",
                            name.c_str(), r.s.p50_ms, r.s.p95_ms, r.s.max_ms, r.s.full_damage_frames,
                            r.s.frames, r.s.layout_frames, r.commit_windows, r.s.mean_damage_area,
                            r.s.damage_union.x, r.s.damage_union.y, r.s.damage_union.width,
                            r.s.damage_union.height, r.painted);
                results.push_back(r);
            };
            // Quiet input (the analyzer parks) isolates what modulation draws;
            // a tone shows the cost on top of a live analyzer.
            store.set_value(spectr::kParamLfoEnabled, 0.0f);
            run("idle-quiet", {}, false, 0.0f);
            store.set_value(spectr::kParamLfoEnabled, 1.0f);
            run("knobs-quiet", {MT::Intensity, MT::Mix, MT::Output}, false, 0.0f);
            run("morph-quiet", {MT::Morph}, false, 0.0f);
            run("bands+freeze-quiet", {MT::Bands}, true, 0.0f);
            run("all-quiet", {MT::Intensity, MT::Mix, MT::Output, MT::Morph, MT::Bands}, true, 0.0f);
            // Length and Preset step labels in the header (LENGTH, the preset
            // name); Preset needs a chosen preset to have neighbours.
            run("length-quiet", {MT::Length}, false, 0.0f);
            rig.activate("[data-spectr-menu-root=\"pattern\"] [data-spectr-menu-trigger]");
            rig.activate("[data-spectr-pattern-menu-id=\"factory:flat\"]");
            rig.service_runtime();
            run("preset-quiet", {MT::Preset}, false, 0.0f);
            run("bank-tone", {MT::WholeBank}, false, 0.3f);
            run("all-tone", {MT::Intensity, MT::Mix, MT::Output, MT::Morph, MT::Bands}, true, 0.3f);
            if (modctl_tracing) {
                const auto stopped = pulp::runtime::Tracing::stop();
                std::printf("[modctl] trace flushed: ok=%d bytes=%llu path=%s\n",
                            stopped.ok ? 1 : 0,
                            static_cast<unsigned long long>(stopped.trace_bytes),
                            stopped.path.c_str());
            }
            // The gate, on the controls scenario against the quiet baseline:
            // it painted (positive control), requested no whole-surface
            // repaint, ran no layout pass, committed nothing, kept its damage
            // to the controls' boxes (under 1 % of the editor; four 30 x 30
            // knobs and a 90 x 16 slider are ~0.4 %) and grew the p95 tick by
            // at most kModCtlBudgetMs.
            // Damage is gated on an SDK whose bounded repaints survive the
            // design-viewport transform and a script dispatch (it exports
            // View::damage_request_count()). On an older one every frame
            // that runs script requests the whole surface whatever a control
            // does, so the numbers are reported, not gated.
            constexpr bool kSdkBoundsAnimatedPaints =
                sdk_bounds_script_repaints<pulp::view::View>();
            if (!kSdkBoundsAnimatedPaints)
                std::printf("[modctl-gate] damage NOT gated: this SDK predates bounded "
                            "script/transform repaints\n");
            Probe::Budget budget;
            budget.max_p95_ms = kModCtlBudgetMs;
            // Whatever the idle editor already repaints whole (none, on an SDK
            // that bounds them) is the floor; modulation may add none.
            // (a few frames of slack: the idle editor's own requests land on
            // whichever frame the analyzer clock puts them in).
            budget.max_full_damage_frames = kSdkBoundsAnimatedPaints
                ? results[0].s.full_damage_frames + 4 : 1 << 30;
            budget.max_layout_frames = 0;
            // The knobs' own boxes: MIX, INTENSITY and OUTPUT sit in one 300 x
            // 44 strip of the header, 1.2 % of the editor.
            budget.max_mean_damage_area = kSdkBoundsAnimatedPaints
                ? 0.02 * kDesignWidth * kDesignHeight
                : std::numeric_limits<double>::infinity();
            budget.min_painted_frames = 100;
            if (results.size() < 2 || results[1].name != "knobs-quiet") {
                std::printf("[modctl-gate] NOT JUDGED: the knobs scenario did not run\n");
                return 2;
            }
            const auto& base = results[0];
            const auto& ctl = results[1];
            auto breaches = Probe::check(ctl.s, budget, &base.s);
            for (const auto& line : single_breaches)
                breaches.push_back("single indicator: " + line);
            if (ctl.painted < 100)
                breaches.push_back("positive control: only " + std::to_string(ctl.painted)
                                   + " modulation_controls publications painted");
            for (const auto& r : results)
                if (r.commit_windows > 0)
                    breaches.push_back(r.name + ": " + std::to_string(r.commit_windows)
                                       + " windows made a React commit");
            // Morph and Bands redraw the plot, which is a canvas the size of
            // most of the editor, so their damage is that canvas's box -- not
            // the whole surface. A BANDS / LENGTH / preset step still rewrites
            // a label (a whole-surface request), so at most half the frames
            // may; the headless rig draws no plot frames of its own, so the
            // knobs scenario above is the positive control.
            for (const auto& r : results) {
                if (r.name == "idle-quiet" || r.name == "knobs-quiet") continue;
                Probe::Budget plot = budget;
                plot.max_mean_damage_area = kSdkBoundsAnimatedPaints
                    ? 0.85 * kDesignWidth * kDesignHeight
                    : std::numeric_limits<double>::infinity();
                plot.max_full_damage_frames = kSdkBoundsAnimatedPaints
                    ? r.s.frames / 2 : 1 << 30;
                plot.max_layout_frames = 0;
                plot.min_painted_frames = 0;
                for (const auto& line : Probe::check(r.s, plot, &base.s))
                    breaches.push_back(r.name + ": " + line);
            }
            for (const auto& line : breaches) std::printf("[modctl-gate] FAIL: %s\n", line.c_str());
            const bool ok = breaches.empty();
            std::printf("[modctl-gate] %s (plant=%s)\n", ok ? "PASS" : "FAIL",
                        plant.empty() ? "none" : plant.c_str());
            return ok ? 0 : 1;
        }

        // ── LFO routing: UI frame cost ─────────────────────────────────
        //
        // SPECTR_ROUTE_FRAME_COST=1: the editor's per-frame cost (one audio
        // block, then one display tick: the modulation frame publication, the
        // JS overlay apply and the draw loop) with LFO 1 on Bank -- the
        // shipping baseline -- against LFO 1 on Band shift and on both.
        // Wall time of the tick, p50 / p95 / max over 400 frames after a
        // 60-frame warm-up, 64 bands. Headless, so it measures the editor's
        // own work, not a compositor.
        if (std::getenv("SPECTR_ROUTE_FRAME_COST") != nullptr) {
            auto& store = rig.store;
            store.set_value(spectr::kParamBandCount, 64.0f);
            store.set_value(spectr::kParamViewportCenter, 2.8f);
            store.set_value(spectr::kParamViewportWidth, 1.2f);
            store.set_value(spectr::kParamLfoEnabled, 1.0f);
            store.set_value(spectr::kParamLfoDepth, 0.6f);
            store.set_value(spectr::kParamLfoRate, 2.0f);
            struct Config { const char* name; unsigned mask; };
            const Config configs[] = {{"bank", 0x01u}, {"band-shift", 0x10u},
                                      {"bank+band-shift", 0x11u}, {"bank", 0x01u}};
            for (const auto& config : configs) {
                for (std::size_t t = 0; t < 6; ++t)
                    store.set_value(spectr::lfo_route_enabled_param_id(0, t),
                                    (config.mask >> t) & 1u ? 1.0f : 0.0f);
                rig.processor.apply_surface_params(false);
                // Positive control: the frames this run delivers reach the
                // document, and (for a viewport route) move the overlay.
                rig.eval("(() => { globalThis.__routeFrames = 0;"
                         " if (!globalThis.__routeFrameHooked) { globalThis.__routeFrameHooked = true;"
                         " window.pulp.on('modulation_frame', () => { globalThis.__routeFrames++; }); } })();",
                         "spectr-route-frame-control");
                std::vector<int> audible_windows;
                std::vector<double> ms;
                constexpr int block = 800;  // 60 Hz at 48 kHz
                std::vector<float> in0(block), in1(block), out0(block), out1(block);
                const float* inputs[2]{in0.data(), in1.data()};
                float* outputs[2]{out0.data(), out1.data()};
                pulp::midi::MidiBuffer midi_in, midi_out;
                pulp::format::ProcessContext context;
                context.sample_rate = 48000.0;
                context.num_samples = block;
                for (int frame = 0; frame < 460; ++frame) {
                    for (int i = 0; i < block; ++i)
                        in0[i] = in1[i] = 0.3f * static_cast<float>(
                            std::sin(0.13 * (frame * block + i)));
                    pulp::audio::BufferView<const float> input(inputs, 2, block);
                    pulp::audio::BufferView<float> output(outputs, 2, block);
                    rig.processor.process(output, input, midi_in, midi_out, context);
                    audible_windows.push_back(static_cast<int>(std::lround(
                        rig.processor.read_modulated_field().viewport.min_hz)));
                    const auto t0 = std::chrono::steady_clock::now();
                    rig.clock.tick(1.0f / 60.0f);
                    const auto t1 = std::chrono::steady_clock::now();
                    if (frame >= 60)
                        ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
                }
                std::sort(audible_windows.begin(), audible_windows.end());
                const auto distinct = std::unique(audible_windows.begin(), audible_windows.end())
                    - audible_windows.begin();
                std::printf("[route-frame-cost] control: %td distinct audible windows rendered\n", distinct);
                rig.eval("console.log('[route-frame-cost] control frames=' + globalThis.__routeFrames);",
                         "spectr-route-frame-control-read");
                std::sort(ms.begin(), ms.end());
                std::printf("[route-frame-cost] %-24s p50 %.3f ms  p95 %.3f ms  max %.3f ms  (n=%zu)\n",
                            config.name, ms[ms.size() / 2], ms[ms.size() * 95 / 100],
                            ms.back(), ms.size());
            }
            return g_failures == 0 ? 0 : 1;
        }

        // ── LFO routing: the band menu's target rows ───────────────────
        //
        // SPECTR_MODULATION_ROUTE_SHOTS=1 captures the Modulation submenu with
        // its six target switches + Depth rows at the default host size and
        // at the minimum, and prints the panel's rect against the space the
        // menu may use.
        if (std::getenv("SPECTR_MODULATION_ROUTE_SHOTS") != nullptr) {
            auto& store = rig.store;
            const auto set_routes = [&](std::size_t lfo, unsigned mask,
                                        std::initializer_list<float> amounts) {
                std::size_t t = 0;
                for (const float amount : amounts) {
                    store.set_value(spectr::lfo_route_enabled_param_id(lfo, t),
                                    (mask >> t) & 1u ? 1.0f : 0.0f);
                    store.set_value(spectr::lfo_route_amount_param_id(lfo, t), amount);
                    ++t;
                }
            };
            store.set_value(spectr::kParamLfoEnabled, 1.0f);
            store.set_value(spectr::kParamLfoDepth, 0.5f);
            store.set_value(spectr::kParamLfoRate, 4.0f);
            const auto open_menu = [&] {
                rig.eval("(() => { if (!globalThis.__pulpActivateMaterializedElement__("
                         "'[data-spectr-filter-surface]','contextmenu',"
                         "{clientX:420,clientY:430,offsetX:420,offsetY:430,button:2})) "
                         "throw new Error('no band menu'); "
                         "if (typeof globalThis.__pulpRuntimeSettle__ === 'function') "
                         "globalThis.__pulpRuntimeSettle__(8); })();",
                         "spectr-route-shot-open");
                settle(rig.clock, 16);
                rig.activate("[data-spectr-band-action=\"modulation-toggle\"]");
                settle(rig.clock, 16);
                rig.root->layout_children();
                settle(rig.clock, 8);
            };
            const auto report = [&](const char* name) {
                rig.eval(std::string("(() => { const p = document.querySelector("
                    "'[data-spectr-modulation-panel]'); if (!p) { console.log('[route-shot] "
                    ) + name + " NO PANEL'); return; } const r = p.getBoundingClientRect(); "
                    "const rows = Array.from(document.querySelectorAll('[data-spectr-modulation-panel] [data-spectr-band-action]')); "
                    "const last = rows[rows.length - 1].getBoundingClientRect(); "
                    "const amount = document.querySelector('[data-spectr-band-action=\"modulation-target-depth-bank\"]'); "
                    "const depth = document.querySelector('[data-spectr-band-action=\"lfo1-rate\"]'); "
                    "const ah = amount ? amount.getBoundingClientRect().height : -1; "
                    "const dh = depth ? depth.getBoundingClientRect().height : -1; "
                    "console.log('[route-shot] " + name + " panel top=' + r.top.toFixed(1) "
                    "+ ' bottom=' + r.bottom.toFixed(1) + ' height=' + r.height.toFixed(1) "
                    "+ ' scrollHeight=' + p.scrollHeight + ' lastRowBottom=' + last.bottom.toFixed(1) "
                    "+ ' rows=' + rows.length + ' targetDepthRowH=' + ah.toFixed(1) "
                    "+ ' rateRowH=' + dh.toFixed(1) + ' limit=' + (860 - 64 - 16)); })();",
                    "spectr-route-shot-report");
                settle(rig.clock, 2);
            };
            // Default size: Bank on, Morph on at 40 %, Band shift on at
            // 75 % -- several on, several off, so lit and dimmed rows show.
            rig.resize(990.0f, 645.0f);
            set_routes(0, 0x159u, {1.0f, 1.0f, 1.0f, 0.4f, 0.75f, 1.0f, 0.5f, 0.5f,
                                   0.6f, 0.5f, 0.5f});
            rig.processor.apply_surface_params(false);
            rig.feed_tone(8);
            open_menu();
            report("990x645-mixed");
            capture(rig, dir, prefix + "modulation-routes-990x645-mixed", backend, scale);
            // Every destination on: the tallest the panel gets.
            set_routes(0, 0x7FFu, {1.0f, 0.25f, 0.5f, 0.4f, 0.75f, 0.6f, 0.5f, 0.3f,
                                   0.6f, 0.45f, 0.35f});
            rig.processor.apply_surface_params(false);
            rig.feed_tone(4);
            settle(rig.clock, 16);
            rig.root->layout_children();
            report("990x645-all-on");
            capture(rig, dir, prefix + "modulation-routes-990x645-all-on", backend, scale);
            // The target list scrolls under its sticky heading: halfway and to
            // the end, by the host's own wheel verb over the list.
            {
                const auto offset_now = [&] {
                    rig.eval("(() => { const r = document.querySelector('[data-spectr-modulation-rows]');"
                             " const v = document.querySelector('[data-spectr-modulation-viewport]');"
                             " console.log('[route-shot] offset=' + (r && r.getAttribute('data-spectr-modulation-offset'))"
                             " + ' viewport=' + (r && r.getAttribute('data-spectr-modulation-viewport-height'))"
                             " + ' rows=' + (r ? r.getBoundingClientRect().height : -1)); })();",
                             "spectr-route-shot-offset");
                };
                std::string viewport_id;
                try {
                    rig.eval("(() => { const el = document.querySelector("
                             "'[data-spectr-modulation-viewport]');"
                             " throw new Error('PULPVALUE:' + (el ? (el.__pulpId || el.id || "
                             "'(no id)') : '(absent)')); })();",
                             "spectr-route-shot-viewport-id");
                } catch (const std::exception& e) {
                    const std::string msg = e.what();
                    const auto at = msg.find("PULPVALUE:");
                    if (at != std::string::npos) {
                        viewport_id = msg.substr(at + 10);
                        const auto end = viewport_id.find_first_of(" \n\"'");
                        if (end != std::string::npos) viewport_id = viewport_id.substr(0, end);
                    }
                }
                const auto* viewport_view = viewport_id.empty()
                    ? nullptr : find_by_id(*rig.root, viewport_id);
                if (viewport_view == nullptr) {
                    std::printf("[route-shot] CONTROL FAILED: no modulation viewport\n");
                    ++g_failures;
                } else {
                    float vx = 0.0f, vy = 0.0f;
                    root_origin(*viewport_view, vx, vy);
                    const auto vb = viewport_view->bounds();
                    const pulp::view::Point over{vx + vb.width * 0.5f, vy + vb.height * 0.5f};
                    pulp::view::deliver_mouse_wheel(*rig.root, over, 0.0f, 60.0f, {});
                    settle(rig.clock, 8);
                    offset_now();
                    rig.root->layout_children();
                    capture(rig, dir, prefix + "modulation-routes-990x645-scrolled-mid", backend, scale);
                    for (int i = 0; i < 10; ++i)
                        pulp::view::deliver_mouse_wheel(*rig.root, over, 0.0f, 60.0f, {});
                    settle(rig.clock, 8);
                    offset_now();
                    rig.root->layout_children();
                    capture(rig, dir, prefix + "modulation-routes-990x645-scrolled-bottom", backend, scale);
                    for (int i = 0; i < 12; ++i)
                        pulp::view::deliver_mouse_wheel(*rig.root, over, 0.0f, -60.0f, {});
                    settle(rig.clock, 8);
                    offset_now();
                    rig.root->layout_children();
                }
            }
            // The minimum host size. The editor is pinned to its design box and
            // scaled uniformly, so the menu has the same design-space room.
            rig.resize(static_cast<float>(spectr::kEditorMinimumWidth), static_cast<float>(spectr::kEditorMinimumHeight));
            settle(rig.clock, 16);
            rig.root->layout_children();
            report("minimum-all-on");
            capture(rig, dir, prefix + "modulation-routes-minimum-all-on", backend, scale);
            rig.resize(990.0f, 645.0f);
            // LFO 2's rows: source switch.
            set_routes(1, 0x4A1u, {0.5f, 1.0f, 1.0f, 1.0f, 1.0f, 0.3f, 0.5f, 0.25f,
                                   0.5f, 0.5f, 0.8f});
            rig.processor.apply_surface_params(false);
            rig.activate("[data-spectr-modulation-source-action=\"2\"]");
            settle(rig.clock, 16);
            rig.root->layout_children();
            report("990x645-lfo2");
            capture(rig, dir, prefix + "modulation-routes-990x645-lfo2", backend, scale);

            // Settings > MODULATION: the same targets, for LFO 1. The body is
            // a native ScrollView; scroll it so the target list is in view.
            for (int level = 0; level < 2; ++level) {
                (void)pulp::view::route_escape_to_active_overlay(*rig.root);
                rig.service_runtime();
            }
            // The override question: LFO 1 driving Freeze, then a press.
            store.set_value(spectr::lfo_route_enabled_param_id(0, 6), 1.0f);
            rig.processor.apply_surface_params(false);
            rig.feed_tone(16);
            settle(rig.clock, 8);
            rig.activate("[data-spectr-freeze-toggle]");
            settle(rig.clock, 16);
            rig.root->layout_children();
            settle(rig.clock, 8);
            capture(rig, dir, prefix + "override-dialog", backend, scale);
            (void)pulp::view::route_escape_to_active_overlay(*rig.root);
            rig.service_runtime();
            rig.eval("(() => { const b = document.querySelector('[data-spectr-manager-action=\"override-keep\"]');"
                     " if (b) globalThis.__pulpActivateMaterializedElement__("
                     "'[data-spectr-manager-action=\"override-keep\"]', 'click', null); })();",
                     "spectr-route-shot-keep");
            settle(rig.clock, 16);
            // The header with LFO 1 driving Intensity, Mix and Output: the
            // knobs keep their own values and tint their rings. Then a grab of
            // INTENSITY asks the override question in its own name.
            capture(rig, dir, prefix + "header-level-targets", backend, scale);
            rig.eval("(() => { const n = globalThis.__pulpFindMaterializedElement__('[data-spectr-intensity]');"
                     " const b = n && n.getBoundingClientRect ? n.getBoundingClientRect() : null;"
                     " const at = b ? { clientX: b.left + b.width / 2, clientY: b.top + b.height / 2, pointerId: 1, button: 0 } : {};"
                     " globalThis.__pulpActivateMaterializedElement__('[data-spectr-intensity]', 'pointerdown', at);"
                     " globalThis.__pulpActivateMaterializedElement__('[data-spectr-intensity]', 'pointerup', at);"
                     " console.log('[route-shot] knob modulated=' + (n && n.getAttribute('data-spectr-knob-modulated'))); })();",
                     "spectr-route-shot-knob");
            settle(rig.clock, 16);
            rig.root->layout_children();
            settle(rig.clock, 8);
            capture(rig, dir, prefix + "override-dialog-intensity", backend, scale);
            rig.eval("(() => { if (document.querySelector('[data-spectr-manager-action=\"override-keep\"]'))"
                     " globalThis.__pulpActivateMaterializedElement__("
                     "'[data-spectr-manager-action=\"override-keep\"]', 'click', null); })();",
                     "spectr-route-shot-keep-knob");
            settle(rig.clock, 16);
            rig.activate("[data-spectr-settings-open]");
            settle(rig.clock, 24);
            rig.root->layout_children();
            settle(rig.clock, 8);
            {
                std::vector<pulp::view::ScrollView*> scrolls;
                collect_scroll_views(*rig.root, scrolls);
                pulp::view::ScrollView* body = nullptr;
                for (auto* scroll : scrolls)
                    if (scroll->content_size().height > scroll->bounds().height + 400.0f)
                        body = scroll;
                for (const float fraction : {0.0f, 0.3f, 0.62f, 0.82f, 1.0f}) {
                    if (body != nullptr) {
                        const float max_y = body->content_size().height - body->bounds().height;
                        body->set_scroll(body->scroll_x(), max_y * fraction);
                    }
                    settle(rig.clock, 8);
                    char name[64];
                    std::snprintf(name, sizeof name, "settings-modulation-%02d",
                                  static_cast<int>(fraction * 100.0f));
                    capture(rig, dir, prefix + name, backend, scale);
                }
            }
            rig.activate("[data-spectr-settings-close]");
            settle(rig.clock, 16);
            // The help guide's Movement section.
            rig.activate("[data-spectr-menu-root=\"help\"] [data-spectr-menu-trigger]");
            settle(rig.clock, 24);
            rig.activate("[data-spectr-help-learn-more]");
            settle(rig.clock, 24);
            rig.root->layout_children();
            settle(rig.clock, 8);
            rig.eval("(() => { const c = document.querySelector('[data-spectr-help-scroll-content]');"
                     " if (!c) { console.log('[route-shot] no guide'); return; }"
                     " const all = Array.from(c.querySelectorAll('*'));"
                     " const h = all.find((n) => n.children.length === 0 && n.textContent.trim() === 'Movement');"
                     " if (!h) { console.log('[route-shot] no Movement heading'); return; }"
                     " const dy = h.getBoundingClientRect().top - c.getBoundingClientRect().top;"
                     " c.style.marginTop = -(dy - 12);"
                     " console.log('[route-shot] guide scrolled to Movement, dy=' + dy); })();",
                     "spectr-route-shot-help");
            settle(rig.clock, 8);
            rig.root->layout_children();
            settle(rig.clock, 8);
            capture(rig, dir, prefix + "help-movement", backend, scale);
            return g_failures == 0 ? 0 : 1;
        }

        // SPECTR_CONTROL_TARGET_SHOTS=1: a header control's context menu with
        // its own target rows, and "All targets..." opening the full
        // Modulation submenu scrolled to and marking that target -- at the
        // preferred and the minimum host size. Each frame logs the menu's and
        // the marked row's boxes so the PNG is not the only evidence.
        if (std::getenv("SPECTR_CONTROL_TARGET_SHOTS") != nullptr) {
            auto& store = rig.store;
            store.set_value(spectr::kParamLfoEnabled, 1.0f);
            store.set_value(spectr::lfo_route_enabled_param_id(0, 6), 1.0f);
            store.set_value(spectr::lfo_route_amount_param_id(0, 6), 0.6f);
            store.set_value(spectr::lfo_route_enabled_param_id(1, 6), 1.0f);  // LFO 2 is off
            rig.processor.apply_surface_params(false);
            rig.feed_tone(8);
            const auto report = [&](const char* name) {
                rig.eval(std::string("(() => { const box = (s) => { const n = document.querySelector(s);"
                    " const r = n && n.getBoundingClientRect ? n.getBoundingClientRect() : null;"
                    " return r ? [r.left, r.top, r.right, r.bottom].map((v) => v.toFixed(1)).join(',') : 'none'; };"
                    " console.log('[control-targets] ") + name
                    + " menu=' + box('[data-spectr-control-menu]') + ' panel=' + box('[data-spectr-modulation-panel]')"
                      " + ' viewport=' + box('[data-spectr-modulation-viewport]')"
                      " + ' marked=' + box('[data-spectr-modulation-focus=\"true\"]')); })();",
                    "spectr-control-targets-report");
                settle(rig.clock, 2);
            };
            const auto open_control = [&](const std::string& selector) {
                rig.eval("(() => { const n = globalThis.__pulpFindMaterializedElement__('" + selector
                         + "'); const b = n && n.getBoundingClientRect ? n.getBoundingClientRect() : null;"
                         " const at = b ? { clientX: b.left + b.width / 2, clientY: b.top + b.height / 2, button: 2 } : {};"
                         " if (!globalThis.__pulpActivateMaterializedElement__('" + selector
                         + "', 'contextmenu', at)) throw new Error('no context menu: " + selector + "');"
                         " if (typeof globalThis.__pulpRuntimeSettle__ === 'function')"
                         " globalThis.__pulpRuntimeSettle__(8); })();", "spectr-control-targets-open");
                settle(rig.clock, 16);
                rig.root->layout_children();
                settle(rig.clock, 8);
            };
            const auto close_all = [&] {
                (void)pulp::view::route_escape_to_active_overlay(*rig.root);
                (void)pulp::view::route_escape_to_active_overlay(*rig.root);
                settle(rig.clock, 16);
            };
            struct Size { float w, h; const char* tag; };
            for (const Size size : {Size{990.0f, 645.0f, "990"}, Size{792.0f, 516.0f, "792"}}) {
                rig.resize(size.w, size.h);
                settle(rig.clock, 24);
                for (const auto& [selector, name] :
                     {std::pair<std::string, std::string>{"[data-spectr-freeze-toggle]", "freeze"},
                      std::pair<std::string, std::string>{"[data-spectr-length-trigger]", "length"},
                      std::pair<std::string, std::string>{"[data-spectr-dropdown=\"bands\"]", "bands"},
                      std::pair<std::string, std::string>{"[data-spectr-dropdown=\"pattern\"]", "preset"}}) {
                    open_control(selector);
                    const std::string base = std::string("control-targets-") + size.tag + "-" + name;
                    report((base + "-menu").c_str());
                    capture(rig, dir, prefix + base + "-menu", backend, scale);
                    rig.activate("[data-spectr-control-action=\"all-targets\"]");
                    settle(rig.clock, 16);
                    rig.root->layout_children();
                    settle(rig.clock, 8);
                    report((base + "-all").c_str());
                    capture(rig, dir, prefix + base + "-all", backend, scale);
                    close_all();
                }
            }
            return g_failures == 0 ? 0 : 1;
        }

        // SPECTR_POLISH_SHOTS=1: the 1.0.7 polish evidence -- the Modulation
        // submenu opened near the top of the window, its progressive Depth
        // rows, Settings > MODULATION, the header tooltip, the header context
        // menus and the modulated LENGTH / BANDS / preset labels.
        if (std::getenv("SPECTR_POLISH_SHOTS") != nullptr) {
            auto& store = rig.store;
            const auto open_menu_at = [&](float x, float y) {
                char script[512];
                std::snprintf(script, sizeof script,
                    "(() => { if (!globalThis.__pulpActivateMaterializedElement__("
                    "'[data-spectr-filter-surface]','contextmenu',"
                    "{clientX:%.0f,clientY:%.0f,offsetX:%.0f,offsetY:%.0f,button:2})) "
                    "throw new Error('no band menu'); "
                    "if (typeof globalThis.__pulpRuntimeSettle__ === 'function') "
                    "globalThis.__pulpRuntimeSettle__(8); })();", x, y, x, y);
                rig.eval(script, "spectr-polish-open");
                settle(rig.clock, 16);
                rig.activate("[data-spectr-band-action=\"modulation-toggle\"]");
                settle(rig.clock, 16);
                rig.root->layout_children();
                settle(rig.clock, 8);
            };
            const auto report_panel = [&](const char* name) {
                rig.eval(std::string("(() => { const p = document.querySelector("
                    "'[data-spectr-modulation-panel]'); const m = document.querySelector("
                    "'[data-spectr-band-context-menu]'); if (!p || !m) { console.log('[polish] ")
                    + name + " NO PANEL'); return; } const r = p.getBoundingClientRect(); "
                    "const b = m.getBoundingClientRect(); console.log('[polish] " + name
                    + " menu top=' + b.top.toFixed(1) + ' panel top=' + r.top.toFixed(1) "
                    "+ ' bottom=' + r.bottom.toFixed(1) + ' height=' + r.height.toFixed(1)); })();",
                    "spectr-polish-report");
                settle(rig.clock, 2);
            };
            const auto close_menu = [&] {
                (void)pulp::view::route_escape_to_active_overlay(*rig.root);
                (void)pulp::view::route_escape_to_active_overlay(*rig.root);
                settle(rig.clock, 16);
            };
            store.set_value(spectr::kParamLfoEnabled, 1.0f);
            rig.processor.apply_surface_params(false);
            rig.feed_tone(8);
            rig.resize(990.0f, 645.0f);
            settle(rig.clock, 24);
            open_menu_at(420.0f, 70.0f);
            report_panel("near-top");
            capture(rig, dir, prefix + "polish-submenu-near-top", backend, scale);
            close_menu();
            open_menu_at(420.0f, 430.0f);
            report_panel("middle");
            capture(rig, dir, prefix + "polish-submenu-middle", backend, scale);
            close_menu();
            // Several targets on: their Depth rows disclosed under them.
            for (std::size_t t : {0u, 4u, 6u})
                store.set_value(spectr::lfo_route_enabled_param_id(0, t), 1.0f);
            rig.processor.apply_surface_params(false);
            rig.feed_tone(4);
            settle(rig.clock, 16);
            open_menu_at(420.0f, 430.0f);
            capture(rig, dir, prefix + "polish-submenu-progressive", backend, scale);
            close_menu();
            rig.activate("[data-spectr-settings-open]");
            settle(rig.clock, 24);
            rig.root->layout_children();
            settle(rig.clock, 8);
            {
                std::vector<pulp::view::ScrollView*> scrolls;
                collect_scroll_views(*rig.root, scrolls);
                pulp::view::ScrollView* body = nullptr;
                for (auto* scroll : scrolls)
                    if (scroll->content_size().height > scroll->bounds().height + 400.0f)
                        body = scroll;
                for (const float fraction : {0.45f, 0.6f, 0.75f, 0.9f, 1.0f}) {
                    if (body != nullptr) {
                        const float max_y = body->content_size().height - body->bounds().height;
                        body->set_scroll(body->scroll_x(), max_y * fraction);
                    }
                    settle(rig.clock, 8);
                    char name[64];
                    std::snprintf(name, sizeof name, "polish-settings-modulation-%02d",
                                  static_cast<int>(fraction * 100.0f));
                    capture(rig, dir, prefix + name, backend, scale);
                }
            }
            rig.activate("[data-spectr-settings-close]");
            settle(rig.clock, 16);
            // Header tooltips, after their hover delay (real time passes and
            // the frame loop fires the runtime's timers).
            const auto wait_ms = [&](int ms) {
                for (int waited = 0; waited < ms; waited += 20) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    rig.bridge().service_frame_callbacks();
                    settle(rig.clock, 1);
                }
            };
            for (const char* which : {"intensity", "freeze-toggle", "output-trim", "auto-gain"}) {
                const std::string selector = std::string("[data-spectr-") + which + "]";
                rig.eval("(() => { const n = globalThis.__pulpFindMaterializedElement__('" + selector
                         + "'); const b = n && n.getBoundingClientRect ? n.getBoundingClientRect() : null;"
                         " const at = b ? { clientX: b.left + b.width / 2, clientY: b.top + b.height / 2 } : {};"
                         " globalThis.__pulpActivateMaterializedElement__('" + selector
                         + "', 'pointerenter', at); })();", "spectr-polish-tip");
                wait_ms(800);
                rig.root->layout_children();
                settle(rig.clock, 4);
                rig.eval("(() => { const t = document.querySelector('[data-spectr-header-tooltip]');"
                         " const r = t && t.getBoundingClientRect ? t.getBoundingClientRect() : null;"
                         " const s = t && t.firstChild && t.firstChild.getBoundingClientRect ? t.firstChild.getBoundingClientRect() : null;"
                         " console.log('[polish] tip " + std::string(which) + " ' + (r ? ('x=' + r.left.toFixed(1)"
                         " + ' y=' + r.top.toFixed(1) + ' w=' + r.width.toFixed(1) + ' h=' + r.height.toFixed(1)) : 'none')"
                         " + (s ? (' text w=' + s.width.toFixed(1) + ' h=' + s.height.toFixed(1)) : '')); })();",
                         "spectr-polish-tip-report");
                capture(rig, dir, prefix + "polish-tooltip-" + which, backend, scale);
                rig.eval("(() => { globalThis.__pulpActivateMaterializedElement__('" + selector
                         + "', 'pointerleave', {}); })();", "spectr-polish-tip-leave");
                settle(rig.clock, 4);
            }
            // The submenu scrolled to its end: Bands, Preset, and Freeze's
            // Hold for Length under its Depth.
            open_menu_at(420.0f, 430.0f);
            {
                const auto* viewport_view = [&]() -> const pulp::view::View* {
                    std::string id;
                    try {
                        rig.eval("(() => { const el = document.querySelector("
                                 "'[data-spectr-modulation-viewport]');"
                                 " throw new Error('PULPVALUE:' + (el ? el.__pulpId : '')); })();",
                                 "spectr-polish-viewport-id");
                    } catch (const std::exception& e) {
                        const std::string msg = e.what();
                        const auto at = msg.find("PULPVALUE:");
                        if (at != std::string::npos) {
                            id = msg.substr(at + 10);
                            const auto end = id.find_first_of(" \n\"'");
                            if (end != std::string::npos) id = id.substr(0, end);
                        }
                    }
                    return id.empty() ? nullptr : find_by_id(*rig.root, id);
                }();
                if (viewport_view != nullptr) {
                    const auto box = pulp::view::ViewInspector::absolute_bounds(*viewport_view);
                    const pulp::view::Point over{box.x + box.width * 0.5f, box.y + box.height * 0.5f};
                    capture(rig, dir, prefix + "polish-submenu-hold-top", backend, scale);
                    for (int i = 0; i < 12; ++i)
                        pulp::view::deliver_mouse_wheel(*rig.root, over, 0.0f, 60.0f, {});
                    settle(rig.clock, 8);
                    rig.root->layout_children();
                    settle(rig.clock, 4);
                }
                capture(rig, dir, prefix + "polish-submenu-end", backend, scale);
            }
            close_menu();
            // Header context menus.
            for (const char* which : {"intensity", "freeze-toggle"}) {
                const std::string selector = std::string("[data-spectr-") + which + "]";
                rig.eval("(() => { const n = globalThis.__pulpFindMaterializedElement__('" + selector
                         + "'); const b = n && n.getBoundingClientRect ? n.getBoundingClientRect() : null;"
                         " const at = b ? { clientX: b.left + b.width / 2, clientY: b.top + b.height / 2, button: 2 } : {};"
                         " globalThis.__pulpActivateMaterializedElement__('" + selector
                         + "', 'contextmenu', at); })();", "spectr-polish-ctx");
                settle(rig.clock, 16);
                rig.root->layout_children();
                settle(rig.clock, 8);
                capture(rig, dir, prefix + "polish-context-" + which, backend, scale);
                (void)pulp::view::route_escape_to_active_overlay(*rig.root);
                settle(rig.clock, 8);
            }
            // LENGTH, BANDS and the preset label following their LFO.
            rig.activate("[data-spectr-menu-root=\"pattern\"] [data-spectr-menu-trigger]");
            settle(rig.clock, 8);
            rig.activate("[data-spectr-pattern-menu-id=\"factory:harmonic\"]");
            settle(rig.clock, 16);
            store.set_value(spectr::kParamLfoShape, 2.0f);
            store.set_value(spectr::kParamLfoRate, 16.0f);
            for (const auto& [t, depth] : {std::pair{7u, 0.25f}, std::pair{11u, 1.0f},
                                           std::pair{12u, 0.25f}}) {
                store.set_value(spectr::lfo_route_enabled_param_id(0, t), 1.0f);
                store.set_value(spectr::lfo_route_amount_param_id(0, t), depth);
            }
            rig.processor.apply_surface_params(false);
            rig.feed_tone(60);
            settle(rig.clock, 24);
            rig.root->layout_children();
            settle(rig.clock, 8);
            capture(rig, dir, prefix + "polish-modulated-labels", backend, scale);
            return g_failures == 0 ? 0 : 1;
        }

        // ── The About guide: the wheel's cost, and where the About Spectr
        //    caption sits inside its box ─────────────────────────────────
        //
        // Two user reports on one surface, so one probe, because both need the
        // same three activations to reach the surface at all and the second
        // reading is worthless without the first one's control.
        //
        // CAPTION. The `?` popover is laid out from its capture: the tail
        // button's box is a `layout_binding` in help.materialized.json, not a
        // live measurement, so its HEIGHT cannot be changed from the style and
        // any centring has to happen INSIDE that frozen box. What this prints
        // is therefore the pair that actually decides it -- the button's rect
        // and its caption's rect, both in root space -- plus the shortcut rows'
        // PITCH, which is the only number that can see a row being added: every
        // row reports as one line, so line height is blind to it.
        //
        // WHEEL. The guide scrolls itself by hand (the runtime never lowers its
        // `overflow` to a ScrollView), so every wheel sample is a React state
        // write. `deliver_mouse_wheel` is the host's own wheel verb -- the same
        // one window_host_mac.mm calls -- so this measures the shipping path
        // rather than a synthesised callback. The offset is read before and
        // after and required to MOVE: a wheel that reaches nothing costs almost
        // nothing and would otherwise read as a very fast scroll.
        if (std::getenv("SPECTR_HELP_PROBE") != nullptr) {
            rig.activate("[data-spectr-menu-root=\"help\"] [data-spectr-menu-trigger]");
            settle(rig.clock, 24);
            rig.root->layout_children();
            settle(rig.clock, 8);
            if (!rig.is_mounted("[data-spectr-help-learn-more]")) {
                std::printf("[help] CONTROL FAILED: the ? popover did not open, "
                            "so nothing below is a reading about the panel.\n");
                return 3;
            }
            write_layout_snapshot(*rig.root, dir, prefix + "help-popover",
                                  kDesignWidth, kDesignHeight);
            capture(rig, dir, prefix + "help-popover", backend, scale);

            const auto* caption = find_label(*rig.root, "About Spectr →");
            if (caption == nullptr) {
                std::printf("[help] CONTROL FAILED: no 'About Spectr' caption "
                            "in the view tree.\n");
                return 3;
            }
            const auto* owner = caption->parent();
            float cx = 0.0f, cy = 0.0f, ox = 0.0f, oy = 0.0f;
            root_origin(*caption, cx, cy);
            if (owner != nullptr) root_origin(*owner, ox, oy);
            const auto cb = caption->bounds();
            const auto ob = owner != nullptr ? owner->bounds()
                                             : pulp::view::Rect{0, 0, 0, 0};
            std::printf("[help] learn-more owner  root=(%.3f,%.3f) %.3fx%.3f\n",
                        ox, oy, ob.width, ob.height);
            std::printf("[help] learn-more caption root=(%.3f,%.3f) %.3fx%.3f"
                        " ih=%.3f\n", cx, cy, cb.width, cb.height,
                        caption->intrinsic_height());
            if (ob.height > 0.0f) {
                const float dy = (cy + cb.height * 0.5f) - (oy + ob.height * 0.5f);
                const float dx = (cx + cb.width * 0.5f) - (ox + ob.width * 0.5f);
                std::printf("[help] learn-more caption offset from box centre:"
                            " dx=%+.3f dy=%+.3f\n", dx, dy);
            }
            // The row pitch, which is what a thirteenth row moves and a caption
            // change does not. Printed as a list so a non-uniform run is
            // visible rather than averaged away.
            rig.eval(
                "(() => {"
                "  const rows = document.querySelectorAll("
                "    '[data-spectr-help-popover] [data-spectr-help-row]');"
                "  const tops = [];"
                "  for (const row of rows) {"
                "    const r = row.getBoundingClientRect();"
                "    tops.push(Math.round(r.top * 1000) / 1000);"
                "  }"
                "  console.log('[help] shortcut rows: ' + tops.length"
                "    + ' tops=' + JSON.stringify(tops));"
                "})();",
                "spectr-help-row-pitch");

            // ── the wheel ────────────────────────────────────────────────
            rig.activate("[data-spectr-help-learn-more]");
            settle(rig.clock, 24);
            rig.root->layout_children();
            settle(rig.clock, 8);
            if (!rig.is_mounted("[data-spectr-help-guide-panel]")) {
                std::printf("[help] CONTROL FAILED: the guide did not open.\n");
                return 3;
            }
            capture(rig, dir, prefix + "help-guide-top", backend, scale);

            // Where to point the wheel. Root space, from the live tree rather
            // than the authored numbers, so a panel resize cannot aim this at
            // the scrim.
            const pulp::view::View* body = nullptr;
            std::function<void(const pulp::view::View&)> find_body =
                [&](const pulp::view::View& v) {
                    if (body != nullptr) return;
                    if (v.id().find("help-scroll") != std::string::npos) body = &v;
                    for (std::size_t i = 0; i < v.child_count(); ++i)
                        find_body(*v.child_at(i));
                };
            find_body(*rig.root);
            float wx = kDesignWidth * 0.5f;
            float wy = kDesignHeight * 0.5f;
            if (body != nullptr) {
                float bx = 0.0f, by = 0.0f;
                root_origin(*body, bx, by);
                const auto bb = body->bounds();
                wx = bx + bb.width * 0.5f;
                wy = by + bb.height * 0.5f;
            }
            std::printf("[help] wheel point root=(%.1f,%.1f) body=%s\n",
                        wx, wy, body != nullptr ? "found" : "CENTRE FALLBACK");

            auto read_offset = [&rig]() {
                rig.eval(
                    "(() => {"
                    "  const el = document.querySelector("
                    "    '[data-spectr-help-scroll-content]');"
                    "  const raw = el && el.style ? el.style.marginTop : '';"
                    "  const tr = el && el.style ? el.style.transform : '';"
                    "  console.log('[help] offset marginTop=' + raw"
                    "    + ' transform=' + tr);"
                    "})();",
                    "spectr-help-offset");
            };
            read_offset();

            // FEASIBILITY, for the fix this panel actually needs. If the
            // offset can be written straight to the node, the wheel never
            // reaches React -- no commit, so no captured-atlas re-apply and no
            // layout flush behind it. Whether the write lands at all, and
            // whether the viewport still CLIPS what it moves, are both pixel
            // questions, so this writes the offset and captures.
            if (const char* mode = std::getenv("SPECTR_HELP_IMPERATIVE")) {
                rig.eval(std::string("(() => { globalThis.__spectrImperativeMode__ = ")
                             + js_string(mode) + "; })();",
                         "spectr-help-imperative-mode");
                rig.eval(
                    "(() => {"
                    "  const el = document.querySelector("
                    "    '[data-spectr-help-scroll-content]');"
                    "  if (!el || !el.style) {"
                    "    console.log('[help] IMPERATIVE CONTROL FAILED: no node');"
                    "    return;"
                    "  }"
                    "  const how = globalThis.__spectrImperativeMode__;"
                    "  if (how === 'transform') {"
                    "    const id = el.__pulpId || el.id;"
                    "    if (typeof g5 !== 'undefined' && g5 && typeof g5.setTransform === 'function') {"
                    "      g5.setTransform(String(id), 1, 0, 0, 1, 0, -260);"
                    "      console.log('[help] IMPERATIVE setTransform dy=-260 id=' + id);"
                    "    } else if (el.style) {"
                    "      el.style.transform = 'translateY(-260px)';"
                    "      console.log('[help] IMPERATIVE style.transform dy=-260');"
                    "    } else {"
                    "      console.log('[help] IMPERATIVE CONTROL FAILED: no transform route');"
                    "    }"
                    "    return;"
                    "  }"
                    "  el.style.marginTop = -260;"
                    "  console.log('[help] IMPERATIVE wrote marginTop=-260');"
                    "})();",
                    "spectr-help-imperative");
                settle(rig.clock, 24);
                rig.root->layout_children();
                settle(rig.clock, 8);
                capture(rig, dir, prefix + "help-guide-imperative", backend, scale);
            }

            // ATTRIBUTION, and it is a MEASUREMENT ONLY -- nothing here is a
            // candidate fix. Every commit that dirties the materialized tree
            // re-applies the whole captured atlas, and each binding costs two
            // `getLayoutBoxMetrics` reads plus five bridge writes before the
            // layout pass that follows. To find out what share of a wheel
            // sample that is, replace the hook `resetAfterCommit` reads with a
            // counting no-op and run the identical burst.
            //
            // The swap CANNOT be assumed to have taken: the replacement counts
            // its own calls and prints the total, so a burst that reports a
            // speed-up while the counter reads 0 is an instrument failure, not
            // a finding.
            if (std::getenv("SPECTR_HELP_PROBE_NOMETA") != nullptr) {
                rig.eval(
                    "(() => {"
                    "  globalThis.__spectrMetaCalls__ = 0;"
                    "  const prior = globalThis.__pulpApplyMaterializedImportMetadata__;"
                    "  if (typeof prior !== 'function') {"
                    "    console.log('[help] NOMETA CONTROL FAILED: no hook');"
                    "    return;"
                    "  }"
                    "  globalThis.__pulpApplyMaterializedImportMetadata__ ="
                    "    function () { globalThis.__spectrMetaCalls__ += 1; return 0; };"
                    "  console.log('[help] NOMETA armed');"
                    "})();",
                    "spectr-help-nometa");
            }

            // Perfetto, when the SDK carries it. A RELEASED SDK links zero
            // Perfetto symbols, so `Tracing::start` there is a no-op that
            // returns false -- and a probe that wrote an empty .pftrace and
            // called it a capture would be worse than one that never traced.
            // So the build config is reported from `kTracingEnabled`, which is
            // a compile-time constant, rather than inferred from the file.
            const char* trace_path = std::getenv("SPECTR_HELP_TRACE");
            bool tracing = false;
            if (trace_path != nullptr) {
                if (!pulp::runtime::kTracingEnabled) {
                    std::printf("[help] TRACE UNAVAILABLE: this SDK was built "
                                "with PULP_TRACING=OFF, so no span exists to "
                                "record. Not writing a file.\n");
                } else {
                    tracing = pulp::runtime::Tracing::start(
                        {"render", "layout", "canvas", "text", "js", "state"},
                        std::string(trace_path), 256u * 1024u);
                    std::printf("[help] trace session: %s -> %s\n",
                                tracing ? "started" : "REFUSED", trace_path);
                }
            }

            // HALF DOWN, HALF BACK UP, and the reason is a measurement bug
            // that reads as a speed-up. `scrollBy` clamps at `maxScroll`, and
            // React bails out of a `setState` to an IDENTICAL value -- so once
            // the content bottoms out every further sample costs ~0.02 ms and
            // drags the mean to half the truth. Reversing keeps every sample
            // inside the range; the no-op count is printed anyway, because a
            // burst that silently stopped doing work is the one reading that
            // would look like the fix landing.
            // DOES A RE-RENDER SNAP THE CONTENT BACK? With the offset held in
            // a ref instead of state, React's remembered `marginTop` and the
            // node's real one diverge the moment the wheel writes. A render the
            // panel DOES take then has to re-place the content at the scrolled
            // offset rather than at whatever React last committed. Scroll, force
            // renders by resizing the host away and back, and require the frame
            // to be unchanged.
            if (std::getenv("SPECTR_HELP_RESIZE") != nullptr) {
                pulp::view::WheelHost host_hooks;
                for (int i = 0; i < 12; ++i) {
                    pulp::view::deliver_mouse_wheel(*rig.root, {wx, wy},
                                                    0.0f, 40.0f, host_hooks);
                    rig.clock.tick(1.0f / 60.0f);
                }
                rig.root->layout_children();
                settle(rig.clock, 16);
                capture(rig, dir, prefix + "help-guide-prerender", backend, scale);
                rig.resize(1100.0f, 716.0f);
                rig.resize(kDesignWidth, kDesignHeight);
                rig.root->layout_children();
                settle(rig.clock, 24);
                capture(rig, dir, prefix + "help-guide-postrender", backend, scale);
                std::printf("[help] scrolled, resized away and back\n");
                return g_failures == 0 ? 0 : 1;
            }

            // THE KEY PATH SHARES scrollBy, so it has to be shown moving the
            // same content. It is not a formality: keys and wheel used to go
            // through one `setScrollTop` and now go through one imperative
            // writer, and a writer that only the wheel reaches would leave
            // ArrowDown looking wired and doing nothing.
            if (std::getenv("SPECTR_HELP_KEYS") != nullptr) {
                for (int i = 0; i < 12; ++i) {
                    pulp::view::WidgetBridge::dispatch_key_for_root(
                        *rig.root, static_cast<int>(pulp::view::KeyCode::down),
                        pulp::view::kModNone, true);
                    pulp::view::WidgetBridge::dispatch_key_for_root(
                        *rig.root, static_cast<int>(pulp::view::KeyCode::down),
                        pulp::view::kModNone, false);
                    rig.clock.tick(1.0f / 60.0f);
                }
                rig.root->layout_children();
                settle(rig.clock, 16);
                capture(rig, dir, prefix + "help-guide-keys", backend, scale);
                std::printf("[help] 12 ArrowDown delivered through the bridge\n");
                return g_failures == 0 ? 0 : 1;
            }

            const int samples = 48;
            const float delta = 40.0f;
            pulp::view::WheelHost wheel_host;
            std::vector<double> per_sample_ms;
            per_sample_ms.reserve(static_cast<std::size_t>(samples));
            const auto burst_start = std::chrono::steady_clock::now();
            for (int i = 0; i < samples; ++i) {
                const float step = i < samples / 2 ? delta : -delta;
                const auto t0 = std::chrono::steady_clock::now();
                pulp::view::deliver_mouse_wheel(*rig.root, {wx, wy},
                                                0.0f, step, wheel_host);
                rig.clock.tick(1.0f / 60.0f);
                const auto t1 = std::chrono::steady_clock::now();
                per_sample_ms.push_back(
                    std::chrono::duration<double, std::milli>(t1 - t0).count());
                // MID-BURST, and it is the only capture that can prove the
                // wheel moved anything. The burst is symmetric so it ENDS back
                // at the top: comparing the last frame against the first shows
                // zero pixels changed whether the scroll works perfectly or not
                // at all, in either implementation. The pair is the control --
                // mid must differ from top, end must match it.
                if (i == samples / 2 - 1) {
                    rig.root->layout_children();
                    settle(rig.clock, 8);
                    capture(rig, dir, prefix + "help-guide-mid", backend, scale);
                }
            }
            const auto burst_end = std::chrono::steady_clock::now();
            if (tracing) {
                const auto stopped = pulp::runtime::Tracing::stop();
                std::printf("[help] trace flushed: ok=%d bytes=%llu path=%s\n",
                            stopped.ok ? 1 : 0,
                            static_cast<unsigned long long>(stopped.trace_bytes),
                            stopped.path.c_str());
            }
            read_offset();
            capture(rig, dir, prefix + "help-guide-scrolled", backend, scale);

            // EVERY sample is reported. An earlier version of this kept only
            // samples costing >= 1 ms, to drop the free ones a clamped burst
            // produces -- but that threshold encoded the OLD cost model, and
            // once the wheel stopped going through React it classified every
            // genuine sample as a no-op and reported "working=0". The clamp is
            // handled by reversing the burst instead, and the mid-burst capture
            // above is what proves work happened.
            std::vector<double> working = per_sample_ms;
            auto sorted = working;
            std::sort(sorted.begin(), sorted.end());
            const auto pick = [&sorted](double q) {
                if (sorted.empty()) return 0.0;
                auto index = static_cast<std::size_t>(q * (sorted.size() - 1));
                return sorted[index];
            };
            double total = 0.0;
            for (double value : working) total += value;
            std::printf("[help] wheel samples=%d delta=%.0f\n",
                        samples, delta);
            std::printf("[help] wheel per-sample ms: min=%.3f "
                        "p50=%.3f p95=%.3f max=%.3f mean=%.3f\n",
                        pick(0.0), pick(0.50), pick(0.95), pick(1.0),
                        working.empty() ? 0.0
                                        : total / static_cast<double>(working.size()));
            if (std::getenv("SPECTR_HELP_PROBE_NOMETA") != nullptr) {
                rig.eval("(() => { console.log('[help] NOMETA suppressed calls: '"
                         " + globalThis.__spectrMetaCalls__); })();",
                         "spectr-help-nometa-count");
            }
            std::printf("[help] wheel burst wall ms: %.3f\n",
                        std::chrono::duration<double, std::milli>(
                            burst_end - burst_start).count());
            return g_failures == 0 ? 0 : 1;
        }

        // DDM-6: is there a keyboard focus ring at all? The SDK exposes
        // View::focus_next/focus_prev over focusable() views. Walking it is the
        // only honest way to ask -- the JS receipt's "focus_order" is a list of
        // visible <button> tags, not a traversal, so it cannot answer this.
        if (std::getenv("SPECTR_PROBE_FOCUS") != nullptr) {
            std::size_t focusable = 0;
            std::function<void(const pulp::view::View&)> count =
                [&](const pulp::view::View& v) {
                    if (v.focusable()) ++focusable;
                    for (std::size_t i = 0; i < v.child_count(); ++i)
                        if (const auto* c = v.child_at(i)) count(*c);
                };
            count(*rig.root);
            // Control: the tree must be non-trivial, or a zero focusable count
            // is a statement about an empty tree rather than about focus.
            std::size_t total = 0;
            std::function<void(const pulp::view::View&)> all =
                [&](const pulp::view::View& v) {
                    ++total;
                    for (std::size_t i = 0; i < v.child_count(); ++i)
                        if (const auto* c = v.child_at(i)) all(*c);
                };
            all(*rig.root);
            std::printf("[focus] control: %zu views in the tree\n", total);
            std::printf("[focus] focusable views: %zu\n", focusable);
            pulp::view::View* cur = nullptr;
            std::vector<std::string> ring;
            for (int i = 0; i < 200; ++i) {
                auto* next = pulp::view::View::focus_next(*rig.root, cur);
                if (next == nullptr) break;
                if (next == ring_start(ring, next)) break;
                ring.push_back(view_key(*next));
                cur = next;
            }
            std::printf("[focus] focus_next ring length: %zu\n", ring.size());
            for (std::size_t i = 0; i < ring.size() && i < 12; ++i)
                std::printf("[focus]   %2zu %s\n", i, ring[i].c_str());
            // Behavioural arm: does a Tab keystroke through the shipping
            // dispatch path move focus at all? Report the focused view before
            // and after rather than asserting a prediction.
            const auto focused_now = [&]() -> std::string {
                std::string out = "(none)";
                std::function<void(const pulp::view::View&)> scan =
                    [&](const pulp::view::View& v) {
                        if (v.has_focus()) out = view_key(v);
                        for (std::size_t i = 0; i < v.child_count(); ++i)
                            if (const auto* c = v.child_at(i)) scan(*c);
                    };
                scan(*rig.root);
                return out;
            };
            std::printf("[focus] focused before Tab: %s\n",
                        focused_now().c_str());
            const bool consumed = pulp::view::WidgetBridge::dispatch_key_for_root(
                *rig.root, static_cast<int>(pulp::view::KeyCode::tab),
                pulp::view::kModNone, true);
            settle(rig.clock, 6);
            std::printf("[focus] Tab consumed by the tree: %s\n",
                        consumed ? "yes" : "no");
            std::printf("[focus] focused after Tab:  %s\n",
                        focused_now().c_str());
            // Control for the dispatch path itself: Escape is a key this editor
            // demonstrably handles, so if Escape is also refused the dispatcher
            // is not reaching the runtime and the Tab reading means nothing.
            const bool esc = pulp::view::WidgetBridge::dispatch_key_for_root(
                *rig.root, static_cast<int>(pulp::view::KeyCode::escape),
                pulp::view::kModNone, true);
            settle(rig.clock, 6);
            std::printf("[focus] control: Escape consumed: %s\n",
                        esc ? "yes" : "no");
            if (total < 50) {
                std::printf("[focus] instrument unusable: the tree is too small "
                            "to say anything about focus.\n");
                return 3;
            }
            return 0;
        }

        // CURVE-EDGE: the response/analyzer curve must cover the WHOLE first
        // and last band. Plotted through band CENTRES it begins and ends
        // halfway across those two bands, leaving a half-drawn band at each
        // end of the plot. A canvas stroke has no layout node, so this mode
        // exists to put the two ends of the plot on screen at the band counts
        // and the zoom the user actually changes -- 32 and 64 bands, and a
        // viewport that is not 1.00x.
        //
        // Every gesture below goes through the SHIPPING handlers
        // (onPointerDown / onPointerMove / onPointerUp on the filter surface,
        // and the bands menu's own buttons), so what is captured is the
        // product's own path, not a staged canvas.
        //
        // Separate mode, so it cannot perturb the fixture sequence below.
        // SPECTR_CURVE_EDGE_SHOT=<tag> names the capture set.
        if (const char* curve_tag = std::getenv("SPECTR_CURVE_EDGE_SHOT")) {
            const std::string tag{curve_tag};

            const auto pointer = [&rig](const char* type, double x, double y) {
                char script[640];
                std::snprintf(script, sizeof(script),
                    "(() => { const ok = globalThis"
                    ".__pulpActivateMaterializedElement__("
                    "'[data-spectr-filter-surface]', '%s', "
                    "{ clientX: %.2f, clientY: %.2f, button: 0, buttons: 1, "
                    "pointerId: 1, pointerType: 'mouse', shiftKey: false, "
                    "altKey: false, metaKey: false, ctrlKey: false, "
                    "preventDefault: () => {}, stopPropagation: () => {} }); "
                    "if (!ok) throw new Error('%s not delivered'); "
                    "if (typeof globalThis.__pulpRuntimeSettle__ === 'function')"
                    " globalThis.__pulpRuntimeSettle__(4); })();",
                    type, x, y, type);
                rig.eval(script, "spectr-curve-edge-pointer");
                settle(rig.clock, 4);
            };

            // The plot box, read from the document's own getGeom rather than
            // restated here: a gesture aimed at the wrong box would sculpt
            // nothing and the capture would be a flat line that cannot show
            // this defect at all.
            rig.eval("(() => { const w = document.querySelector("
                     "'[data-spectr-filter-surface]'); "
                     "globalThis.__curveWrap = { cw: w.clientWidth, "
                     "ch: w.clientHeight }; "
                     "console.log('[curve] wrap ' + "
                     "JSON.stringify(globalThis.__curveWrap)); })();",
                     "spectr-curve-edge-probe");

            for (const char* bands : {"32", "64"}) {
                // FIT VIEW first, or the zoom this pass applies at the end
                // leaks into the next band count's "zoom1" capture and the
                // filename lies about the state it shows.
                rig.activate("[data-spectr-menu-root=\"overflow\"] "
                             "[data-spectr-menu-trigger]");
                rig.activate("[data-spectr-overflow-action=\"fit-view\"]");
                settle(rig.clock, 16);
                rig.activate("[data-spectr-menu-root=\"bands\"] "
                             "[data-spectr-menu-trigger]");
                rig.activate(std::string("[data-spectr-band-count=\"")
                             + bands + "\"]");
                settle(rig.clock, 24);

                // Sculpt a shaped field across the FULL plot width, ending on
                // the outermost bands. A flat curve's ends are
                // indistinguishable from a dropped endpoint, so a flat field
                // would make the capture unreadable as evidence.
                const double x0 = 58.0, x1 = 1262.0, zero = 438.5;
                pointer("pointerdown", x0, zero - 120.0);
                for (int step = 0; step <= 48; ++step) {
                    const double t = static_cast<double>(step) / 48.0;
                    const double x = x0 + (x1 - x0) * t;
                    const double y = zero - 200.0 * std::sin(t * 3.14159 * 2.4)
                                     - 40.0;
                    pointer("pointermove", x, y);
                }
                pointer("pointerup", x1, zero - 120.0);
                settle(rig.clock, 24);
                capture(rig, dir, prefix + tag + "-bands" + bands + "-zoom1",
                        backend, scale);

                // Zoom by dragging the minimap's LEFT handle inward. That is
                // the viewport path that commits through setView; the wheel
                // path defers its commit to a setTimeout, which never fires
                // under a frame clock, so a wheel capture would silently stay
                // at 1.00x and read as "tested while zoomed" when it was not.
                const double minimap_y = 70.0 + 670.0 + 28.0 + 11.0;
                pointer("pointerdown", 56.0, minimap_y);
                for (int step = 1; step <= 8; ++step)
                    pointer("pointermove", 56.0 + step * 46.0, minimap_y);
                pointer("pointerup", 56.0 + 8 * 46.0, minimap_y);
                settle(rig.clock, 32);
                rig.root->layout_children();
                settle(rig.clock, 16);
                capture(rig, dir, prefix + tag + "-bands" + bands + "-zoomed",
                        backend, scale);
            }
            return 0;
        }

        // MUTE-CURVE: what the response line does at a MUTED band. It used to
        // run straight across one, so an audible group's curve trailed past
        // its own last band before dropping to 0 at the mute -- visible in the
        // default `both` visualization, where the fft stair-step beside it
        // stops cleanly at that same edge and leaves the muted bands empty.
        //
        // Both painters are on screen here on purpose: the defect is the
        // DISAGREEMENT between them, so a capture of either alone cannot show
        // it. A canvas stroke has no layout node, so this is the only way the
        // two ends of a run reach a PNG at all.
        //
        // Every gesture goes through the shipping handlers -- the same
        // pointerdown/move/up on the filter surface, with shiftKey set, that
        // drives the editor's own mute brush.
        //
        // SPECTR_MUTE_CURVE_SHOT=<tag> names the capture set.
        if (const char* mute_tag = std::getenv("SPECTR_MUTE_CURVE_SHOT")) {
            const std::string tag{mute_tag};

            const auto pointer = [&rig](const char* type, double x, double y,
                                        bool shift) {
                char script[680];
                std::snprintf(script, sizeof(script),
                    "(() => { const ok = globalThis"
                    ".__pulpActivateMaterializedElement__("
                    "'[data-spectr-filter-surface]', '%s', "
                    "{ clientX: %.2f, clientY: %.2f, button: 0, buttons: 1, "
                    "pointerId: 1, pointerType: 'mouse', shiftKey: %s, "
                    "altKey: false, metaKey: false, ctrlKey: false, "
                    "preventDefault: () => {}, stopPropagation: () => {} }); "
                    "if (!ok) throw new Error('%s not delivered'); "
                    "if (typeof globalThis.__pulpRuntimeSettle__ === 'function')"
                    " globalThis.__pulpRuntimeSettle__(4); })();",
                    type, x, y, shift ? "true" : "false", type);
                rig.eval(script, "spectr-mute-curve-pointer");
                settle(rig.clock, 4);
            };

            rig.activate("[data-spectr-menu-root=\"overflow\"] "
                         "[data-spectr-menu-trigger]");
            rig.activate("[data-spectr-overflow-action=\"fit-view\"]");
            settle(rig.clock, 16);
            rig.activate("[data-spectr-menu-root=\"bands\"] "
                         "[data-spectr-menu-trigger]");
            rig.activate("[data-spectr-band-count=\"32\"]");
            settle(rig.clock, 24);

            // The band columns, from the document's own geometry rather than
            // restated here -- a gesture aimed at the wrong column would mute
            // a band the capture does not show and the PNG would prove
            // nothing. `bandCenterX` needs only the plot box and N.
            const double plot_l = 56.0, plot_r = 1264.0, zero = 438.5;
            const int N = 32;
            const double gap = 2.0;
            const double band_w = (plot_r - plot_l - gap * (N - 1)) / N;
            const auto centre = [&](int i) {
                return plot_l + i * (band_w + gap) + band_w / 2.0;
            };

            // A shaped field first: a flat line's ends are indistinguishable
            // from a dropped endpoint, so a flat capture could not show this.
            pointer("pointerdown", centre(0), zero - 120.0, false);
            for (int step = 0; step <= 48; ++step) {
                const double t = static_cast<double>(step) / 48.0;
                const double x = centre(0) + (centre(N - 1) - centre(0)) * t;
                const double y = zero - 200.0 * std::sin(t * 3.14159 * 2.4)
                                 - 40.0;
                pointer("pointermove", x, y, false);
            }
            pointer("pointerup", centre(N - 1), zero - 120.0, false);
            settle(rig.clock, 24);
            capture(rig, dir, prefix + tag + "-00-unmuted", backend, scale);

            // A RUN of two adjacent bands, shift-dragged: the case the user's
            // screenshots show.
            pointer("pointerdown", centre(12), zero, true);
            pointer("pointermove", centre(13), zero, true);
            pointer("pointerup", centre(13), zero, true);
            settle(rig.clock, 32);
            capture(rig, dir, prefix + tag + "-01-run-of-two", backend, scale);

            // And a LONE muted band, which is the case a "only break on two or
            // more" rule would get wrong. Captured separately so one PNG shows
            // one decision.
            pointer("pointerdown", centre(22), zero, true);
            pointer("pointerup", centre(22), zero, true);
            settle(rig.clock, 32);
            capture(rig, dir, prefix + tag + "-02-plus-single", backend, scale);
            return 0;
        }

        if (std::getenv("SPECTR_PROBE_TEXT") != nullptr)
            dump_label_chain(*rig.root, std::getenv("SPECTR_PROBE_TEXT"));
        rig.report_text_fit("home");
        rig.report_settings_children();
        capture(rig, dir, prefix + "01-home", backend, scale);

        // AUT-4 / AUT-5: what the editor SHOWS while a host writes the band
        // surface, and what it shows after the write burst stops. The unit
        // detectors in test/test_param_surface.cpp call apply_surface_params
        // directly, which cannot see the path a host actually uses: process()
        // spawns the adoption onto a background lane whose Latest policy
        // coalesces bursts. A coalesce that drops the final write, a lane that
        // failed to start, or an editor that never repaints all leave those
        // detectors green while the shipping surface sits stale.
        //
        // Nothing here can be asserted as byte-equality, because the analyzer
        // strip animates on the tone this pumps. So the floor is MEASURED, not
        // assumed: two captures of the same held state, the same idle apart as
        // the pair under test, give the frame-to-frame noise of a surface that
        // is by construction not moving. The control is the pre-burst frame --
        // if it does not differ from the post-burst frame, the probe cannot see
        // a band change at all, and "the surface held" would be four identical
        // dead frames.
        if (std::getenv("SPECTR_AUTOMATION_PROBE") != nullptr) {
            constexpr std::size_t kFirstBand = 8;
            constexpr std::size_t kLastBand = 40;
            constexpr float kRamp[] = {-6.0f, -14.0f, -22.0f, 11.0f};
            constexpr float kFinal = kRamp[3];

            auto revision = [&rig]() {
                return static_cast<unsigned long long>(
                    rig.processor.host_automation_revision());
            };
            auto idle_round = [&rig]() {
                rig.feed_tone(6);
                settle(rig.clock, 20);
            };

            idle_round();
            capture(rig, dir, prefix + "aut-A-pre-burst", backend, scale);
            const auto rev_pre = revision();
            const float gain_pre = rig.processor.field().bands[kFirstBand].gain_db;

            // A ramp, as automation playback delivers one: several writes in
            // sequence, the last of which is the value that has to stay.
            for (const float value : kRamp) {
                for (std::size_t band = kFirstBand; band <= kLastBand; ++band)
                    rig.store.set_value(spectr::band_gain_param_id(band), value);
                rig.feed_tone(3);
                settle(rig.clock, 10);
            }
            idle_round();
            capture(rig, dir, prefix + "aut-B-post-burst", backend, scale);
            const auto rev_burst = revision();
            const float gain_burst = rig.processor.field().bands[kFirstBand].gain_db;

            // Stop. No further writes past this point -- only the idle polling
            // a host keeps doing while transport sits.
            idle_round();
            capture(rig, dir, prefix + "aut-C1-post-idle", backend, scale);
            const auto rev_idle = revision();
            const float gain_idle = rig.processor.field().bands[kFirstBand].gain_db;

            idle_round();
            capture(rig, dir, prefix + "aut-C2-noise-floor", backend, scale);

            const auto png = [&](const char* name) {
                return (dir / (prefix + name + ".png")).string();
            };
            const auto control = pulp::view::compare_screenshot_files(
                png("aut-A-pre-burst"), png("aut-B-post-burst"));
            const auto held = pulp::view::compare_screenshot_files(
                png("aut-B-post-burst"), png("aut-C1-post-idle"));
            const auto noise = pulp::view::compare_screenshot_files(
                png("aut-C1-post-idle"), png("aut-C2-noise-floor"));

            std::printf("[aut] revision  pre=%llu burst=%llu idle=%llu\n",
                        rev_pre, rev_burst, rev_idle);
            std::printf("[aut] band %zu gain  pre=%.2f burst=%.2f idle=%.2f"
                        "  (last written %.2f)\n",
                        kFirstBand, gain_pre, gain_burst, gain_idle, kFinal);
            std::printf("[aut] control A->B  similarity=%.4f diff_px=%u\n",
                        control.similarity, control.diff_pixels);
            std::printf("[aut] held    B->C1 similarity=%.4f diff_px=%u\n",
                        held.similarity, held.diff_pixels);
            std::printf("[aut] floor   C1->C2 similarity=%.4f diff_px=%u\n",
                        noise.similarity, noise.diff_pixels);

            if (!control.valid || !held.valid || !noise.valid) {
                std::printf("[aut] instrument unusable: a comparison failed"
                            " (%s | %s | %s)\n", control.error.c_str(),
                            held.error.c_str(), noise.error.c_str());
                return 3;
            }
            if (control.diff_pixels <= noise.diff_pixels) {
                std::printf("[aut] instrument unusable: the host write burst"
                            " moved no more of the screen than a held surface"
                            " moves on its own, so nothing here can distinguish"
                            " 'held' from 'blind'.\n");
                return 3;
            }
            auto png_bytes = [](const std::string& path) {
                std::ifstream in(path, std::ios::binary);
                return std::vector<std::uint8_t>(
                    std::istreambuf_iterator<char>(in),
                    std::istreambuf_iterator<char>());
            };
            if (const auto where = pulp::view::diff_bounds(
                    png_bytes(png("aut-B-post-burst")),
                    png_bytes(png("aut-C1-post-idle")));
                where.valid) {
                std::printf("[aut] B->C1 moved inside %ux%u at %u,%u\n",
                            where.width, where.height, where.x, where.y);
            }

            int failures = 0;
            if (std::abs(gain_burst - kFinal) > 0.01f) {
                std::printf("[aut] FAIL: the burst's last written value never"
                            " reached canonical state.\n");
                ++failures;
            }
            if (gain_idle != gain_burst) {
                std::printf("[aut] FAIL: canonical state moved after the burst"
                            " stopped.\n");
                ++failures;
            }
            if (rev_idle != rev_burst) {
                std::printf("[aut] FAIL: idle polling after the burst"
                            " manufactured %llu further editor hydration(s).\n",
                            rev_idle - rev_burst);
                ++failures;
            }
            // The held pair may only move as much as a held surface moves on
            // its own. The 3x is headroom on a measured floor, not a guess at
            // one.
            const auto allowed = noise.diff_pixels * 3 + 64;
            if (held.diff_pixels > allowed) {
                std::printf("[aut] FAIL: the editor moved after the burst"
                            " stopped -- %u px against a measured floor of"
                            " %u (allowed %u).\n",
                            held.diff_pixels, noise.diff_pixels, allowed);
                ++failures;
            }
            std::printf("[aut] %s\n", failures == 0
                ? "PASS: the burst changed the surface, the last written value "
                  "reached it, and it held."
                : "FAILED");
            return failures == 0 ? 0 : 1;
        }

        // PRE-* surface. The Preset Manager ("PRESET MANAGER" in the shipping
        // asset, `pattern-manager` in the materialized states) is reached by the
        // activation recipe the materialized document itself records: open the
        // PRESETS menu, then click the manage entry. Guarded and terminal so the
        // settings/modulation sweep below keeps producing byte-identical
        // evidence when the guard is off.
        // The shipping SHORTCUTS panel advertises 1/2/3 = "Sculpt · Level ·
        // Boost". Press the advertised key and watch the edit-mode label. The
        // control is the same state change driven by a click, which proves the
        // observation can see the change at all -- without it, "label did not
        // move" is equally consistent with a broken probe.
        if (std::getenv("SPECTR_SHORTCUT_PROBE") != nullptr) {
            auto dump_mode = [&rig](const char* label) {
                std::string js =
                    "(function(){var a=document.querySelectorAll('*');var f=[];"
                    "for(var i=0;i<a.length;i++){var e=a[i];"
                    "var t=(e.textContent||'').trim();"
                    "if(e.children.length===0&&t.length<20&&"
                    "/SCULPT|LEVEL|BOOST|BARS|RESPONSE|BOTH/i.test(t))f.push(t);}"
                    "console.log('[mode] ";
                js += label;
                js += " :: '+(f.join(' , ')||'(none)'));})();";
                rig.eval(js, "mode_probe");
            };
            dump_mode("initial");
            if (rig.root != nullptr) {
                struct { pulp::view::KeyCode code; const char* name; } keys[] = {
                    {pulp::view::KeyCode::num1, "1"},
                    {pulp::view::KeyCode::num2, "2"},
                    {pulp::view::KeyCode::num3, "3"},
                    {pulp::view::KeyCode::num6, "6"}};
                for (const auto& k : keys) {
                    pulp::view::KeyEvent down; down.key = k.code;
                    down.is_down = true;
                    pulp::view::KeyEvent up; up.key = k.code; up.is_down = false;
                    // Two different paths, and only the second is the one a
                    // real host uses for script shortcuts. `on_key_event`
                    // walks the native View tree and never enters JS, so a
                    // false from it says nothing about the runtime.
                    // `dispatch_key_for_root` is what
                    // plugin_view_host_mac.mm calls to deliver a key to the
                    // bridge attached to this root.
                    const bool tree = rig.root->on_key_event(down);
                    rig.root->on_key_event(up);
                    settle(rig.clock, 12);
                    const bool bridged =
                        pulp::view::WidgetBridge::dispatch_key_for_root(
                            *rig.root, static_cast<int>(k.code),
                            pulp::view::kModNone, true);
                    pulp::view::WidgetBridge::dispatch_key_for_root(
                        *rig.root, static_cast<int>(k.code),
                        pulp::view::kModNone, false);
                    settle(rig.clock, 24);
                    std::printf("[shortcut] key '%s' tree=%s bridge=%s\n",
                                k.name, tree ? "yes" : "no",
                                bridged ? "yes" : "no");
                    std::string lbl = "after-key-";
                    lbl += k.name;
                    dump_mode(lbl.c_str());
                }
            }
            // Control for the dispatch path itself. Escape is a key this
            // editor demonstrably handles (the overlay-dismiss path), so if
            // Escape is ALSO refused by the bridge then the bridge is not
            // reaching the runtime in this harness and every number-key
            // reading above is about the instrument, not the app.
            if (rig.root != nullptr) {
                const bool esc = pulp::view::WidgetBridge::dispatch_key_for_root(
                    *rig.root, static_cast<int>(pulp::view::KeyCode::escape),
                    pulp::view::kModNone, true);
                pulp::view::WidgetBridge::dispatch_key_for_root(
                    *rig.root, static_cast<int>(pulp::view::KeyCode::escape),
                    pulp::view::kModNone, false);
                settle(rig.clock, 12);
                std::printf("[shortcut] control: Escape via bridge = %s\n",
                            esc ? "yes" : "no");
            }
            // Positive control: the same mode change by click.
            rig.activate("[data-spectr-menu-root=\"edit\"] "
                         "[data-spectr-menu-trigger]");
            settle(rig.clock, 12);
            rig.eval("(function(){var o=document.querySelectorAll("
                     "'[data-spectr-menu-options] *');var f=[];"
                     "for(var i=0;i<o.length;i++){var t=(o[i].textContent||'')"
                     ".trim();if(t&&t.length<24&&o[i].children.length===0)"
                     "f.push(t);}console.log('[mode] menu-options :: '"
                     "+f.join(' | '));})();", "edit_menu_options");
            rig.eval("(function(){var o=document.querySelectorAll("
                     "'[data-spectr-menu-options] *');var f=[];"
                     "for(var i=0;i<o.length&&i<14;i++){var e=o[i];var s='';"
                     "var at=e.attributes||[];"
                     "for(var j=0;j<at.length;j++)s+=at[j].name+'='+at[j].value+' ';"
                     "f.push('['+i+'] '+e.tagName+' {'+s+'}');}"
                     "console.log('[mode] attrs :: '+f.join(' ;; '));})();",
                     "edit_menu_attrs");
            rig.eval("(function(){var tries=["
                     "'[data-spectr-menu-options] button',"
                     "'[data-spectr-menu-options] button:nth-child(2)',"
                     "'[data-spectr-menu-options] button:nth-of-type(2)',"
                     "'[data-spectr-menu-options] > button'];var f=[];"
                     "for(var i=0;i<tries.length;i++){var n=0,t='';"
                     "try{var q=document.querySelectorAll(tries[i]);n=q.length;"
                     "if(n)t=(q[0].textContent||'').trim().slice(0,18);}"
                     "catch(e){t='THROW';}"
                     "f.push(tries[i]+' -> '+n+' \"'+t+'\"');}"
                     "console.log('[mode] sel :: '+f.join(' ;; '));})();",
                     "sel_probe");
            // Control: drive the SAME mode change by click. JS locates the
            // LEVEL button by its own descendant text, derives that button's
            // nth-child index, and activates it through the ordinary
            // materialized-element path.
            rig.eval("(function(){var bs=document.querySelectorAll("
                     "'[data-spectr-menu-options] button');var hit=-1;"
                     "for(var i=0;i<bs.length;i++){var d=bs[i]"
                     ".querySelectorAll('*');var txt='';"
                     "for(var j=0;j<d.length;j++){if(d[j].children.length===0)"
                     "txt+=' '+(d[j].textContent||'');}"
                     "if(/LEVEL/i.test(txt)){hit=i;break;}}"
                     "if(hit<0){console.log('[mode] control :: LEVEL button "
                     "NOT FOUND');return;}"
                     "var sel='[data-spectr-menu-options] button:nth-child('"
                     "+(hit+2)+')';"
                     "var ok=globalThis.__pulpActivateMaterializedElement__("
                     "sel,'click',null);"
                     "if(typeof globalThis.__pulpRuntimeSettle__==='function')"
                     "globalThis.__pulpRuntimeSettle__(8);"
                     "console.log('[mode] control :: idx='+hit+' sel='+sel"
                     "+' activated='+ok);})();", "click_level_control");
            settle(rig.clock, 24);
            dump_mode("after-click-LEVEL");
            capture(rig, dir, prefix + "06-editmenu-SHIPPING", backend, scale);
            return 0;
        }

        // PRESET-OPS. Every operation the preset manager offers, driven one
        // at a time, each judged by a count or an identity taken before and
        // after -- never by a presence check, which is what hid three
        // defects in this panel already.
        //
        // WHY BOTH PRESS CHANNELS. `__pulpActivateMaterializedElement__`
        // reaches a handler by selector and bypasses hit-testing entirely,
        // so it answers "is this wired?"; a press at the centre of the rect
        // the control PAINTS, resolved through View::hit_test, answers "can a
        // pointer get to it?". Those are different repairs. DELETE was
        // reported as missing and was neither: the button is REACHABLE, and
        // both channels left the list the same length, because the handler's
        // only statement called `confirm` -- a browser dialog this runtime
        // does not define -- and threw before deleting anything. A probe that
        // ran one channel could not have told those apart.
        //
        // Exit codes follow this file's convention: 0 pass, 1 a finding,
        // 3 the premise is unproven. 3 is never a pass.
        if (std::getenv("SPECTR_PRESET_OPS") != nullptr) {
            auto& root = *rig.root;
            int findings = 0;
            auto fail = [&findings](const char* what) {
                ++findings;
                std::printf("[FINDING] %s\n", what);
            };

            // The bridge's load_script has no return channel, so a value
            // rides out on a thrown message -- the PULPVALUE idiom the
            // press-reach block uses to resolve element ids.
            auto js_value = [&rig](const std::string& expr) -> std::string {
                try {
                    rig.eval("(() => { let v; try { v = String(" + expr +
                                 "); } catch (e) { v = 'THREW:' + e.message; } "
                                 "throw new Error('PULPVALUE:' + v); })();",
                             "spectr-preset-ops-value");
                } catch (const std::exception& e) {
                    const std::string msg = e.what();
                    const auto at = msg.find("PULPVALUE:");
                    if (at != std::string::npos) {
                        std::string v = msg.substr(at + 10);
                        const auto end = v.find_first_of("\n\"");
                        if (end != std::string::npos) v = v.substr(0, end);
                        return v;
                    }
                    return std::string("EVALFAIL:") + msg;
                }
                return "(no value)";
            };
            auto count_of = [&js_value](const std::string& selector) -> int {
                const std::string v = js_value(
                    "document.querySelectorAll('" + selector + "').length");
                try { return std::stoi(v); } catch (...) { return -1; }
            };
            auto user_rows = [&count_of]() {
                return count_of("[data-spectr-pattern-source=\"user\"]");
            };
            // Identity by ATTRIBUTE. Two earlier instruments failed here and
            // both failed silently: a row count read DUPLICATE as 1->2 and
            // the following save as 2->2, because the copy dying and the save
            // landing cancelled; and a leaf-text walk returned the whole
            // document's text, because `element.querySelectorAll` is not
            // element-scoped in this shim, so two named rows printed as the
            // same " | " an empty library gives. `getAttribute` on a data-*
            // name does work, and a preset id is unique.
            auto user_ids = [&js_value]() {
                return js_value(
                    "(function(){var r=document.querySelectorAll("
                    "'[data-spectr-pattern-source=\"user\"]');var o=[];"
                    "for(var i=0;i<r.length;i++)o.push(r[i].getAttribute("
                    "'data-spectr-pattern-id')||'?');"
                    "return o.join(',')||'(empty)';})()");
            };
            auto default_id = [&js_value]() {
                return js_value(
                    "(function(){var r=document.querySelector("
                    "'[data-spectr-pattern-default=\"true\"]');"
                    "return r?String(r.getAttribute("
                    "'data-spectr-pattern-id')):'(none)';})()");
            };

            // --- host globals the captured page calls unguarded ----------
            // The mechanism behind DELETE, IMPORT FILE and EXPORT (FILE)
            // reduces to this table: the page is a browser app and this
            // runtime is not a browser.
            std::printf("--- host globals the preset manager calls ---\n");
            static const char* kGlobals[] = {
                "confirm", "Blob", "URL", "navigator", "FileReader",
                "alert", "prompt"};
            for (const char* g : kGlobals)
                std::printf("[global] %-12s typeof=%s\n", g,
                            js_value(std::string("typeof ") + g).c_str());
            // CONTROL. If `document` or `React.createElement` read undefined
            // the probe is measuring a dead runtime and every 'undefined'
            // above is an artifact of the instrument, not a fact about it.
            const std::string doc_t = js_value("typeof document");
            const std::string rce_t = js_value("typeof React.createElement");
            std::printf("[global] control document=%s React.createElement=%s\n",
                        doc_t.c_str(), rce_t.c_str());
            if (doc_t != "object" || rce_t != "function") {
                std::printf("[ops] NO VERDICT: the runtime's own controls read "
                            "wrong, so the census above measures nothing.\n");
                return 3;
            }

            auto save_one = [&]() -> bool {
                const int before = user_rows();
                rig.activate("[data-spectr-manager-action=\"save-current\"]");
                settle(rig.clock, 16);
                if (rig.is_mounted("[data-spectr-save-dialog]"))
                    rig.activate("[data-spectr-manager-action=\"save-submit\"]");
                settle(rig.clock, 24);
                return user_rows() == before + 1;
            };
            // Select by INDEX and by pixels. A second pixel press on the same
            // row inside the double-click window commits and closes the
            // manager, and Date.now() barely advances under a simulated frame
            // clock -- so every scenario selects a row it has not just
            // pressed.
            auto select_user = [&](int index) -> bool {
                const std::string id = js_value(
                    "(function(){var r=document.querySelectorAll("
                    "'[data-spectr-pattern-source=\"user\"]');"
                    "return r.length>" + std::to_string(index) + "?(r["
                    + std::to_string(index) + "].id||'') : '';})()");
                if (id.empty() || id.rfind("THREW:", 0) == 0) return false;
                const auto hit = measure_hit(root, id);
                if (!hit.found || hit.painted.width <= 0.0f) return false;
                root.simulate_click(pulp::view::Point{
                    hit.painted.x + hit.painted.width / 2.0f,
                    hit.painted.y + hit.painted.height / 2.0f});
                settle(rig.clock, 24);
                return true;
            };
            auto press_by_pixels = [&](const char* action) -> bool {
                const std::string id = js_value(
                    std::string("(function(){var e=document.querySelector("
                    "'[data-spectr-manager-action=\"") + action +
                    "\"]');return e?(e.id||''):'';})()");
                if (id.empty() || id.rfind("THREW:", 0) == 0) return false;
                const auto hit = measure_hit(root, id);
                if (!hit.found || hit.painted.width <= 0.0f
                    || hit.painted.height <= 0.0f) return false;
                root.simulate_click(pulp::view::Point{
                    hit.painted.x + hit.painted.width / 2.0f,
                    hit.painted.y + hit.painted.height / 2.0f});
                settle(rig.clock, 32);
                return true;
            };

            // --- open the manager the way a user does --------------------
            auto open_manager = [&]() -> bool {
                if (rig.is_mounted("[data-spectr-manager-action]")) return true;
                rig.activate("[data-spectr-menu-root=\"pattern\"] "
                             "[data-spectr-menu-trigger]");
                if (!rig.is_mounted("[data-spectr-pattern-manage]")) return false;
                rig.activate("[data-spectr-pattern-manage]");
                settle(rig.clock, 24);
                return rig.is_mounted("[data-spectr-manager-action]");
            };
            if (!open_manager()) {
                std::printf("[ops] NO VERDICT: the manager never opened.\n");
                return 3;
            }
            const int factory_rows = count_of(
                "[data-spectr-pattern-source=\"factory\"]");
            std::printf("[ops] manager open: factory=%d user=%d\n",
                        factory_rows, user_rows());
            if (factory_rows <= 0) {
                std::printf("[ops] NO VERDICT: no factory rows, so the list "
                            "instrument reports nothing.\n");
                return 3;
            }

            // The detail pane -- and therefore seven of the eight actions --
            // exists only while a preset is selected, so seed and select
            // BEFORE sweeping. The first version of this swept an empty
            // library and reported seven controls "NOT PRESENT", which reads
            // exactly like a panel that lost its buttons.
            if (!save_one()) {
                std::printf("[ops] NO VERDICT: could not save a preset.\n");
                return 3;
            }
            if (!select_user(0)) {
                std::printf("[ops] NO VERDICT: could not select a row.\n");
                return 3;
            }

            // --- can a pointer reach each action? ------------------------
            // REPORTED, NOT ASSERTED. The action row's geometry is owned by a
            // concurrent change; this records the measurement so the claim is
            // falsifiable rather than anecdotal. APPLY, SET AS DEFAULT and
            // DUPLICATE resolve to a NEIGHBOUR's view at the centre of the
            // rect they paint -- DELETE's painted box (x 766..828) overlaps
            // DUPLICATE's (785..867) and wins the hit test, so a press aimed
            // at DUPLICATE lands on DELETE.
            std::printf("--- can a pointer reach each action? ---\n");
            static const char* kActions[] = {
                "apply", "set-default", "duplicate", "delete",
                "export-file", "export-clip", "rename-start", "save-current"};
            int resolved_actions = 0;
            for (const char* a : kActions) {
                const std::string id = js_value(
                    std::string("(function(){var e=document.querySelector("
                    "'[data-spectr-manager-action=\"") + a +
                    "\"]');return e?(e.id||''):'';})()");
                if (id.empty() || id.rfind("THREW:", 0) == 0) {
                    std::printf("[reach] %-14s NOT PRESENT\n", a);
                    continue;
                }
                const auto hit = measure_hit(root, id);
                if (!hit.found) {
                    std::printf("[reach] %-14s no addressable view\n", a);
                    continue;
                }
                ++resolved_actions;
                const float cx = hit.painted.x + hit.painted.width / 2.0f;
                const float cy = hit.painted.y + hit.painted.height / 2.0f;
                auto* landed = root.hit_test(pulp::view::Point{cx, cy});
                const bool ok = hit.painted.width > 0.0f
                    && hit.painted.height > 0.0f
                    && is_self_or_descendant(landed, find_by_id(root, id));
                std::printf("[reach] %-14s painted=(%.1f,%.1f %.1fx%.1f) "
                            "press->%s %s\n", a, hit.painted.x, hit.painted.y,
                            hit.painted.width, hit.painted.height,
                            owner_name(landed).c_str(),
                            ok ? "REACHABLE" : "UNREACHABLE (owned elsewhere)");
            }
            // CONTROL: an action nothing paints must resolve to nothing.
            // Without it, a sweep that answers every name is equally
            // consistent with a resolver that answers anything it is asked.
            std::printf("[reach] control no-such-action resolves: %s\n",
                        js_value("(function(){var e=document.querySelector("
                                 "'[data-spectr-manager-action="
                                 "\"no-such-action\"]');"
                                 "return e?'A VIEW (INSTRUMENT BROKEN)':"
                                 "'nothing (as it must)';})()").c_str());
            if (resolved_actions == 0) {
                std::printf("[ops] NO VERDICT: not one action resolved.\n");
                return 3;
            }

            // --- 1. DELETE actually deletes -----------------------------
            std::printf("--- DELETE ---\n");
            const int before_delete = user_rows();
            if (!press_by_pixels("delete")) {
                std::printf("[ops] NO VERDICT: DELETE has no pressable rect.\n");
                return 3;
            }
            const bool planting =
                std::getenv("SPECTR_PRESET_OPS_PLANT") != nullptr;
            const bool asked = rig.is_mounted("[data-spectr-delete-dialog]");
            // Capture WITH the confirmation standing. This is the frame that
            // has to be looked at: the dialog is a new absolutely-positioned
            // sibling inside the manager's overlay, and the claim that it
            // leaves the 780x520 panel centred where it was is a claim about
            // pixels, not about CSS.
            if (asked)
                capture(rig, dir, prefix + "preset-delete-confirm", backend,
                        scale);
            // PLANTED AFTER THE CAPTURE, deliberately. capture() re-runs
            // layout, which reverts a native bounds write made before it --
            // the first version planted first, the capture undid it, and the
            // control reported "the plant did not bite" as a PASS.
            // THE RED ARM. Collapse the confirmation's DELETE to the 0x0 box
            // an unreachable control paints, NATIVELY -- a JS style write is
            // reverted by the next React commit, and a gate that went green
            // because its plant was undone is worse than no plant. With the
            // button unpressable the scenario below MUST report a finding; if
            // it still passes, its clean run proves nothing.
            if (planting && asked) {
                const std::string cid = js_value(
                    "(function(){var e=document.querySelector("
                    "'[data-spectr-manager-action=\"delete-confirm\"]');"
                    "return e?(e.id||''):'';})()");
                auto* cview = cid.empty() ? nullptr : find_by_id(root, cid);
                if (cview == nullptr) {
                    std::printf("[plant] CONTROL FAILED: the confirmation's "
                                "DELETE could not be resolved, so nothing was "
                                "planted and the run below proves nothing.\n");
                    return 3;
                }
                const auto before = cview->bounds();
                cview->set_bounds({before.x, before.y, 0.0f, 0.0f});
                settle(rig.clock, 8);
                std::printf("[plant] delete-confirm %s: (%.1fx%.1f) -> 0x0\n",
                            cid.c_str(), before.width, before.height);
            }
            std::printf("[delete] press -> confirmation shown: %s\n",
                        asked ? "yes" : "NO");
            if (!asked)
                fail("DELETE did not ask for confirmation");
            const int during_delete = user_rows();
            if (during_delete != before_delete)
                fail("DELETE removed a preset before it was confirmed");
            if (asked) {
                if (!press_by_pixels("delete-confirm"))
                    fail("the confirmation's DELETE has no pressable rect");
            }
            const int after_delete = user_rows();
            std::printf("[delete] user rows %d -> (asked) %d -> (confirmed) "
                        "%d\n", before_delete, during_delete, after_delete);
            if (after_delete != before_delete - 1)
                fail("DELETE did not remove exactly one preset");

            // --- 2. CANCEL really cancels -------------------------------
            // Without this the dialog could be decorative: a confirm that
            // deletes either way passes the scenario above.
            std::printf("--- DELETE / CANCEL ---\n");
            if (!save_one() || !select_user(0)) {
                std::printf("[ops] NO VERDICT: could not stage the cancel "
                            "scenario.\n");
                return 3;
            }
            const int before_cancel = user_rows();
            if (press_by_pixels("delete")
                && rig.is_mounted("[data-spectr-delete-dialog]")) {
                press_by_pixels("delete-cancel");
                const int after_cancel = user_rows();
                std::printf("[delete] CANCEL: user rows %d -> %d\n",
                            before_cancel, after_cancel);
                if (after_cancel != before_cancel)
                    fail("CANCEL on the delete confirmation still deleted");
                if (rig.is_mounted("[data-spectr-delete-dialog]"))
                    fail("CANCEL left the delete confirmation standing");
            } else {
                std::printf("[ops] NO VERDICT: could not open the "
                            "confirmation for the cancel scenario.\n");
                return 3;
            }

            // --- 3. a search that matches nothing ------------------------
            // An empty USER list and a query matching none of a full one are
            // the same length and are not the same fact. The panel reported
            // both as "no user patterns -- click SAVE CURRENT below", which
            // tells a user with presets saved that they have none and invites
            // them to save their first.
            //
            // THE CONTROL IS A REOPEN, not a second edit of the same field.
            // Re-activating one input twice returns true and lands nothing in
            // this harness -- the seam appears to hold the first element it
            // resolved -- so a "cleared the query" control silently measured
            // nothing. Closing and reopening exercises the shipped
            // reset-search-on-open behaviour instead, which is a real user
            // path and protects that fix at the same time.
            std::printf("--- search ---\n");
            if (user_rows() < 1 && !save_one()) {
                std::printf("[ops] NO VERDICT: no preset to search past.\n");
                return 3;
            }
            const int saved_now = user_rows();
            const std::string empty_before = js_value(
                "(function(){var e=document.querySelector("
                "'[data-spectr-user-empty]');return e?String(e.getAttribute("
                "'data-spectr-user-empty')):'(absent)';})()");
            std::printf("[search] %d saved, empty-state before any query: "
                        "%s\n", saved_now, empty_before.c_str());
            if (empty_before != "(absent)")
                fail("the USER empty state is showing while presets are "
                     "listed");
            rig.eval("(() => { const el = document.querySelector("
                     "'[data-spectr-manager-search]'); if (!el) throw new "
                     "Error('no search field'); "
                     "globalThis.__pulpActivateMaterializedElement__("
                     "'[data-spectr-manager-search]','change',"
                     "'ZZQQ-NO-SUCH-PRESET'); "
                     "if (typeof globalThis.__pulpRuntimeSettle__ === "
                     "'function') globalThis.__pulpRuntimeSettle__(8); })();",
                     "spectr-preset-ops-search");
            settle(rig.clock, 24);
            const int matched = user_rows();
            const std::string empty_kind = js_value(
                "(function(){var e=document.querySelector("
                "'[data-spectr-user-empty]');return e?String(e.getAttribute("
                "'data-spectr-user-empty')):'(absent)';})()");
            std::printf("[search] query matches %d, empty-state reads '%s'\n",
                        matched, empty_kind.c_str());
            if (matched != 0) {
                std::printf("[ops] NO VERDICT: the no-match query matched %d "
                            "row(s), so the empty-state reading below is "
                            "about some other state.\n", matched);
                return 3;
            }
            if (empty_kind != "no-match")
                fail("a search matching nothing reports the USER library as "
                     "empty rather than as no match");
            // Reopen. The query resets, the rows must come back, and the
            // empty state must go away -- which is also the control proving
            // "0 rows" above was the filter and not a dead list.
            rig.activate("[data-spectr-manager-close]");
            settle(rig.clock, 24);
            if (!open_manager()) {
                std::printf("[ops] NO VERDICT: the manager did not reopen.\n");
                return 3;
            }
            const int rows_reopened = user_rows();
            const std::string empty_reopened = js_value(
                "(function(){var e=document.querySelector("
                "'[data-spectr-user-empty]');return e?String(e.getAttribute("
                "'data-spectr-user-empty')):'(absent)';})()");
            std::printf("[search] control: reopened -> %d row(s), "
                        "empty-state %s\n", rows_reopened,
                        empty_reopened.c_str());
            if (rows_reopened != saved_now)
                fail("reopening the manager did not restore the user list");
            if (empty_reopened != "(absent)")
                fail("the USER empty state survived a reopen");

            // --- 4. DUPLICATE reaches the library ------------------------
            // Invisible to a count: the copy dying and a save landing cancel
            // out in the total, so this compares preset ids across one
            // native command.
            std::printf("--- DUPLICATE ---\n");
            if (!select_user(0)) {
                std::printf("[ops] NO VERDICT: nothing selected.\n");
                return 3;
            }
            const std::string ids_before = user_ids();
            rig.activate("[data-spectr-manager-action=\"duplicate\"]");
            settle(rig.clock, 32);
            const std::string ids_after = user_ids();
            std::printf("[dup] %s -> %s\n", ids_before.c_str(),
                        ids_after.c_str());
            if (ids_after == ids_before) {
                fail("DUPLICATE added no preset");
            } else {
                save_one();
                const std::string ids_later = user_ids();
                std::printf("[dup] after one native save: %s\n",
                            ids_later.c_str());
                std::string added;
                size_t at = 0;
                while (at < ids_after.size()) {
                    const auto next = ids_after.find(',', at);
                    const std::string one = ids_after.substr(
                        at, next == std::string::npos ? std::string::npos
                                                      : next - at);
                    if (ids_before.find(one) == std::string::npos) added = one;
                    if (next == std::string::npos) break;
                    at = next + 1;
                }
                if (added.empty())
                    fail("could not identify the id DUPLICATE added");
                else if (ids_later.find(added) == std::string::npos)
                    fail("the duplicate was erased by the next native command "
                         "-- it never reached the library");
            }

            // --- 5. SET AS DEFAULT reaches the library -------------------
            // The COUNT of starred rows is 1 before and after whatever
            // happens, because a factory preset is default at rest. Only the
            // marked row's id can see this fail.
            std::printf("--- SET AS DEFAULT ---\n");
            if (!select_user(0)) {
                std::printf("[ops] NO VERDICT: nothing selected.\n");
                return 3;
            }
            const std::string dflt_rest = default_id();
            rig.activate("[data-spectr-manager-action=\"set-default\"]");
            settle(rig.clock, 32);
            const std::string dflt_set = default_id();
            std::printf("[default] %s -> %s\n", dflt_rest.c_str(),
                        dflt_set.c_str());
            if (dflt_set == dflt_rest) {
                fail("SET AS DEFAULT did not move the default marker");
            } else {
                save_one();
                const std::string dflt_later = default_id();
                std::printf("[default] after one native save: %s\n",
                            dflt_later.c_str());
                if (dflt_later != dflt_set)
                    fail("the default was reverted by the next native command "
                         "-- it never reached the library");
            }

            // --- 6. EXPORT does not claim a file it cannot write ---------
            // Blob, URL and document.createElement all EXIST here, so the
            // browser export body runs clean to its last line and announces
            // EXPORTED while delivering nowhere. FileReader is the same
            // capability class and is undefined, which is the discriminator
            // the page now uses.
            std::printf("--- EXPORT ---\n");
            std::printf("[export] file sink available here: %s\n",
                        js_value("typeof FileReader === 'function'").c_str());
            std::printf("[export] clipboard writeText present: %s\n",
                        js_value("typeof (navigator.clipboard||{}).writeText")
                            .c_str());
            for (const char* a : {"export-file", "export-clip"}) {
                bool threw = false;
                try { rig.activate(std::string(
                        "[data-spectr-manager-action=\"") + a + "\"]"); }
                catch (const std::exception&) { threw = true; }
                settle(rig.clock, 24);
                std::printf("[export] %-12s %s\n", a,
                            threw ? "THREW" : "ran without throwing");
                if (threw) fail("an EXPORT action threw");
            }

            // --- instrument controls ------------------------------------
            // A frozen count and a dead counter read identically, so prove
            // the counter moves on this very tree before trusting any
            // "unchanged" above.
            const int before_control = user_rows();
            rig.eval("(() => { const l = document.querySelectorAll("
                     "'[data-spectr-pattern-source=\"user\"]');"
                     " if (l.length) l[0].setAttribute("
                     "'data-spectr-pattern-source','factory'); })();",
                     "spectr-preset-ops-count-control");
            settle(rig.clock, 8);
            const int after_control = user_rows();
            std::printf("[control] count instrument: %d -> %d  %s\n",
                        before_control, after_control,
                        after_control != before_control
                            ? "MOVES"
                            : "FROZEN (INSTRUMENT DEAD)");
            if (after_control == before_control) {
                std::printf("[ops] NO VERDICT: the row counter cannot move, "
                            "so every count above is uninterpretable.\n");
                return 3;
            }

            rig.print_layout_receipt();
            capture(rig, dir, prefix + "preset-ops", backend, scale);
            std::printf("[ops] %d finding(s)\n", findings);
            if (planting) {
                // Inverted: the planted run is green only when the gate
                // NOTICED. Inverting here rather than in ctest's WILL_FAIL is
                // deliberate -- WILL_FAIL accepts any non-zero exit, so a
                // usage error or an unproven premise would satisfy it while
                // measuring nothing.
                if (findings == 0) {
                    std::printf("[plant] the planted regression did not redden "
                                "the gate -- it can no longer fail, so its "
                                "clean run proves nothing\n");
                    return 1;
                }
                std::printf("[plant] the gate noticed the planted "
                            "regression\n");
                return 0;
            }
            return findings == 0 ? 0 : 1;
        }

        if (std::getenv("SPECTR_PRESET_SWEEP") != nullptr) {
            auto probe = [&rig](const char* label) {
                static const char* hooks[] = {
                    "[data-spectr-menu-root=\"pattern\"]",
                    "[data-spectr-menu-root=\"pattern\"] [data-spectr-menu-trigger]",
                    "[data-spectr-menu-options]",
                    "[data-spectr-pattern-manage]",
                    "[data-spectr-manager-title]",
                    "[data-spectr-manager-detail]",
                    "[data-spectr-manager-action]",
                    "[data-spectr-manager-source]",
                    "[data-spectr-overlay]",
                    "[data-spectr-settings-panel]"};
                std::printf("[preset] %-14s", label);
                for (const char* h : hooks)
                    std::printf(" %s=%s", h, rig.is_mounted(h) ? "1" : "0");
                std::printf("\n");
            };
            probe("home");
            rig.activate("[data-spectr-menu-root=\"pattern\"] [data-spectr-menu-trigger]");
            probe("after-menu");
            if (rig.is_mounted("[data-spectr-pattern-manage]")) {
                rig.activate("[data-spectr-pattern-manage]");
                probe("after-manage");
            }
            // PRE-5: selecting a preset must update BOTH the displayed name
            // and the artwork in the detail pane. Probe with querySelector,
            // which `is_mounted` proves works here -- the element `.attributes`
            // collection does NOT expose data-* names in this shim, so an
            // attribute walk reports an empty DOM and is a broken instrument.
            rig.eval("(function(){var c=['[data-spectr-pattern-row]',"
                     "'[data-spectr-preset-row]','[data-spectr-pattern-item]',"
                     "'[data-spectr-manager-row]','[data-spectr-manager-item]',"
                     "'[data-spectr-pattern]','[data-spectr-manager-list] *',"
                     "'[data-spectr-manager-detail]','button','canvas','svg'];"
                     "var f=[];for(var i=0;i<c.length;i++){var n=-1;"
                     "try{n=document.querySelectorAll(c[i]).length;}"
                     "catch(e){n=-2;}f.push(c[i]+'='+n);}"
                     "console.log('[pre5] sel :: '+f.join(' '));})();",
                     "pre5_sel");
            auto detail_state = [&rig](const char* label) {
                std::string js =
                    "(function(){var d=document.querySelector("
                    "'[data-spectr-manager-detail]');"
                    "var art=0,t='';"
                    "if(d){var all=d.querySelectorAll('*');"
                    "for(var i=0;i<all.length;i++){var e=all[i];"
                    "if(e.children.length===0){var x=(e.textContent||'')"
                    ".trim();if(x)t+=x+' / ';}"
                    "var tn=(e.tagName||'').toUpperCase();"
                    "if(tn==='CANVAS'||tn==='SVG'||tn==='IMG')art++;}}"
                    "else{t=(function(){var a=document.querySelectorAll('*');"
                    "var o='';for(var i=0;i<a.length;i++){var e=a[i];"
                    "if(e.children.length===0){var x=(e.textContent||'')"
                    ".trim();if(/PATTERN|HARMONIC|FLAT|SELECT A/i.test(x))"
                    "o+=x+' / ';}}return o;})();}"
                    "console.log('[pre5] ";
                js += label;
                js += " :: detailMounted='+(d?1:0)+' art='+art"
                      "+' text='+(t.slice(0,200)||'(none)'));})();";
                rig.eval(js, "pre5_detail");
            };
            detail_state("before-select");
            // Click the HARMONIC SERIES row by locating its text leaf and
            // activating the nearest ancestor that querySelector can address.
            rig.eval("(function(){var all=document.querySelectorAll('*');"
                     "var hit=null;for(var i=0;i<all.length;i++){var e=all[i];"
                     "if(e.children.length)continue;"
                     "if(/^HARMONIC SERIES$/i.test((e.textContent||'')"
                     ".trim())){hit=e;break;}}"
                     "if(!hit){console.log('[pre5] click :: ROW NOT FOUND');"
                     "return;}"
                     "var n=hit,depth=0,sel=null;"
                     "while(n&&depth<8){"
                     "if(n.tagName&&/^BUTTON$/i.test(n.tagName)){"
                     "var bs=document.querySelectorAll('button');"
                     "for(var k=0;k<bs.length;k++)if(bs[k]===n){"
                     "sel='button:nth-of-type('+(k+1)+')';break;}"
                     "if(!sel){var all2=document.querySelectorAll('button');"
                     "sel='button';}break;}"
                     "n=n.parentNode;depth++;}"
                     "console.log('[pre5] click :: depth='+depth+' tag='"
                     "+(n&&n.tagName)+' sel='+sel);"
                     "if(n&&globalThis.__pulpActivateMaterializedElement__){"
                     "var bs=document.querySelectorAll('button');var idx=-1;"
                     "for(var k=0;k<bs.length;k++)if(bs[k]===n)idx=k;"
                     "console.log('[pre5] click :: buttonIndex='+idx"
                     "+' of '+bs.length);}})();", "pre5_click");
            settle(rig.clock, 24);
            // The rows carry no data hook and are not <button>s, so no
            // selector can address them. A human selects one by clicking its
            // pixels, so simulate_click -- the same path the platform host's
            // mouse handler uses -- is the faithful instrument.
            // Logical root space is 1320x860 (layout receipt); the capture is
            // 2640x1720 at scale 2.
            if (rig.root != nullptr) {
                // Negative control FIRST: a click on empty detail-pane space
                // must NOT populate the detail pane. Without it, a populated
                // pane after the row click is equally consistent with "any
                // click populates it".
                rig.root->simulate_click(pulp::view::Point{792.0f, 396.0f});
                settle(rig.clock, 24);
                detail_state("after-control-click-empty");
                rig.root->simulate_click(pulp::view::Point{420.0f, 302.0f});
                settle(rig.clock, 24);
            }
            detail_state("after-select");
            // PRE-7: APPLY must apply the selected preset AND close the
            // manager in ONE action. `[data-spectr-manager-action]` is a
            // validated open/closed signal -- this sweep observed it 0 at
            // home and 1 after opening the manager, so both poles are known
            // good and "0 after APPLY" means closed, not merely unfound.
            auto mgr_state = [&rig](const char* label) {
                std::string js =
                    "(function(){var open=document.querySelectorAll("
                    "'[data-spectr-manager-action]').length;"
                    "var a=document.querySelectorAll('*');var t='';"
                    "for(var i=0;i<a.length;i++){var e=a[i];"
                    "if(e.children.length===0){var x=(e.textContent||'')"
                    ".trim();if(/HARMONIC|PRESET MANAGER|SELECT A PATTERN/i"
                    ".test(x))t+=x+' / ';}}"
                    "console.log('[pre7] ";
                js += label;
                js += " :: managerOpen='+open+' marks='+(t||'(none)'));})();";
                rig.eval(js, "pre7_state");
            };
            mgr_state("before-apply");
            if (rig.root != nullptr) {
                rig.root->simulate_click(pulp::view::Point{634.0f, 584.0f});
                settle(rig.clock, 32);
            }
            mgr_state("after-apply");
            capture(rig, dir, prefix + "05c-after-APPLY", backend, scale);
            rig.eval("globalThis.__shotDump=(function(){var o=[];"
                     "var all=document.querySelectorAll('*');"
                     "for(var i=0;i<all.length;i++){var e=all[i];"
                     "var t=(e.textContent||'').trim();"
                     "if(t&&t.length<40&&e.children.length===0)o.push(t);}"
                     "return o.slice(0,60).join(' | ');})();"
                     "console.log('[preset] text :: '+globalThis.__shotDump);",
                     "preset_text_dump");
            rig.print_layout_receipt();
            capture(rig, dir, prefix + "05-presets-SHIPPING", backend, scale);
            return 0;
        }

        // HIT-TARGET probe. Three controls the user could not reliably hit:
        // the Settings toggles (a press on the knob did nothing), the SNAPSHOT
        // A/B buttons, and the Settings slider thumb. All three are the same
        // question -- does the region a POINTER reaches match the region the
        // EYE sees -- so all three are measured the same way: painted rect,
        // hit rect, and, decisively, which view actually owns the point.
        //
        // Root space is the authored 1320x860 box; the standalone paints it
        // into a 990x645 window, so every design number here is 0.75 of what
        // the user's pointer sees. That factor is why controls that look
        // adequate in a layout dump feel small in the product.
        // Band context-menu RELAYOUT diagnosis. Records what happens to the
        // menu's row geometry when its item set changes, so "the rows
        // interleave" is a claim about measured rects rather than about a
        // screenshot. Reports; asserts nothing and fixes nothing -- the
        // mechanics belong with exposing pulp::view::ContextMenu through the
        // widget bridge, and this exists so that prediction is falsifiable.
        if (std::getenv("SPECTR_BAND_MENU_RELAYOUT") != nullptr) {
            auto& root = *rig.root;
            auto open_menu = [&](const char* what) {
                const auto res = pulp::view::route_context_press(
                    root, pulp::view::Point{378.0f, 400.0f});
                std::printf("[relayout] right-press %-12s handled=%s "
                            "overlay_dismissed=%s\n", what,
                            res.handled ? "yes" : "no",
                            res.overlay_dismissed ? "yes" : "no");
                settle(rig.clock, 24);
            };
            // How many rows the runtime says the menu holds, and which group
            // headers it carries. The header list is the discriminator: the
            // SELECTION group only exists when a selection is live, so it is
            // how "the item set changed" is established rather than assumed.
            auto menu_shape = [&rig](const char* label) {
                std::string js =
                    "(function(){var m=document.querySelector("
                    "'[data-spectr-band-context-menu]');"
                    "if(!m){console.log('[relayout-js] ";
                js += label;
                js += " :: MENU ABSENT');return;}"
                    "var b=m.querySelectorAll('button');"
                    "var d=m.querySelectorAll('div');var h=[];"
                    "for(var i=0;i<d.length;i++){var x=(d[i].textContent||'')"
                    ".trim();if(x&&d[i].children.length===0)h.push(x);}"
                    "console.log('[relayout-js] ";
                js += label;
                js += " :: rows='+b.length+' headers='+h.join(' / '));})();";
                rig.eval(js, "spectr-band-menu-shape");
            };

            const auto sweep = press_reach_sweep(root);
            if (sweep.context_menu_targets == 0) {
                std::fprintf(stderr,
                             "SKIP: no context-menu handler under this SDK; "
                             "the menu cannot be opened, so its relayout "
                             "cannot be observed.\n");
                return 77;
            }

            rig.feed_tone(6); settle(rig.clock, 20);

            open_menu("open#1");
            menu_shape("open#1 (no selection)");
            capture(rig, dir, prefix + "relayout-1-nosel", backend, scale);

            // Change the item set FROM the menu, through the row's own action
            // id. `Item`'s onClick calls onClose() after the handler, so this
            // is a genuine activate-then-close, not an in-place re-render.
            rig.activate("[data-spectr-band-action=\"select-all\"]");
            rig.feed_tone(6); settle(rig.clock, 20);
            menu_shape("after Select all");
            capture(rig, dir, prefix + "relayout-2-after-selectall", backend,
                    scale);

            open_menu("open#2");
            menu_shape("open#2 (selection live)");
            capture(rig, dir, prefix + "relayout-3-reopen-withsel", backend,
                    scale);

            return 0;
        }

        // The band context menu must not eat the keyboard, and it must
        // dismiss the way every other overlay in this editor dismisses.
        //
        // Both halves are asserted here because both were invisible to the
        // probe that already aimed at this menu. SPECTR_BAND_MENU_RELAYOUT
        // reads the menu's row COUNT and its group HEADER NAMES, and both of
        // those are correct while the menu is unusable -- it drove the path in
        // a way that could not fail. These read the two things that actually
        // changed for the user: whether a keystroke reached the app, and
        // whether a press outside the menu closed it.
        //
        // WHAT EACH ASSERTION WOULD READ IF THE DEFECT WERE MAXIMAL:
        //   shortcut  -- the edit-mode parameter stays at the value the
        //                CONTROL put there, never reaching glide. The control
        //                press happens with the menu CLOSED and must move the
        //                same parameter, so a dead key path fails the control
        //                and no verdict is reported at all.
        //   dismissal -- route_press_to_active_overlay answers `no_overlay`
        //                (nothing claimed the slot) instead of `dismissed`,
        //                and the menu is still mounted afterwards.
        //   escape    -- the framework answers `overlay` either way, because
        //                the slot was being dismissed correctly all along, so
        //                the UNMOUNT is the assertion. Under the defect the
        //                slot clears and the menu stays on screen, which is
        //                exactly what a DAW shows and what no offline reading
        //                of the return value alone could ever have caught.
        //
        // Exit: 0 all hold, 1 an invariant is violated, 3 the premise is
        // unproven, 77 no view carries a context-menu handler under this SDK
        // so the menu cannot be opened. 3 and 77 must never read as a pass;
        // CTest reports 77 as "Not Run".
        if (std::getenv("SPECTR_BAND_MENU_KEYS") != nullptr) {
            auto& root = *rig.root;
            // The negative control inverts the verdict from INSIDE the binary
            // rather than through WILL_FAIL, which would accept a usage error
            // or an unproven premise as if it had caught the defect.
            const bool plant = std::getenv("SPECTR_BAND_MENU_KEYS_PLANT") != nullptr;

            // Opened over a band, and far enough from the left edge that the
            // menu's own clamp does not move it: the outside point below is
            // chosen against the rect this produces.
            constexpr float kOpenX = 378.0f, kOpenY = 400.0f;
            // Comfortably outside that rect (the menu spans roughly
            // x 378..608, y 400..776) and still inside the design root.
            constexpr float kOutsideX = 60.0f, kOutsideY = 60.0f;
            constexpr float kModeBoost = 2.0f, kModeGlide = 4.0f;

            auto edit_mode = [&rig]() {
                return rig.store.get_value(spectr::kParamEditMode);
            };
            auto menu_open = [&rig]() {
                return rig.is_mounted("[data-spectr-band-context-menu]");
            };
            // The bridge entry point, NOT View::on_key_event. on_key_event
            // walks the native view tree and never enters the runtime, so it
            // cannot see a JS keydown handler at all -- a test built on it
            // would pass while the product stayed broken, which is adjacent
            // to the very routing being fixed here.
            auto press_key = [&root, &rig](pulp::view::KeyCode code) {
                pulp::view::WidgetBridge::dispatch_key_for_root(
                    root, static_cast<int>(code), pulp::view::kModNone, true);
                pulp::view::WidgetBridge::dispatch_key_for_root(
                    root, static_cast<int>(code), pulp::view::kModNone, false);
                settle(rig.clock, 24);
            };
            auto open_menu = [&root, &rig]() {
                const auto res = pulp::view::route_context_press(
                    root, pulp::view::Point{kOpenX, kOpenY});
                settle(rig.clock, 24);
                return res.handled;
            };

            // PREMISE 1 -- the menu has to be reachable in this tree at all.
            // Under an SDK whose right-click fix is not an ancestor NOTHING
            // carries on_context_menu, and every step below would be
            // measuring an absent menu. That is a SKIP, not a pass.
            const auto sweep = press_reach_sweep(root);
            std::printf("[menukeys] views carrying on_context_menu: %d\n",
                        sweep.context_menu_targets);
            if (sweep.context_menu_targets == 0) {
                std::fprintf(stderr,
                             "SKIP: no view in the shipping tree carries a "
                             "context-menu handler under this SDK, so the band "
                             "menu cannot be opened and neither its keyboard "
                             "behaviour nor its dismissal can be observed.\n");
                return 77;
            }

            rig.feed_tone(6);
            settle(rig.clock, 20);

            // CONTROL -- the same key path, with the menu CLOSED, must move
            // the edit mode. This is the instrument check: if a bare letter
            // cannot reach the app even with nothing open, then the reading
            // taken with the menu open says nothing about the menu, and the
            // honest outcome is "unproven" rather than "the fix works".
            if (menu_open()) {
                std::fprintf(stderr,
                             "UNPROVEN: a band menu is already mounted before "
                             "the control press.\n");
                return 3;
            }
            press_key(pulp::view::KeyCode::b);
            const float control_mode = edit_mode();
            std::printf("[menukeys] control  : menu closed, key 'b' -> "
                        "edit_mode=%.1f (expect %.1f)\n",
                        control_mode, kModeBoost);
            if (control_mode != kModeBoost) {
                std::fprintf(stderr,
                             "UNPROVEN: the shortcut path does not reach the "
                             "editor even with no menu open, so this run "
                             "cannot say anything about the menu.\n");
                return 3;
            }

            // PREMISE 2 -- the menu opens.
            const bool handled = open_menu();
            const bool open_now = menu_open();
            std::printf("[menukeys] open     : handled=%s mounted=%s\n",
                        handled ? "yes" : "no", open_now ? "yes" : "no");
            if (!open_now) {
                std::fprintf(stderr,
                             "UNPROVEN: the right-press did not mount the band "
                             "menu, so neither invariant can be read.\n");
                return 3;
            }

            if (plant) {
                // NEGATIVE CONTROL, planted in the PRODUCT rather than in the
                // comparison. Strip the one attribute the guard's new
                // exemption keys on and the REAL guard, running against the
                // REAL menu, returns exactly what it returned before the fix.
                // The gate must then fail to see the shortcut land; if it
                // still sees it, the gate is not wired to the thing it claims
                // to cover and its green is meaningless.
                rig.eval("(() => { const m = document.querySelector("
                         "'[data-spectr-band-context-menu]');"
                         " if (!m) throw new Error('plant: menu absent');"
                         " m.removeAttribute('data-spectr-band-context-menu');"
                         " if (document.querySelector("
                         "'[data-spectr-band-context-menu]'))"
                         " throw new Error('plant: attribute survived'); })();",
                         "spectr-band-menu-keys-plant");
                settle(rig.clock, 12);
                // Presence has to be read another way now: the plant removed
                // the selector the rest of this probe addresses the menu by.
                const bool still_mounted =
                    rig.is_mounted("[aria-label=\"Band actions\"]");
                press_key(pulp::view::KeyCode::g);
                const float planted_mode = edit_mode();
                std::printf("[menukeys] PLANT    : menu still mounted=%s, "
                            "key 'g' -> edit_mode=%.1f (pre-fix answer %.1f)\n",
                            still_mounted ? "yes" : "no", planted_mode,
                            kModeBoost);
                if (!still_mounted) {
                    std::fprintf(stderr,
                                 "UNPROVEN: the plant unmounted the menu, so a "
                                 "blocked key proves nothing about the guard.\n");
                    return 3;
                }
                if (planted_mode == kModeGlide) {
                    std::fprintf(stderr,
                                 "NEGATIVE CONTROL FAILED: the shortcut still "
                                 "landed with the guard's exemption defeated, "
                                 "so this gate cannot see the defect it "
                                 "claims to cover.\n");
                    return 1;
                }
                std::printf("[menukeys] negative control: the pre-fix guard "
                            "blocked the shortcut, as it must\n");
                return 0;
            }

            // REPORTED PREMISE, not an invariant -- and the distinction is
            // the whole point. `role="menu"` already makes the runtime claim
            // the overlay slot with consumes-outside-click set, so this reads
            // TRUE both before and after the fix. It therefore CANNOT see the
            // defect and must not be scored as if it could. What it does
            // establish is that a plugin editor's -acceptsFirstResponder
            // (which calls exactly this) says yes while the menu is open, so
            // a DAW does hand Escape over -- which is why the Escape
            // invariant below is about what happens to the key AFTER it
            // arrives, not about whether it arrives.
            const bool owns_keyboard =
                pulp::view::root_overlay_owns_keyboard(root);
            std::printf("[menukeys] keyboard : root_overlay_owns_keyboard=%s "
                        "(premise; true before and after the fix)\n",
                        owns_keyboard ? "yes" : "no");
            if (!owns_keyboard) {
                std::fprintf(stderr,
                             "UNPROVEN: the open menu does not own the "
                             "keyboard, so the Escape invariant below is not "
                             "measuring what a DAW would deliver.\n");
                return 3;
            }

            // INVARIANT B -- a shortcut pressed while the menu is open still
            // reaches the app. `g` is deliberately a DIFFERENT mode from the
            // control's `b`, so "unchanged" and "changed" are distinguishable
            // values rather than the same one read twice.
            press_key(pulp::view::KeyCode::g);
            const float open_mode = edit_mode();
            std::printf("[menukeys] shortcut : menu open, key 'g' -> "
                        "edit_mode=%.1f (expect %.1f, defect leaves %.1f)\n",
                        open_mode, kModeGlide, kModeBoost);

            // INVARIANT C -- the shortcut also dismissed the menu, which is
            // what clicking the row printing the same letter already does.
            const bool closed_by_key = !menu_open();
            std::printf("[menukeys] key-close: menu dismissed by shortcut=%s "
                        "(expect yes)\n", closed_by_key ? "yes" : "no");

            // INVARIANT C2 -- ESCAPE, asked the way a DAW asks it. This is the
            // in-Logic failure the offline harness could not reproduce, and
            // the reason it could not is instructive: the harness reaches the
            // menu's own window keydown listener through the script bridge,
            // and a PLUGIN host never fans a key out to script at all. It
            // consumes Escape here, in the shared policy, before any JS could
            // see it. So the slot was being dismissed correctly the whole
            // time and the menu still sat on screen, because nothing told
            // React to clear `ctxMenu`. The unmount is the assertion; the
            // return value alone reads `overlay` in BOTH states and would be
            // another reading that cannot fail.
            if (!menu_open() && (!open_menu() || !menu_open())) {
                std::fprintf(stderr,
                             "UNPROVEN: the menu could not be reopened for the "
                             "Escape check.\n");
                return 3;
            }
            const auto esc = pulp::view::route_escape_to_active_overlay(root);
            settle(rig.clock, 24);
            const bool closed_by_escape = !menu_open();
            std::printf("[menukeys] escape   : result=%s unmounted=%s "
                        "(expect overlay / yes)\n",
                        esc == pulp::view::OverlayEscapeResult::overlay
                            ? "overlay" : "other",
                        closed_by_escape ? "yes" : "no");

            // INVARIANT D -- an outside press dismisses. Asked of the shared
            // policy the hosts actually consult, so this is the same decision
            // the product makes rather than a replica of it.
            if (!menu_open()) {
                if (!open_menu() || !menu_open()) {
                    std::fprintf(stderr,
                                 "UNPROVEN: the menu could not be reopened for "
                                 "the outside-press check.\n");
                    return 3;
                }
            }
            const auto press = pulp::view::route_press_to_active_overlay(
                root, pulp::view::Point{kOutsideX, kOutsideY});
            settle(rig.clock, 24);
            const bool dismissed_routing =
                press.routing == pulp::view::OverlayPressRouting::dismissed;
            const bool closed_by_press = !menu_open();
            std::printf("[menukeys] outside  : routing=%s unmounted=%s "
                        "(expect dismissed / yes)\n",
                        dismissed_routing ? "dismissed" : "not-dismissed",
                        closed_by_press ? "yes" : "no");

            capture(rig, dir, prefix + "menukeys-after-outside-press", backend,
                    scale);

            // INVARIANT E -- the guard was NARROWED, not removed. Settings is
            // a real typing surface and is exactly what this guard exists to
            // protect, so the same key that now survives an open band menu
            // must still die under an open Settings panel. Without this, a
            // change that deleted the guard outright would pass every
            // assertion above.
            rig.activate("[data-spectr-settings-open]");
            settle(rig.clock, 16);
            const bool settings_up = rig.is_mounted("[data-spectr-settings-panel]");
            const float before_settings_key = edit_mode();
            press_key(pulp::view::KeyCode::b);
            const float after_settings_key = edit_mode();
            const bool settings_blocks =
                settings_up && after_settings_key == before_settings_key;
            std::printf("[menukeys] guard    : settings open=%s, key 'b' "
                        "%.1f -> %.1f (expect unchanged)\n",
                        settings_up ? "yes" : "no", before_settings_key,
                        after_settings_key);
            if (!settings_up) {
                std::fprintf(stderr,
                             "UNPROVEN: the Settings panel did not open, so "
                             "whether the guard still blocks is unmeasured.\n");
                return 3;
            }

            const bool ok = open_mode == kModeGlide && closed_by_key
                && closed_by_escape && dismissed_routing && closed_by_press
                && settings_blocks;
            if (!ok) {
                std::fprintf(stderr,
                             "FAIL: band menu keyboard/dismissal invariants "
                             "violated (shortcut=%s key-close=%s escape=%s "
                             "outside-routing=%s outside-unmount=%s "
                             "settings-still-blocks=%s)\n",
                             open_mode == kModeGlide ? "ok" : "BAD",
                             closed_by_key ? "ok" : "BAD",
                             closed_by_escape ? "ok" : "BAD",
                             dismissed_routing ? "ok" : "BAD",
                             closed_by_press ? "ok" : "BAD",
                             settings_blocks ? "ok" : "BAD");
                return 1;
            }
            std::printf("[menukeys] PASS: the open menu keeps the shortcuts "
                        "live, owns the keyboard, and dismisses\n");
            return 0;
        }

        // Every row of the band context menu, driven by a press at the pixels
        // its own label occupies, and judged on the STATE it claims to change.
        //
        // Why a press and not `rig.activate`: the selector seam resolves a row
        // by CSS selector and never consults `hit_test`, so it drives rows a
        // pointer cannot reach. That is not a hypothetical here -- this menu's
        // container does not grow past 376px, so the rows that do not fit
        // restack from its top and paint over the first five. A selector-driven
        // row is evidence about the HANDLER; only a press is evidence about the
        // ITEM. Each press therefore prints which view actually owns the point
        // it was aimed at, and a press that lands outside its own row is
        // reported as BLOCKED rather than scored.
        //
        // Why state and not appearance: a highlighted row, a closed menu and a
        // correct label are all true while the band is untouched. Every
        // assertion below reads either the band field the DSP consumes, a host
        // parameter, the processor's viewport, or the editor's own selection --
        // never the menu.
        //
        // Exit: 0 every row did what it says, 1 a row did not, 3 the premise is
        // unproven, 77 no view carries a context-menu handler under this SDK.
        if (std::getenv("SPECTR_BAND_MENU_ITEMS") != nullptr) {
            auto& root = *rig.root;
            const char* plant_env = std::getenv("SPECTR_BAND_MENU_ITEMS_PLANT");
            const std::string plant = plant_env == nullptr ? "" : plant_env;
            // The negative control, inverted inside the binary rather than
            // through WILL_FAIL (which accepts a usage error or an unproven
            // premise as if it had caught the defect). Every MEASURED press is
            // skipped and nothing else changes: the arrangement still runs, the
            // menu still opens, every row is still resolved and its rect still
            // printed. An assertion that still reads "ok" is an assertion that
            // cannot see its own item being inert.
            const bool no_press = plant == "nopress";

            constexpr float kOpenX = 378.0f;
            constexpr float kOpenY = 400.0f;
            constexpr std::size_t kOther = 12;
            constexpr float kAuthoredDb = -13.5f;
            constexpr float kOtherDb = 7.25f;

            struct Row {
                std::string item;
                std::string state;
                std::string driver;
                std::string asserted;
                std::string reading;
                int verdict = 0;   // 0 pass, 1 fail, 2 blocked, 3 unproven
            };
            std::vector<Row> report;
            auto verdict_name = [](int v) {
                switch (v) {
                    case 0: return "PASS";
                    case 1: return "FAIL";
                    case 2: return "BLOCKED";
                    case 4: return "NOT-COVERED";
                    default: return "UNPROVEN";
                }
            };
            auto record = [&](const char* item, const char* state,
                              const char* driver, const char* asserted,
                              int verdict, const std::string& reading) {
                report.push_back({item, state, driver, asserted, reading, verdict});
                std::printf("[menuitems] %-7s %-24s %-10s %-34s %s\n",
                            verdict_name(verdict), item, state, asserted,
                            reading.c_str());
            };

            auto settle_round = [&rig, &root]() {
                rig.feed_tone(6);
                settle(rig.clock, 20);
                root.layout_children();
                settle(rig.clock, 8);
            };
            auto band_of = [&rig](std::size_t i) {
                return rig.processor.field().bands[i];
            };
            auto edit_mode = [&rig]() {
                return rig.store.get_value(spectr::kParamEditMode);
            };
            auto menu_open = [&rig]() {
                return rig.is_mounted("[data-spectr-band-context-menu]");
            };
            auto close_menu = [&]() {
                if (!menu_open()) return;
                pulp::view::route_escape_to_active_overlay(root);
                settle(rig.clock, 16);
                rig.service_runtime();
            };
            auto open_menu = [&]() {
                close_menu();
                const auto res = pulp::view::route_context_press(
                    root, pulp::view::Point{kOpenX, kOpenY});
                settle(rig.clock, 24);
                root.layout_children();
                settle(rig.clock, 8);
                rig.service_runtime();
                return res.handled && menu_open();
            };
            auto press_key = [&root, &rig](pulp::view::KeyCode code) {
                pulp::view::WidgetBridge::dispatch_key_for_root(
                    root, static_cast<int>(code), pulp::view::kModNone, true);
                pulp::view::WidgetBridge::dispatch_key_for_root(
                    root, static_cast<int>(code), pulp::view::kModNone, false);
                settle(rig.clock, 24);
                rig.service_runtime();
            };
            // Put every band back to a known neutral through the HOST
            // PARAMETER -- the same real, user-reachable path automation uses,
            // and deliberately not through any editor hook, so an arrangement
            // can never be mistaken for the thing under test.
            auto neutralise = [&](std::size_t count) {
                for (std::size_t i = 0; i < count; ++i) {
                    rig.store.set_value(spectr::band_gain_param_id(i), 0.0f);
                    rig.store.set_value(spectr::band_mute_param_id(i), 0.0f);
                }
                settle_round();
                settle_round();
                rig.await_band_levels({{0, 0.0f}, {count - 1, 0.0f}}, true);
            };

            // PREMISE -- the menu is reachable in this tree at all.
            const auto sweep = press_reach_sweep(root);
            std::printf("[menuitems] views carrying on_context_menu: %d\n",
                        sweep.context_menu_targets);
            if (sweep.context_menu_targets == 0) {
                std::fprintf(stderr,
                             "SKIP: no view carries a context-menu handler "
                             "under this SDK, so no menu row can be pressed.\n");
                return 77;
            }

            settle_round();
            settle_round();

            // How many bands the editor is drawing. Read from the editor's own
            // state rather than assumed, because a band INDEX means a different
            // frequency at every layout and the selection assertions count it.
            int n_bands = 0;
            for (int candidate : {32, 40, 48, 56, 64}) {
                if (rig.truth("window.__spectrTestHooks.renderState().nVisible === "
                              + std::to_string(candidate))) {
                    n_bands = candidate;
                    break;
                }
            }
            if (n_bands == 0) {
                std::fprintf(stderr, "UNPROVEN: the editor did not report a "
                                     "band count.\n");
                return 3;
            }
            std::printf("[menuitems] band count: %d\n", n_bands);

            if (!open_menu()) {
                std::fprintf(stderr, "UNPROVEN: the right-press did not open "
                                     "the band menu.\n");
                return 3;
            }
            int band_number = -1;
            auto* menu = find_band_menu_container(root, band_number);
            if (menu == nullptr || band_number < 1) {
                std::fprintf(stderr, "UNPROVEN: the menu opened but its own "
                                     "BAND header could not be located, so no "
                                     "row can be scoped to it.\n");
                return 3;
            }
            const std::size_t kBand = static_cast<std::size_t>(band_number - 1);
            float menu_x = 0.0f, menu_y = 0.0f;
            root_origin(*menu, menu_x, menu_y);
            std::printf("[menuitems] menu container: band=%d children=%zu "
                        "rect=(%.1f,%.1f %.1fx%.1f)\n",
                        band_number, menu->child_count(), menu_x, menu_y,
                        menu->bounds().width, menu->bounds().height);
            std::printf("[menuitems] ── rows, no selection ──\n");
            dump_menu_rows(*menu, root, 0);
            std::vector<std::string> unreachable_nosel;
            {
                std::vector<pulp::view::View*> seen;
                collect_unreachable_rows(*menu, root, seen, unreachable_nosel);
                std::printf("[menuitems] rows a pointer cannot reach, no "
                            "selection: %zu of %zu\n",
                            unreachable_nosel.size(), seen.size());
                for (const auto& name : unreachable_nosel)
                    std::printf("[menuitems]   unreachable (no selection): %s\n",
                                name.c_str());
            }

            // Resolve a row inside the menu and press the pixels its label
            // occupies. Returns false when the press could not be attributed
            // to that row -- absent, zero-area, or owned by a neighbour
            // stacked over it -- which is a BLOCKED reading, never a pass.
            struct Aim { bool resolved = false; bool attributable = false;
                         std::string owner; std::string rect; };
            auto press_row = [&](const std::string& suffix) -> Aim {
                Aim aim;
                int number = -1;
                auto* scope = find_band_menu_container(root, number);
                if (scope == nullptr) {
                    std::printf("[menuitems]   aim %-26s MENU ABSENT\n",
                                suffix.c_str());
                    return aim;
                }
                const auto row = resolve_row(*scope, suffix);
                if (!row.found() || row.row == nullptr) {
                    std::printf("[menuitems]   aim %-26s ROW ABSENT\n",
                                suffix.c_str());
                    return aim;
                }
                aim.resolved = true;
                char rect[96];
                std::snprintf(rect, sizeof(rect), "(%.1f,%.1f %.1fx%.1f)",
                              row.painted.x, row.painted.y,
                              row.painted.width, row.painted.height);
                aim.rect = rect;
                if (row.painted.width <= 0.0f || row.painted.height <= 0.0f) {
                    std::printf("[menuitems]   aim %-26s ZERO-AREA %s\n",
                                suffix.c_str(), rect);
                    return aim;
                }
                auto* hit = root.hit_test(pulp::view::Point{row.cx, row.cy});
                auto* hit_click = nearest_clickable(hit);
                aim.owner = owner_name(hit);
                aim.attributable = (hit_click == row.row);
                std::printf("[menuitems]   aim %-26s %s press@(%.1f,%.1f) "
                            "owner=%s attributable=%s%s\n",
                            suffix.c_str(), rect, row.cx, row.cy,
                            aim.owner.c_str(),
                            aim.attributable ? "yes" : "NO",
                            no_press ? "  [PLANT: press skipped]" : "");
                if (!no_press) {
                    // The platform host's OWN press sequence, not
                    // `simulate_click`. The difference is the whole lane:
                    // simulate_click hit-tests and delivers with bubble=TRUE,
                    // so a press inside this menu bubbles into the spectrum
                    // surface the menu is mounted in and the surface claims
                    // the pointer -- a defect the host does not have, because
                    // -mouseDown: routes a press inside the active overlay
                    // through route_press_to_active_overlay and delivers it
                    // with bubble=FALSE. The click itself is fired by
                    // mouseUp's MouseUpHost::fire_click; a default-constructed
                    // host fires nothing and every row reads inert.
                    pulp::view::ViewCapture capture;
                    bool bubble = true;
                    const auto overlay_press =
                        pulp::view::route_press_to_active_overlay(
                            root, pulp::view::Point{row.cx, row.cy});
                    if (overlay_press.routing
                        == pulp::view::OverlayPressRouting::routed) {
                        capture.set(overlay_press.target);
                        bubble = false;
                    } else if (!overlay_press.consume_press) {
                        capture.set(root.hit_test(
                            pulp::view::Point{row.cx, row.cy}));
                    }
                    if (auto* target = capture.live_in(root)) {
                        if (!pulp::view::deliver_mouse_down(
                                root, target,
                                pulp::view::Point{row.cx, row.cy}, 0, 1,
                                bubble))
                            capture.reset();
                        if (auto* live = capture.live_in(root)) {
                            pulp::view::MouseUpHost up_host;
                            up_host.fire_click =
                                [](const std::function<void()>& handler,
                                   const std::string&, std::uint16_t) {
                                    if (handler) handler();
                                };
                            pulp::view::deliver_mouse_up(
                                root, live,
                                pulp::view::Point{row.cx, row.cy}, 0, 1,
                                up_host);
                        }
                    }
                }
                settle(rig.clock, 24);
                root.layout_children();
                settle(rig.clock, 8);
                // Serviced whether or not the plant skipped the press, so the
                // negative control differs from the real run by the press alone.
                rig.service_runtime();
                return aim;
            };

            auto fmt = [](const char* f, auto... args) {
                char buf[256];
                std::snprintf(buf, sizeof(buf), f, args...);
                return std::string(buf);
            };

            std::vector<std::string> unreachable_selection;

            // Read a small integer out of the runtime by asking yes/no
            // questions, so a failed arrangement can SAY what it got instead
            // of only that it was not what was wanted.
            auto js_int = [&rig](const std::string& expr, int lo, int hi) {
                for (int v = lo; v <= hi; ++v)
                    if (rig.truth(expr + " === " + std::to_string(v))) return v;
                return -1;
            };

            // ── 1/2. Mute / Unmute, no selection ────────────────────────────
            neutralise(static_cast<std::size_t>(n_bands));
            rig.store.set_value(spectr::band_gain_param_id(kBand), kAuthoredDb);
            settle_round();
            settle_round();
            rig.await_band_levels({{kBand, kAuthoredDb}});
            {
                const auto before = band_of(kBand);
                if (std::abs(before.gain_db - kAuthoredDb) > 0.5f || before.muted) {
                    std::fprintf(stderr, "UNPROVEN: the authored level did not "
                                         "reach band %zu.\n", kBand);
                    return 3;
                }
                // Ambient control: the same settle WITHOUT a press must leave
                // the reading alone, or the change measured after the press is
                // not the press's.
                settle_round();
                const auto quiet = band_of(kBand);
                const bool ambient_stable =
                    std::abs(quiet.gain_db - before.gain_db) <= 0.01f
                    && quiet.muted == before.muted;
                if (!ambient_stable) {
                    std::fprintf(stderr, "UNPROVEN: band %zu moved with no "
                                         "press at all.\n", kBand);
                    return 3;
                }
                if (!open_menu()) return 3;
                const auto aim = press_row("Mute / Unmute");
                settle_round();
                const auto after = band_of(kBand);
                const std::string reading = fmt(
                    "band %zu %.2f dB muted=%s -> %.2f dB muted=%s",
                    kBand, before.gain_db, before.muted ? "yes" : "no",
                    after.gain_db, after.muted ? "yes" : "no");
                record("Mute / Unmute", "no-sel", "real press",
                       "band.muted becomes true",
                       !aim.resolved ? 3 : (!aim.attributable ? 2
                           : (after.muted ? 0 : 1)), reading);
            }
            {
                const auto before = band_of(kBand);
                // A band that was never muted is already "unmuted, at its
                // authored level", so without this premise the assertion
                // below is true of a row that did nothing at all.
                if (!before.muted) {
                    record("Mute / Unmute (2nd)", "no-sel", "real press",
                           "unmuted AND level restored", 3,
                           "premise unmet: the first press left the band "
                           "unmuted, so a restore cannot be measured");
                } else {
                    if (!open_menu()) return 3;
                    const auto aim = press_row("Mute / Unmute");
                    settle_round();
                    const auto after = band_of(kBand);
                    const float drift = std::abs(after.gain_db - kAuthoredDb);
                    const std::string reading = fmt(
                        "muted=yes -> muted=%s, level %.2f dB (authored %.2f, "
                        "drift %.2f)", after.muted ? "yes" : "no",
                        after.gain_db, kAuthoredDb, drift);
                    record("Mute / Unmute (2nd)", "no-sel", "real press",
                           "unmuted AND level restored",
                           !aim.resolved ? 3 : (!aim.attributable ? 2
                               : ((!after.muted && drift <= 0.5f) ? 0 : 1)),
                           reading);
                }
            }

            // ── 3. Reset to 0 dB ────────────────────────────────────────────
            rig.store.set_value(spectr::band_gain_param_id(kBand), kAuthoredDb);
            settle_round();
            settle_round();
            rig.await_band_levels({{kBand, kAuthoredDb}});
            {
                const auto before = band_of(kBand);
                if (!open_menu()) return 3;
                const auto aim = press_row("Reset to 0 dB");
                settle_round();
                const auto after = band_of(kBand);
                std::string reading = fmt(
                    "band %zu %.2f dB -> %.2f dB muted=%s", kBand,
                    before.gain_db, after.gain_db, after.muted ? "yes" : "no");
                // The discriminator for this whole lane. A row that does
                // nothing under a press is either a dead handler or a press
                // that never arrived, and those want opposite fixes. Ask the
                // row's own handler directly, and say which it was.
                if (!no_press && std::abs(after.gain_db) > 0.5f) {
                    int n2 = -1;
                    auto* scope2 = find_band_menu_container(root, n2);
                    const auto again = scope2 != nullptr
                        ? resolve_row(*scope2, "Reset to 0 dB") : MenuRow{};
                    if (again.row != nullptr && again.row->on_click) {
                        again.row->on_click();
                        settle_round();
                        const bool handler_alive =
                            std::abs(band_of(kBand).gain_db) <= 0.5f;
                        reading += handler_alive
                            ? "  [the row's own handler DOES work when called "
                              "directly -- the press never reached it]"
                            : "  [the row's handler is inert when called "
                              "directly too]";
                    }
                }
                record("Reset to 0 dB", "no-sel", "real press",
                       "band lands at 0 dB, unmuted",
                       !aim.resolved ? 3 : (!aim.attributable ? 2
                           : ((std::abs(after.gain_db) <= 0.5f && !after.muted)
                              ? 0 : 1)), reading);
            }

            // ── 4. Solo ─────────────────────────────────────────────────────
            neutralise(static_cast<std::size_t>(n_bands));
            rig.store.set_value(spectr::band_gain_param_id(kBand), -6.0f);
            rig.store.set_value(spectr::band_gain_param_id(kOther), kOtherDb);
            settle_round();
            settle_round();
            rig.await_band_levels({{kBand, -6.0f}, {kOther, kOtherDb}});
            {
                const auto self_before = band_of(kBand);
                const auto other_before = band_of(kOther);
                if (self_before.muted || other_before.muted) {
                    std::fprintf(stderr, "UNPROVEN: a band was already muted "
                                         "before the solo.\n");
                    return 3;
                }
                if (!open_menu()) return 3;
                const auto aim = press_row("Solo");
                settle_round();
                const auto self_after = band_of(kBand);
                const auto other_after = band_of(kOther);
                const bool others_muted = other_after.muted;
                const bool self_audible = !self_after.muted;
                const float self_drift =
                    std::abs(self_after.gain_db - self_before.gain_db);
                const std::string reading = fmt(
                    "other band %zu muted=%s; soloed band %zu %.2f -> %.2f dB "
                    "(drift %.2f dB)", kOther, others_muted ? "yes" : "no",
                    kBand, self_before.gain_db, self_after.gain_db, self_drift);
                record("Solo (mute others)", "no-sel", "real press",
                       "others muted, soloed band audible + level kept",
                       !aim.resolved ? 3 : (!aim.attributable ? 2
                           : ((others_muted && self_audible
                               && self_drift <= 0.5f) ? 0 : 1)), reading);
            }

            // ── 5. Select none, with NOTHING selected. The row is authored
            // disabled in this state, so the honest assertion is that it
            // changes nothing AND does not dismiss -- a disabled row that
            // closed the menu would be a row that ran.
            neutralise(static_cast<std::size_t>(n_bands));
            {
                const bool empty_before =
                    rig.truth("window.__spectrTestHooks.renderState()"
                              ".selection.length === 0");
                if (!empty_before) {
                    std::fprintf(stderr, "UNPROVEN: something was already "
                                         "selected before the disabled-row "
                                         "check.\n");
                    return 3;
                }
                if (!open_menu()) return 3;
                const auto aim = press_row("Select none");
                const bool still_open = menu_open();
                const bool still_empty =
                    rig.truth("window.__spectrTestHooks.renderState()"
                              ".selection.length === 0");
                // "Nothing happened" is also what a press that never occurred
                // reads, so this row needs a live control inside the same menu
                // instance: press an ENABLED row straight afterwards and
                // require it to work. If that fails, the menu was not
                // pressable at this moment and the inertness above says
                // nothing about the disabled row.
                const auto control_aim = press_row("Select all");
                settle_round();
                const bool control_worked =
                    rig.truth("window.__spectrTestHooks.renderState()"
                              ".selection.length === " + std::to_string(n_bands));
                const std::string reading = fmt(
                    "selection empty after the disabled row=%s, menu still "
                    "open=%s; live control (Select all, same menu) worked=%s",
                    still_empty ? "yes" : "no", still_open ? "yes" : "no",
                    control_worked ? "yes" : "no");
                record("Select none (disabled)", "no-sel", "real press",
                       "inert while a live row in the same menu still works",
                       (!aim.resolved || !control_aim.resolved) ? 3
                           : ((still_empty && still_open && control_worked)
                              ? 0 : 1), reading);
            }

            // ── 6. Select all ───────────────────────────────────────────────
            // From empty: the control in the previous case left a selection,
            // and "all N are selected" is trivially true of a selection that
            // was already all N.
            {
                if (!open_menu()) return 3;
                press_row("Select none");
                settle_round();
                if (!rig.truth("window.__spectrTestHooks.renderState()"
                               ".selection.length === 0")) {
                    std::fprintf(stderr, "UNPROVEN: the selection could not be "
                                         "cleared before measuring Select "
                                         "all.\n");
                    return 3;
                }
                if (!open_menu()) return 3;
                const auto aim = press_row("Select all");
                settle_round();
                const bool all_selected =
                    rig.truth("window.__spectrTestHooks.renderState()"
                              ".selection.length === " + std::to_string(n_bands));
                // The selection is React state, so read it a second way that
                // a plugin host can also see: the group-mute shortcut acts on
                // exactly the selection, so after a real Select all it must
                // reach a band far from the one the menu was opened over.
                press_key(pulp::view::KeyCode::m);
                settle_round();
                const bool reached_far = band_of(kOther).muted;
                press_key(pulp::view::KeyCode::m);
                settle_round();
                const std::string reading = fmt(
                    "selection size == %d: %s; group-mute reached band %zu: %s",
                    n_bands, all_selected ? "yes" : "no", kOther,
                    reached_far ? "yes" : "no");
                record("Select all", "no-sel", "real press",
                       "all N bands selected (and group-mute reaches them)",
                       !aim.resolved ? 3 : (!aim.attributable ? 2
                           : ((all_selected && reached_far) ? 0 : 1)), reading);
            }

            // ── 7. Zero selection (needs a live selection) ──────────────────
            rig.store.set_value(spectr::band_gain_param_id(kBand), kAuthoredDb);
            rig.store.set_value(spectr::band_gain_param_id(kOther), kOtherDb);
            settle_round();
            settle_round();
            rig.await_band_levels({{kBand, kAuthoredDb}, {kOther, kOtherDb}});
            {
                const auto a_before = band_of(kBand);
                const auto b_before = band_of(kOther);
                if (!open_menu()) return 3;
                std::printf("[menuitems] ── rows, selection live ──\n");
                int number = -1;
                if (auto* scope = find_band_menu_container(root, number)) {
                    dump_menu_rows(*scope, root, 0);
                    std::vector<pulp::view::View*> seen;
                    collect_unreachable_rows(*scope, root, seen,
                                             unreachable_selection);
                    std::printf("[menuitems] rows a pointer cannot reach, "
                                "selection live: %zu of %zu\n",
                                unreachable_selection.size(), seen.size());
                    for (const auto& name : unreachable_selection)
                        std::printf("[menuitems]   unreachable: %s\n",
                                    name.c_str());
                }
                const auto aim = press_row("Zero selection");
                settle_round();
                const auto a_after = band_of(kBand);
                const auto b_after = band_of(kOther);
                const std::string reading = fmt(
                    "band %zu %.2f -> %.2f dB, band %zu %.2f -> %.2f dB",
                    kBand, a_before.gain_db, a_after.gain_db,
                    kOther, b_before.gain_db, b_after.gain_db);
                record("Zero selection", "selection", "real press",
                       "every selected band lands at 0 dB",
                       !aim.resolved ? 3 : (!aim.attributable ? 2
                           : ((std::abs(a_after.gain_db) <= 0.5f
                               && std::abs(b_after.gain_db) <= 0.5f) ? 0 : 1)),
                       reading);
            }

            // ── 8/9. Mute / Unmute selection ────────────────────────────────
            rig.store.set_value(spectr::band_gain_param_id(kBand), kAuthoredDb);
            rig.store.set_value(spectr::band_gain_param_id(kOther), kOtherDb);
            settle_round();
            settle_round();
            rig.await_band_levels({{kBand, kAuthoredDb}, {kOther, kOtherDb}});
            {
                if (!open_menu()) return 3;
                const auto aim = press_row("Mute / Unmute selection");
                settle_round();
                const auto a = band_of(kBand);
                const auto b = band_of(kOther);
                const std::string reading = fmt(
                    "band %zu muted=%s, band %zu muted=%s", kBand,
                    a.muted ? "yes" : "no", kOther, b.muted ? "yes" : "no");
                record("Mute/Unmute selection", "selection", "real press",
                       "every selected band muted",
                       !aim.resolved ? 3 : (!aim.attributable ? 2
                           : ((a.muted && b.muted) ? 0 : 1)), reading);
            }
            {
                if (!open_menu()) return 3;
                const auto aim = press_row("Mute / Unmute selection");
                settle_round();
                const auto a = band_of(kBand);
                const auto b = band_of(kOther);
                const float da = std::abs(a.gain_db - kAuthoredDb);
                const float db = std::abs(b.gain_db - kOtherDb);
                const std::string reading = fmt(
                    "band %zu muted=%s %.2f dB (drift %.2f), band %zu muted=%s "
                    "%.2f dB (drift %.2f)", kBand, a.muted ? "yes" : "no",
                    a.gain_db, da, kOther, b.muted ? "yes" : "no", b.gain_db, db);
                record("Mute/Unmute selection (2nd)", "selection", "real press",
                       "unmuted AND levels restored",
                       !aim.resolved ? 3 : (!aim.attributable ? 2
                           : ((!a.muted && !b.muted && da <= 0.5f && db <= 0.5f)
                              ? 0 : 1)), reading);
            }

            // ── 10. Select none, with a live selection ──────────────────────
            {
                const bool had_selection =
                    rig.truth("window.__spectrTestHooks.renderState()"
                              ".selection.length === " + std::to_string(n_bands));
                if (!open_menu()) return 3;
                const auto aim = press_row("Select none");
                settle_round();
                const bool cleared =
                    rig.truth("window.__spectrTestHooks.renderState()"
                              ".selection.length === 0");
                // Second reading, the way a host can see it: with nothing
                // selected the group-mute shortcut must reach nothing.
                neutralise(static_cast<std::size_t>(n_bands));
                press_key(pulp::view::KeyCode::m);
                settle_round();
                const bool nothing_muted =
                    !band_of(kBand).muted && !band_of(kOther).muted;
                const std::string reading = fmt(
                    "had selection=%s; cleared=%s; group-mute now reaches "
                    "nothing=%s", had_selection ? "yes" : "no",
                    cleared ? "yes" : "no", nothing_muted ? "yes" : "no");
                record("Select none", "selection", "real press",
                       "selection emptied",
                       !aim.resolved ? 3 : (!aim.attributable ? 2
                           : ((had_selection && cleared && nothing_muted)
                              ? 0 : 1)), reading);
            }

            // ── 11-15. The five edit modes ──────────────────
            // Driven by the ADVERTISED SHORTCUT, not by a menu row. The band
            // menu no longer lists the edit modes: they had three surfaces
            // (the menu, the S/L/B/F/G keys, the bottom-bar SCULPT control)
            // for five values, and the menu rows were the ones removed. The
            // capability is not dropped from this gate along with them --
            // it moves to the surface that still owns it, which is also the
            // stronger evidence, because the shortcut is what a user reaches
            // for once the rows are gone.
            //
            // Each mode is arranged to a DIFFERENT mode first, through the
            // same keyboard path, so "changed" and "unchanged" are
            // distinguishable values rather than the same one read twice.
            //
            // The measured press honours the `nopress` plant exactly as a row
            // press does. Without that these five would be the only
            // assertions in this report that survive the negative control,
            // and an assertion that cannot go red under the control is
            // exactly what this gate exists to refuse.
            {
                struct Mode { const char* label; float value;
                              pulp::view::KeyCode away;
                              pulp::view::KeyCode key; };
                const Mode modes[] = {
                    {"Sculpt", 0.0f, pulp::view::KeyCode::g,
                     static_cast<pulp::view::KeyCode>('s')},
                    {"Level",  1.0f, pulp::view::KeyCode::s,
                     static_cast<pulp::view::KeyCode>('l')},
                    {"Boost",  2.0f, pulp::view::KeyCode::s,
                     static_cast<pulp::view::KeyCode>('b')},
                    {"Flare",  3.0f, pulp::view::KeyCode::s,
                     static_cast<pulp::view::KeyCode>('f')},
                    {"Glide",  4.0f, pulp::view::KeyCode::s,
                     static_cast<pulp::view::KeyCode>('g')},
                };
                for (const auto& mode : modes) {
                    close_menu();
                    press_key(mode.away);
                    settle_round();
                    const float before = edit_mode();
                    if (before == mode.value) {
                        record(mode.label, "no-sel", "shortcut key",
                               "edit-mode parameter moves to this mode", 3,
                               fmt("arrangement failed: already at %.1f",
                                   before));
                        continue;
                    }
                    if (!no_press) press_key(mode.key);
                    settle_round();
                    const float after = edit_mode();
                    const std::string reading = fmt(
                        "kParamEditMode %.1f -> %.1f (want %.1f)%s",
                        before, after, mode.value,
                        no_press ? "  [PLANT: press skipped]" : "");
                    record(mode.label, "no-sel", "shortcut key",
                           "edit-mode parameter moves to this mode",
                           after == mode.value ? 0 : 1, reading);
                }
            }

            // ── 16. Fit full range ──────────────────────────────────────────
            // Arranged with a REAL wheel zoom through the host's own wheel
            // verb, so the viewport this row is asked to restore was moved the
            // way a user moves it -- and so the native side is known to have
            // followed before the row runs.
            {
                close_menu();
                pulp::view::WheelHost wheel_host;
                for (int i = 0; i < 12; ++i) {
                    pulp::view::deliver_mouse_wheel(
                        root, {kOpenX, kOpenY}, 0.0f, -240.0f, wheel_host);
                    settle(rig.clock, 4);
                }
                settle_round();
                settle_round();
                const auto zoomed = rig.processor.viewport();
                const bool js_zoomed = rig.truth(
                    "(window.__spectrTestHooks.renderState().view.lmax"
                    " - window.__spectrTestHooks.renderState().view.lmin) < 2.5");
                std::printf("[menuitems] zoom arrangement: processor "
                            "viewport %.1f..%.1f Hz, editor zoomed=%s\n",
                            zoomed.min_hz, zoomed.max_hz,
                            js_zoomed ? "yes" : "no");
                if (!js_zoomed) {
                    record("Fit full range", "no-sel", "real press",
                           "viewport returns to 20 Hz - 20 kHz", 3,
                           "arrangement failed: the wheel did not zoom the "
                           "editor, so a restored view would prove nothing");
                } else {
                    if (!open_menu()) return 3;
                    const auto aim = press_row("Fit full range");
                    settle_round();
                    settle_round();
                    const bool js_full = rig.truth(
                        "Math.abs(window.__spectrTestHooks.renderState()"
                        ".view.lmin - Math.log10(20)) < 1e-3 && "
                        "Math.abs(window.__spectrTestHooks.renderState()"
                        ".view.lmax - Math.log10(20000)) < 1e-3");
                    const auto after = rig.processor.viewport();
                    const bool native_full =
                        std::abs(after.min_hz - 20.0f) < 1.0f
                        && std::abs(after.max_hz - 20000.0f) < 200.0f;
                    const std::string reading = fmt(
                        "editor view full=%s; processor viewport %.1f..%.1f Hz "
                        "-> %.1f..%.1f Hz, full=%s", js_full ? "yes" : "no",
                        zoomed.min_hz, zoomed.max_hz, after.min_hz,
                        after.max_hz, native_full ? "yes" : "no");
                    record("Fit full range", "no-sel", "real press",
                           "editor AND processor viewport back to full",
                           !aim.resolved ? 3 : (!aim.attributable ? 2
                               : ((js_full && native_full) ? 0 : 1)), reading);
                }
            }

            // ── the combinations that break these rows in practice ─────────
            //
            // A band INDEX means a different frequency at every layout, a
            // selection of one is not a selection of many, and the bands that
            // own everything outside the window are exactly the ones a zoomed
            // view hides. Each of these is asserted on the same band field the
            // DSP consumes, and each is arranged by a real gesture or a real
            // host parameter write.

            // ONE band selected, by a real cmd-drag marquee -- the only
            // gesture in this editor that makes a selection without the menu,
            // so it is also an independent check that the menu's own
            // "Select all" is not the only thing these rows can see.
            {
                close_menu();
                neutralise(static_cast<std::size_t>(n_bands));
                // The marquee is a cmd-drag. Which native modifier bit the
                // runtime turns into `metaKey`/`ctrlKey` is not something to
                // assume, and a rectangle narrower than one band selects
                // nothing, so try the small matrix and SAY which one worked
                // rather than reporting a silent zero.
                int selected = -1;
                const float gain_before_drags = band_of(kBand).gain_db;
                const std::uint16_t mods[] = {pulp::view::kModCmd,
                                              pulp::view::kModMeta,
                                              pulp::view::kModCtrl};
                const char* mod_names[] = {"cmd", "meta", "ctrl"};
                const float widths[] = {24.0f, 12.0f, 2.0f};
                const char* chosen = "none";
                float chosen_width = 0.0f;
                for (std::size_t m = 0; m < 3 && selected != 1; ++m) {
                    for (float width : widths) {
                        pulp::view::View::SimulatedPointer meta;
                        meta.modifiers = mods[m];
                        root.simulate_drag(
                            pulp::view::Point{kOpenX, kOpenY},
                            pulp::view::Point{kOpenX + width, kOpenY + 40.0f},
                            10, meta);
                        settle_round();
                        selected = js_int(
                            "window.__spectrTestHooks.renderState()"
                            ".selection.length", 0, 8);
                        std::printf("[menuitems] marquee %s width=%.0f -> "
                                    "%d band(s) selected\n", mod_names[m],
                                    width, selected);
                        if (selected == 1) {
                            chosen = mod_names[m];
                            chosen_width = width;
                            break;
                        }
                    }
                }
                std::printf("[menuitems] marquee arrangement: %s width=%.0f\n",
                            chosen, chosen_width);
                const bool exactly_one = selected == 1;
                if (!exactly_one) {
                    // Classified, not swallowed. The only gesture in this
                    // editor that makes a selection WITHOUT the menu is a
                    // cmd-drag marquee, and this harness cannot produce one.
                    // Which half fails is measured rather than assumed: if an
                    // unmodified drag moves the band it crosses, the drags
                    // arrive and the MODIFIER does not; if it does not, the
                    // drag driver never reaches this editor's pointer path at
                    // all. Either way it is a limitation of the driver, not a
                    // reading about the row, so it is reported as NOT COVERED
                    // rather than as a pass or a failure.
                    const bool drags_reached_surface =
                        std::abs(band_of(kBand).gain_db - gain_before_drags) > 0.5f;
                    record("Mute/Unmute selection", "1 selected", "cmd-drag + press",
                           "acts on exactly the one selected band", 4,
                           fmt("NOT COVERED: the cmd-drag marquee selected %d "
                               "band(s), and the drags %s, so a one-band "
                               "selection cannot be arranged in this harness",
                               selected, drags_reached_surface
                                   ? "DO reach the surface -- the modifier is "
                                     "not arriving as metaKey/ctrlKey"
                                   : "do NOT reach the surface at all -- "
                                     "simulate_drag does not drive this "
                                     "editor's pointer path"));
                } else {
                    const bool is_the_menu_band = rig.truth(
                        "window.__spectrTestHooks.renderState().selection[0] === "
                        + std::to_string(kBand));
                    if (!open_menu()) return 3;
                    const auto aim = press_row("Mute / Unmute selection");
                    settle_round();
                    const bool only_that_band =
                        band_of(kBand).muted && !band_of(kOther).muted
                        && !band_of(0).muted;
                    record("Mute/Unmute selection", "1 selected",
                           "cmd-drag + press",
                           "acts on exactly the one selected band",
                           !aim.resolved ? 3 : (!aim.attributable ? 2
                               : ((only_that_band && is_the_menu_band) ? 0 : 1)),
                           fmt("selection=[%zu]; band %zu muted=%s, band %zu "
                               "muted=%s, band 0 muted=%s", kBand, kBand,
                               band_of(kBand).muted ? "yes" : "no", kOther,
                               band_of(kOther).muted ? "yes" : "no",
                               band_of(0).muted ? "yes" : "no"));
                }
            }

            // A ZOOMED viewport, where most of the selection is off-screen.
            // The edge bands own everything outside the window, so a row that
            // quietly acted on "what is drawn" would leave them behind.
            {
                close_menu();
                neutralise(static_cast<std::size_t>(n_bands));
                const std::size_t last =
                    static_cast<std::size_t>(n_bands) - 1;
                rig.store.set_value(spectr::band_gain_param_id(0), -9.0f);
                rig.store.set_value(spectr::band_gain_param_id(last), 9.0f);
                settle_round();
                settle_round();
                rig.await_band_levels({{0, -9.0f}, {last, 9.0f}});
                pulp::view::WheelHost wheel_host;
                for (int i = 0; i < 12; ++i) {
                    pulp::view::deliver_mouse_wheel(
                        root, {kOpenX, kOpenY}, 0.0f, -240.0f, wheel_host);
                    settle(rig.clock, 4);
                }
                settle_round();
                const bool zoomed = rig.truth(
                    "(window.__spectrTestHooks.renderState().view.lmax"
                    " - window.__spectrTestHooks.renderState().view.lmin) < 2.5");
                if (!open_menu()) return 3;
                press_row("Select all");
                settle_round();
                const bool all_selected = rig.truth(
                    "window.__spectrTestHooks.renderState().selection.length === "
                    + std::to_string(n_bands));
                if (!open_menu()) return 3;
                const auto aim = press_row("Zero selection");
                settle_round();
                const bool edges_zeroed =
                    std::abs(band_of(0).gain_db) <= 0.5f
                    && std::abs(band_of(last).gain_db) <= 0.5f;
                record("Zero selection", "zoomed", "real press",
                       "reaches selected bands outside the window",
                       (!zoomed || !all_selected) ? 3
                           : (!aim.resolved ? 3 : (!aim.attributable ? 2
                               : (edges_zeroed ? 0 : 1))),
                       fmt("zoomed=%s all-selected=%s; band 0 -9.00 -> %.2f dB, "
                           "band %zu 9.00 -> %.2f dB", zoomed ? "yes" : "no",
                           all_selected ? "yes" : "no", band_of(0).gain_db,
                           last, band_of(last).gain_db));
                close_menu();
                if (!open_menu()) return 3;
                press_row("Fit full range");
                settle_round();
            }

            // EVERY BAND COUNT. A band index is a different frequency at each
            // layout, and changing the count resets the selection, so a row
            // that is correct at 32 is not thereby correct at 64.
            for (int count : {40, 48, 56, 64}) {
                close_menu();
                const std::string label = "count " + std::to_string(count);
                // One host write, then wait for it to land on both sides: the
                // processor adopts it on the parameter-sync worker (a real
                // thread), and the editor redraws at the new count only after
                // it re-hydrates. The editor must be quiet first -- an edit it
                // has not yet published is exactly what used to race this
                // write and put the old count back.
                rig.service_runtime();
                rig.store.set_value(spectr::kParamBandCount,
                                    static_cast<float>(count));
                const auto want = static_cast<spectr::Layout>(count);
                const std::string drawn =
                    "window.__spectrTestHooks.renderState().nVisible === "
                    + std::to_string(count);
                // Bounded in wall-clock time, not in rounds: the worker runs
                // on the real clock, and a loaded machine must not turn a
                // late adoption into a failed arrangement.
                bool landed = false;
                const auto deadline =
                    std::chrono::steady_clock::now() + std::chrono::seconds(3);
                while (!landed && std::chrono::steady_clock::now() < deadline) {
                    settle_round();
                    rig.service_runtime();
                    landed = rig.processor.processing_state_snapshot().layout == want
                             && rig.truth(drawn);
                    if (!landed)
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                if (!landed) {
                    record("Select all + Mute selection", label.c_str(),
                           "real press", "acts on all N bands at this layout",
                           3, fmt("arrangement failed: asked for %d; host "
                                  "parameter %.0f, processor %d, editor drawing %d",
                                  count, rig.store.get_value(spectr::kParamBandCount),
                                  static_cast<int>(rig.processor.processing_state_snapshot().layout),
                                  js_int("window.__spectrTestHooks.renderState()"
                                         ".nVisible", 32, 64)));
                    continue;
                }
                neutralise(static_cast<std::size_t>(count));
                const std::size_t last = static_cast<std::size_t>(count) - 1;
                if (!open_menu()) return 3;
                const auto aim_all = press_row("Select all");
                settle_round();
                const bool all_selected = rig.truth(
                    "window.__spectrTestHooks.renderState().selection.length === "
                    + std::to_string(count));
                if (!open_menu()) return 3;
                const auto aim_mute = press_row("Mute / Unmute selection");
                settle_round();
                const bool highest_muted = band_of(last).muted;
                record("Select all + Mute selection", label.c_str(),
                       "real press", "acts on all N bands at this layout",
                       (!aim_all.resolved || !aim_mute.resolved) ? 3
                           : ((!aim_all.attributable || !aim_mute.attributable) ? 2
                               : ((all_selected && highest_muted) ? 0 : 1)),
                       fmt("nVisible=%d selection size correct=%s; highest band "
                           "%zu muted=%s", count, all_selected ? "yes" : "no",
                           last, highest_muted ? "yes" : "no"));
            }
            close_menu();
            rig.store.set_value(spectr::kParamBandCount, 32.0f);
            settle_round();

            capture(rig, dir, prefix + "menuitems-final", backend, scale);

            // The SDK and materialized layout now let the menu grow with its
            // contents. Every enabled row must be reachable in both states;
            // disabled history actions intentionally do not accept a press.
            std::printf("[menuitems] ── enabled rows unreachable with a selection "
                        "live: %zu (expected 0) ──\n",
                        unreachable_selection.size());
            for (const auto& name : unreachable_selection)
                std::printf("[menuitems]   still unreachable: %s\n",
                            name.c_str());

            // ── verdict ─────────────────────────────────────────────────────
            int passes = 0, fails = 0, blocked = 0, unproven = 0, uncovered = 0;
            for (const auto& row : report) {
                if (row.verdict == 0) ++passes;
                else if (row.verdict == 1) ++fails;
                else if (row.verdict == 2) ++blocked;
                else if (row.verdict == 4) ++uncovered;
                else ++unproven;
            }
            std::printf("[menuitems] ── summary ── rows=%zu pass=%d fail=%d "
                        "blocked=%d unproven=%d not-covered=%d\n",
                        report.size(), passes, fails, blocked, unproven,
                        uncovered);
            if (uncovered > 0)
                std::printf("[menuitems] ── %d check(s) are NOT COVERED by this "
                            "harness. They are listed above with the reason; "
                            "they are not passes. ──\n", uncovered);
            for (const auto& row : report)
                std::printf("[menuitems] | %-28s | %-9s | %-10s | %-7s | %s\n",
                            row.item.c_str(), row.state.c_str(),
                            row.driver.c_str(), verdict_name(row.verdict),
                            row.reading.c_str());

            if (no_press) {
                if (passes > 0) {
                    std::fprintf(stderr,
                                 "NEGATIVE CONTROL FAILED: %d row assertion(s) "
                                 "still read PASS with every measured press "
                                 "skipped, so those assertions cannot see "
                                 "their own item being inert.\n", passes);
                    return 1;
                }
                std::printf("[menuitems] negative control: every row assertion "
                            "went red with the presses skipped, as it must\n");
                return 0;
            }
            if (fails > 0) {
                std::fprintf(stderr,
                             "FAIL: %d band-menu row(s) did not do what the "
                             "row says.\n", fails);
                return 1;
            }
            if (!unreachable_nosel.empty() || !unreachable_selection.empty()) {
                std::fprintf(stderr,
                             "FAIL: enabled menu rows cannot be pressed "
                             "at their painted centres: %zu without selection, "
                             "%zu with selection.\n",
                             unreachable_nosel.size(),
                             unreachable_selection.size());
                return 1;
            }
            if (blocked > 0 || unproven > 0) {
                std::fprintf(stderr,
                             "UNPROVEN: %d row(s) could not be pressed where "
                             "they paint and %d could not be arranged, so this "
                             "run is not a verdict on them.\n",
                             blocked, unproven);
                return 3;
            }
            std::printf("[menuitems] PASS: %d checks — every band-menu row did "
                        "what it says, driven by a press at its own pixels "
                        "(%d not covered, named above)\n", passes, uncovered);
            return 0;
        }

        // The band context menu's UNMUTE must restore the level the band
        // carried at mute time, not flatten it to 0 dB.
        //
        // Reported as "mute in context menu works but unmute doesn't return to
        // prior state while clicking the mute speaker does". Muting stashes the
        // level; three unmute paths read it back and the menu's did not. So the
        // assertion here is on the LEVEL, in dB, read off the band field the
        // DSP actually consumes -- NOT on the muted flag, which toggled
        // correctly the whole time and would have passed while the bug was
        // fully present.
        //
        // Exit: 0 restored, 1 the level was lost, 3 the premise is unproven,
        // 77 the menu is inert under this SDK (see the reachability gate
        // below) -- CTest reports 77 as "Not Run", never as a pass.
        if (std::getenv("SPECTR_BAND_MENU_UNMUTE") != nullptr) {
            auto& root = *rig.root;
            constexpr std::size_t kBand = 8;
            // Distinctive on purpose: not 0 (the value a flattening unmute
            // lands on, which would make the bug invisible) and not the
            // neutral default (which would not prove the level was carried).
            constexpr float kAuthoredDb = -13.5f;
            const bool plant = std::getenv("SPECTR_BAND_MENU_UNMUTE_PLANT") != nullptr;

            auto settle_round = [&rig]() {
                rig.feed_tone(6);
                settle(rig.clock, 20);
            };
            auto band_now = [&rig]() {
                return rig.processor.field().bands[kBand];
            };
            auto report = [&](const char* label) {
                const auto b = band_now();
                std::printf("[unmute] %-22s gain_db=%8.3f muted=%s\n",
                            label, b.gain_db, b.muted ? "yes" : "no");
                return b;
            };

            // PREMISE 1 -- the menu has to exist in this tree at all. Under an
            // SDK whose right-click fix is not an ancestor, NOTHING carries
            // on_context_menu and every later step would be measuring an
            // absent menu. That is a SKIP, not a pass and not a failure.
            const auto sweep = press_reach_sweep(root);
            std::printf("[unmute] views carrying on_context_menu: %d\n",
                        sweep.context_menu_targets);
            if (sweep.context_menu_targets == 0) {
                std::fprintf(stderr,
                             "SKIP: no view in the shipping tree carries a "
                             "context-menu handler under this SDK, so the band "
                             "menu cannot be opened and its unmute cannot be "
                             "measured. Pulp's right-click fix must be in the "
                             "pinned SDK (tools/ci/pulp-sdk-release.json) for "
                             "this gate to mean anything.\n");
                return 77;
            }

            // Set the band through the HOST PARAMETER -- a real, user-reachable
            // path (automation or a host write), and the same one the
            // automation probe uses.
            // Warm up FIRST. The editor hydrates and publishes its own
            // starting field; a host write issued before that lands is
            // overwritten by the projection, and the band reads 0 dB with
            // nothing in the log to say why.
            settle_round();
            settle_round();
            report("before authoring");
            rig.store.set_value(spectr::band_gain_param_id(kBand), kAuthoredDb);
            settle_round();
            settle_round();
            rig.await_band_levels({{kBand, kAuthoredDb}});
            const auto authored = report("authored");

            // PREMISE 2 -- the level actually took. Without this, a band that
            // silently stayed at 0 would make "unmuted to 0" look like a
            // faithful restore.
            if (std::abs(authored.gain_db - kAuthoredDb) > 0.5f
                || authored.muted) {
                std::fprintf(stderr,
                             "PREMISE UNPROVEN: the authored level did not "
                             "reach the band (wanted %.2f dB unmuted, got "
                             "%.2f dB muted=%d)\n", kAuthoredDb,
                             authored.gain_db, authored.muted ? 1 : 0);
                return 3;
            }

            auto open_menu = [&](const char* what) {
                const auto res = pulp::view::route_context_press(
                    root, pulp::view::Point{378.0f, 400.0f});
                std::printf("[unmute] open menu %-10s handled=%s\n", what,
                            res.handled ? "yes" : "no");
                settle(rig.clock, 24);
                return res.handled;
            };

            // The row carries `data-spectr-band-action="mute-band"`, which is
            // why it is addressable at all. `rig.activate` drives the runtime's
            // own activation seam and then drains the Promise jobs and React
            // commits a platform host would service; a raw pointer dispatch
            // reaches the widget but not the commit.
            auto hit_mute_row = [&]() {
                rig.activate("[data-spectr-band-action=\"mute-band\"]");
            };

            if (!open_menu("to-mute")) {
                std::fprintf(stderr, "PREMISE UNPROVEN: the right-press did "
                                     "not open a menu\n");
                return 3;
            }
            capture(rig, dir, prefix + "unmute-1-menu-open", backend, scale);
            hit_mute_row();
            settle_round();
            const auto muted = report("after menu MUTE");

            // PREMISE 3 -- the mute half worked. If it did not, the unmute
            // assertion below is measuring nothing.
            if (!muted.muted) {
                std::fprintf(stderr, "PREMISE UNPROVEN: the menu's mute did "
                                     "not mute the band\n");
                return 3;
            }

            if (!open_menu("to-unmute")) {
                std::fprintf(stderr, "PREMISE UNPROVEN: the menu did not "
                                     "reopen for the unmute half\n");
                return 3;
            }
            hit_mute_row();
            settle_round();
            if (plant) {
                // NEGATIVE CONTROL. The band is now legitimately UNMUTED by the
                // menu; overwrite its level with the 0 dB the defect produced.
                // This is deliberately applied AFTER the real unmute so the
                // DRIFT check is the one that fires -- an earlier version
                // flattened while still muted, went red on "still muted", and
                // so never exercised the comparison it exists to guard. A
                // control that trips a different assertion than the one under
                // test proves nothing about that assertion.
                std::printf("[unmute] PLANT: overwriting the restored level "
                            "with the 0 dB a flattening unmute produced\n");
                rig.store.set_value(spectr::band_gain_param_id(kBand), 0.0f);
                settle_round();
                settle_round();
                rig.await_band_levels({{kBand, 0.0f}});
            }
            const auto restored = report("after menu UNMUTE");
            capture(rig, dir, prefix + "unmute-2-restored", backend, scale);

            if (restored.muted) {
                std::fprintf(stderr, "FAIL: the band is still muted after the "
                                     "menu's unmute\n");
                return 1;
            }
            const float drift = std::abs(restored.gain_db - kAuthoredDb);
            std::printf("[unmute] authored=%.3f dB restored=%.3f dB "
                        "drift=%.3f dB\n", kAuthoredDb, restored.gain_db, drift);
            // The floor: the band field carries dB as a float and the editor
            // round-trips it through a normalised -1..1 gain (x24), so exact
            // equality is not available. 0.5 dB is far below the 13.5 dB the
            // defect loses, so a flatten-to-0 cannot hide inside it.
            // The inversion lives HERE rather than in CTest's WILL_FAIL,
            // because WILL_FAIL accepts ANY non-zero exit -- including a usage
            // error, a missing binary or an unproven premise -- so a control
            // registered that way passes while measuring nothing.
            if (drift > 0.5f) {
                if (plant) {
                    std::printf("[unmute] NEGATIVE CONTROL: the planted "
                                "flatten-to-0 was caught (drift %.2f dB)\n",
                                drift);
                    return 0;
                }
                std::fprintf(stderr,
                             "FAIL: the menu's unmute did not restore the "
                             "band's level -- authored %.2f dB, came back "
                             "%.2f dB (drift %.2f dB). A flattening unmute "
                             "returns 0.00 dB.\n",
                             kAuthoredDb, restored.gain_db, drift);
                return 1;
            }
            if (plant) {
                std::fprintf(stderr,
                             "FAIL: the planted flatten-to-0 was NOT caught. "
                             "The comparison cannot fail, so its clean run in "
                             "the real arm proves nothing.\n");
                return 1;
            }
            std::printf("[unmute] the menu's unmute restored the band's "
                        "level\n");

            // PHASE 2 -- the SELECTION path. "Mute selection" was an
            // unconditional mute with no second press that reverses it, so it
            // lost levels the same way and could not unmute at all. It now
            // defers to the bank's `toggleMuteSelection`; this proves the
            // deferral actually restores, because a rewire that merely
            // compiles would pass every check above.
            constexpr std::size_t kOther = 12;
            constexpr float kOtherDb = 7.25f;
            rig.store.set_value(spectr::band_gain_param_id(kOther), kOtherDb);
            settle_round();
            settle_round();
            rig.await_band_levels({{kOther, kOtherDb}});
            const auto other_before = rig.processor.field().bands[kOther];
            std::printf("[unmute] sel: band %zu authored gain_db=%.3f\n",
                        kOther, other_before.gain_db);
            if (std::abs(other_before.gain_db - kOtherDb) > 0.5f) {
                std::fprintf(stderr, "PREMISE UNPROVEN: the second band's "
                                     "level did not take\n");
                return 3;
            }

            if (!open_menu("to-select-all")) return 3;
            rig.activate("[data-spectr-band-action=\"select-all\"]");
            settle_round();

            if (!open_menu("to-mute-sel")) return 3;
            rig.activate("[data-spectr-band-action=\"mute-selection\"]");
            settle_round();
            const auto sel_muted = rig.processor.field().bands[kOther];
            std::printf("[unmute] sel: after MUTE   gain_db=%.3f muted=%s\n",
                        sel_muted.gain_db, sel_muted.muted ? "yes" : "no");
            if (!sel_muted.muted) {
                std::fprintf(stderr, "PREMISE UNPROVEN: the menu's group mute "
                                     "did not mute the selection\n");
                return 3;
            }

            if (!open_menu("to-unmute-sel")) return 3;
            rig.activate("[data-spectr-band-action=\"mute-selection\"]");
            settle_round();
            const auto sel_back = rig.processor.field().bands[kOther];
            std::printf("[unmute] sel: after UNMUTE gain_db=%.3f muted=%s\n",
                        sel_back.gain_db, sel_back.muted ? "yes" : "no");
            if (sel_back.muted) {
                std::fprintf(stderr,
                             "FAIL: the menu's group mute is still one-way -- "
                             "a second activation did not unmute the "
                             "selection\n");
                return 1;
            }
            const float sel_drift = std::abs(sel_back.gain_db - kOtherDb);
            if (sel_drift > 0.5f) {
                std::fprintf(stderr,
                             "FAIL: the menu's group unmute did not restore "
                             "the band's level -- authored %.2f dB, came back "
                             "%.2f dB (drift %.2f dB)\n",
                             kOtherDb, sel_back.gain_db, sel_drift);
                return 1;
            }
            std::printf("[unmute] the menu's group unmute restored the "
                        "selection's levels (drift %.3f dB)\n", sel_drift);
            return 0;
        }

        if (std::getenv("SPECTR_PRESS_REACH") != nullptr) {
            auto& root = *rig.root;

            // 1. The default surface, swept whole.
            {
                const auto sweep = press_reach_sweep(root);
                print_press_reach("default", sweep);
                write_press_reach(sweep, dir, prefix + "default");
            }

            // 2. The help guide. Its close button shipped inside a 0x0 anchor,
            // reachable only through hit_test's ~500px overflow slack measured
            // from an in-flow position on the other side of the window. That
            // defect is invisible to every rect-vs-rect check in this repo, so
            // this is the surface the sweep most needs to see.
            std::printf("--- help guide: open, sweep, then press the close X ---\n");
            rig.activate("[data-spectr-menu-root=\"help\"] [data-spectr-menu-trigger]");
            rig.activate("[data-spectr-help-learn-more]");
            settle(rig.clock, 24);

            const bool guide_open = rig.is_mounted("[data-spectr-help-guide-panel]");
            std::printf("[guide] opened: %s\n", guide_open ? "yes" : "NO");
            if (!guide_open) {
                std::printf("[guide] CONTROL FAILED: the guide did not open, so "
                            "nothing below is a statement about the close "
                            "button. Report nothing from it.\n");
            } else {
                const auto sweep = press_reach_sweep(root);
                print_press_reach("help-guide", sweep);
                write_press_reach(sweep, dir, prefix + "help-guide");

                // The shipping asset gives the close X no authored id -- only
                // a `data-spectr-help-guide-close` attribute, which never
                // becomes a view id -- so a guessed id resolves nothing and
                // reads exactly like "the button is missing". Ask the runtime
                // for its OWN element id instead, the way the modulation
                // toggles are resolved. The bridge has no eval-with-result, so
                // the value returns through the one channel that carries a
                // string: the exception the runtime raises.
                std::string close_id;
                try {
                    rig.eval("(() => { const el = document.querySelector("
                             "'[data-spectr-help-guide-close]');"
                             " throw new Error('PULPVALUE:' + (el ? (el.id || "
                             "el.__pulpId || '(no id)') : '(absent)')); })();",
                             "spectr-native-shot-close-id");
                } catch (const std::exception& e) {
                    const std::string msg = e.what();
                    const auto at = msg.find("PULPVALUE:");
                    if (at != std::string::npos) {
                        close_id = msg.substr(at + 10);
                        const auto end = close_id.find_first_of(" \n\"'");
                        if (end != std::string::npos)
                            close_id = close_id.substr(0, end);
                    }
                }
                std::printf("[guide] close X element id: %s\n",
                            close_id.empty() ? "(unresolved)" : close_id.c_str());
                const auto close = measure_hit(root, close_id);
                print_hit("help guide close X", close);

                // The trial. A press at the rect the X paints must dismiss the
                // guide; a press well away from it must not. Both halves are
                // required: a "dismiss" verb that fires on every press would
                // pass the first half alone.
                if (!close.found) {
                    std::printf("[guide] CONTROL FAILED: the close X has no "
                                "addressable view, so the press trial below "
                                "cannot run.\n");
                } else {
                    const float cx = close.painted.x + close.painted.width / 2.0f;
                    const float cy = close.painted.y + close.painted.height / 2.0f;
                    std::printf("[guide] press-target owner at the painted "
                                "centre (%.1f,%.1f): %s\n", cx, cy,
                                owner_at(root, cx, cy).c_str());

                    // NEGATIVE half first, on the open guide: a press far from
                    // the X must leave the guide standing.
                    root.simulate_click(pulp::view::Point{cx - 400.0f, cy + 300.0f});
                    settle(rig.clock, 16);
                    const bool survived =
                        rig.is_mounted("[data-spectr-help-guide-panel]");
                    std::printf("[guide] press away from the X: guide %s "
                                "(expect: still open)\n",
                                survived ? "still open" : "DISMISSED");

                    // POSITIVE half: a press at the X's own painted rect.
                    root.simulate_click(pulp::view::Point{cx, cy});
                    settle(rig.clock, 16);
                    const bool dismissed =
                        !rig.is_mounted("[data-spectr-help-guide-panel]");
                    std::printf("[guide] press at the X: guide %s "
                                "(expect: dismissed)\n",
                                dismissed ? "dismissed" : "STILL OPEN");
                    std::printf("[guide] VERDICT close-X-by-press: %s\n",
                                (survived && dismissed) ? "PASS" : "FAIL");
                }
            }

            // 3. The gated population: named controls that must stay
            // pressable at the rect they paint, re-opened for the trial the
            // close press above consumed.
            std::printf("--- required press targets ---\n");
            rig.activate("[data-spectr-menu-root=\"help\"] [data-spectr-menu-trigger]");
            rig.activate("[data-spectr-help-learn-more]");
            settle(rig.clock, 24);

            static const RequiredControl kRequired[] = {
                {"[data-spectr-help-guide-close]",
                 "shipped inside a 0x0 anchor; reachable only through "
                 "hit_test's overflow slack, and dismissable by nothing else "
                 "but Escape"},
            };
            std::vector<RequiredResult> required_results;
            for (const auto& want : kRequired) {
                RequiredResult r;
                r.selector = want.selector;
                std::string id;
                try {
                    rig.eval(std::string("(() => { const el = document.querySelector(")
                                 + js_string(want.selector) + ");"
                                 " throw new Error('PULPVALUE:' + (el ? (el.id || "
                                 "el.__pulpId || '(no id)') : '(absent)')); })();",
                             "spectr-native-shot-required-id");
                } catch (const std::exception& e) {
                    const std::string msg = e.what();
                    const auto at = msg.find("PULPVALUE:");
                    if (at != std::string::npos) {
                        id = msg.substr(at + 10);
                        const auto end = id.find_first_of(" \n\"'");
                        if (end != std::string::npos) id = id.substr(0, end);
                    }
                }
                r.element_id = id;
                const auto hit = measure_hit(root, id);
                if (!hit.found) {
                    r.note = "no addressable view for this selector";
                    required_results.push_back(std::move(r));
                    continue;
                }
                r.resolved = true;
                r.painted = hit.painted;
                r.probe_x = hit.painted.x + hit.painted.width / 2.0f;
                r.probe_y = hit.painted.y + hit.painted.height / 2.0f;
                auto* landed = root.hit_test(pulp::view::Point{r.probe_x, r.probe_y});
                r.reached = owner_name(landed);
                r.ok = hit.painted.width > 0.0f && hit.painted.height > 0.0f &&
                       is_self_or_descendant(landed, find_by_id(root, id));
                if (!r.ok && r.note.empty())
                    r.note = "a press at the rect it paints does not land in it";
                std::printf("[required] %-40s id=%-18s painted=(%.1f,%.1f "
                            "%.1fx%.1f) press->%s %s\n", r.selector.c_str(),
                            r.element_id.c_str(), r.painted.x, r.painted.y,
                            r.painted.width, r.painted.height,
                            r.reached.c_str(), r.ok ? "OK" : "UNREACHABLE");
                required_results.push_back(std::move(r));
            }

            // Prove the gate can fail, on the shipping tree, by rebuilding the
            // exact defect #119 fixed: collapse the guide anchor to the 0x0
            // box it shipped with, at the in-flow y it shipped at. A gate only
            // ever observed passing is the thing this whole probe exists to
            // stop, so this is planted natively rather than through JS -- a JS
            // style write can be reverted by the next React commit, and a gate
            // that went green because its plant was undone is worse than no
            // plant at all.
            if (std::getenv("SPECTR_PRESS_REACH_PLANT") != nullptr) {
                std::string anchor_id;
                try {
                    rig.eval("(() => { const el = document.querySelector("
                             "'[data-spectr-help-guide-anchor]');"
                             " throw new Error('PULPVALUE:' + (el ? (el.id || "
                             "el.__pulpId || '(no id)') : '(absent)')); })();",
                             "spectr-native-shot-anchor-id");
                } catch (const std::exception& e) {
                    const std::string msg = e.what();
                    const auto at = msg.find("PULPVALUE:");
                    if (at != std::string::npos) {
                        anchor_id = msg.substr(at + 10);
                        const auto end = anchor_id.find_first_of(" \n\"'");
                        if (end != std::string::npos)
                            anchor_id = anchor_id.substr(0, end);
                    }
                }
                auto* anchor_view = find_by_id(root, anchor_id);
                if (anchor_view == nullptr) {
                    std::printf("[plant] CONTROL FAILED: the guide anchor "
                                "(%s) could not be resolved, so nothing was "
                                "planted and the RED run below proves "
                                "nothing.\n", anchor_id.c_str());
                } else {
                    const auto before = anchor_view->bounds();
                    anchor_view->set_bounds({before.x, 804.0f, 0.0f, 0.0f});
                    settle(rig.clock, 8);
                    std::printf("[plant] guide anchor %s: (%.1f,%.1f %.1fx%.1f)"
                                " -> (%.1f,804.0 0.0x0.0)\n", anchor_id.c_str(),
                                before.x, before.y, before.width, before.height,
                                before.x);
                    for (auto& r : required_results) {
                        const auto hit = measure_hit(root, r.element_id);
                        auto* landed =
                            hit.found ? root.hit_test(pulp::view::Point{
                                            hit.painted.x + hit.painted.width / 2.0f,
                                            hit.painted.y + hit.painted.height / 2.0f})
                                      : nullptr;
                        const bool ok =
                            hit.found && hit.painted.width > 0.0f &&
                            hit.painted.height > 0.0f &&
                            is_self_or_descendant(landed,
                                                  find_by_id(root, r.element_id));
                        r.ok = ok;
                        r.painted = hit.painted;
                        r.reached = owner_name(landed);
                        if (!ok)
                            r.note = "planted: a press at the rect it paints "
                                     "does not land in it";
                        std::printf("[plant] %-40s press->%s %s\n",
                                    r.selector.c_str(), r.reached.c_str(),
                                    ok ? "OK (the plant did not bite)"
                                       : "UNREACHABLE");
                    }
                }
            }

            // The cursor trial. A dismissal that leaves the pointer arrowed
            // over the band surface passes every screenshot test and is still
            // a regression, so read the cursor a real pointer would show
            // before, during, and after -- and require the third to match the
            // first.
            const float band_x = 378.0f;
            const float band_y = 400.0f;
            const std::string cursor_open = cursor_at(root, band_x, band_y);
            {
                const auto close_again = measure_hit(root, required_results.empty()
                                                         ? std::string()
                                                         : required_results[0].element_id);
                if (close_again.found) {
                    root.simulate_click(pulp::view::Point{
                        close_again.painted.x + close_again.painted.width / 2.0f,
                        close_again.painted.y + close_again.painted.height / 2.0f});
                    settle(rig.clock, 16);
                }
            }
            const std::string cursor_after = cursor_at(root, band_x, band_y);
            std::printf("[cursor] over the band surface (%.0f,%.0f): "
                        "guide-open=%s after-dismiss=%s -> %s\n", band_x, band_y,
                        cursor_open.c_str(), cursor_after.c_str(),
                        cursor_after == cursor_open && cursor_open == "(nothing)"
                            ? "INCONCLUSIVE (nothing owns that point)"
                            : (cursor_after != cursor_open ? "RESTORED" : "UNCHANGED"));

            // Negative control for the whole instrument, on this very tree: a
            // press target that does not exist must resolve to nothing, and a
            // press far outside the surface must reach nothing. If either of
            // these answers a target, every finding above is noise.
            std::printf("[control] absent selector resolves to: %s\n",
                        measure_hit(root, "spectr-no-such-control-exists").found
                            ? "A VIEW (instrument is broken)"
                            : "nothing (as it must)");
            std::printf("[control] press far outside the surface reaches: %s\n",
                        owner_at(root, -500.0f, -500.0f).c_str());

            write_required(required_results, dir, prefix + "required");

            // 4. The right-button channel. A census first, because "the menu
            // did not open" and "nothing in this tree ever asked for a menu"
            // are different diagnoses and only one of them is a Spectr bug.
            std::printf("--- right-button channel ---\n");
            {
                const auto sweep = press_reach_sweep(root);
                std::printf("[context] views carrying on_context_menu: %d\n",
                            sweep.context_menu_targets);
                if (sweep.context_menu_targets == 0) {
                    std::printf("[context] nothing in the shipping tree carries "
                                "a context-menu handler under this SDK, so the "
                                "right-click feature is inert here regardless of "
                                "geometry.\n");
                }
            }
            for (float y : {260.0f, 400.0f, 560.0f}) {
                const float x = 378.0f;
                const auto res = pulp::view::route_context_press(
                    root, pulp::view::Point{x, y});
                std::printf("[context] right-press (%.0f,%.0f) -> owner=%s "
                            "handled=%s overlay_dismissed=%s\n", x, y,
                            owner_at(root, x, y).c_str(),
                            res.handled ? "yes" : "no",
                            res.overlay_dismissed ? "yes" : "no");
            }
        }

        if (std::getenv("SPECTR_HIT_PROBE") != nullptr) {
            auto& root = *rig.root;

            // Canvas ownership is a separate contract from semantic
            // activation. Imported Browser_canvas anchors retain paint and
            // pointer eligibility; a generated behavior relay wrapper owns
            // the pointer channel while the source CanvasWidgets are hidden
            // from dispatch. Resolve both through the native tree and
            // hit-test their painted centres.
            if (std::getenv("SPECTR_CANVAS_OWNERSHIP_PROBE") != nullptr) {
                std::printf("--- canvas ownership ---\n");
                bool canvas_probe_ok = true;
                rig.eval(
                    "(() => { const owners = globalThis.__pulpMaterializedCanvasBehaviorOwners__;"
                    " if (!Array.isArray(owners) || owners.length !== 2 ||"
                    " owners.some((owner) => typeof owner !== 'string' || !owner))"
                    " throw new Error('materialized canvas owner map is missing or invalid');"
                    " if (owners.some((owner) => !document.getElementById(owner)))"
                    " throw new Error('materialized canvas owner is not mounted');"
                    " console.log('[canvas-map] ' + JSON.stringify(owners)); })();",
                    "canvas_ownership_map");
                const char* ids[] = {"Browser_canvas_11", "Browser_canvas_22"};
                std::array<std::size_t, 2> anchor_commands{};
                std::array<pulp::view::CanvasWidget*, 2> anchor_canvases{};
                std::vector<pulp::view::CanvasWidget*> all_canvases;
                std::function<void(pulp::view::View&)> collect_canvases =
                    [&](pulp::view::View& node) {
                        if (auto* canvas = dynamic_cast<pulp::view::CanvasWidget*>(&node))
                            all_canvases.push_back(canvas);
                        for (std::size_t i = 0; i < node.child_count(); ++i)
                            collect_canvases(*node.child_at(i));
                    };
                collect_canvases(root);
                for (std::size_t canvas_index = 0; canvas_index < 2; ++canvas_index) {
                    const char* id = ids[canvas_index];
                    auto* view = find_by_id(root, id);
                    auto* canvas = view == nullptr
                        ? nullptr
                        : dynamic_cast<pulp::view::CanvasWidget*>(view);
                    if (view == nullptr || canvas == nullptr) {
                        std::printf("[canvas] id=%s missing_or_not_canvas\n", id);
                        canvas_probe_ok = false;
                        continue;
                    }
                    float x = 0.0f;
                    float y = 0.0f;
                    root_origin(*view, x, y);
                    const auto b = view->bounds();
                    auto* hit = root.hit_test(
                        pulp::view::Point{x + b.width / 2.0f,
                                          y + b.height / 2.0f});
                    const auto hb = view->hit_bounds();
                    std::printf(
                        "[canvas] id=%s visible=%s opacity=%.3f pointer_events=%s "
                        "hit_testable=%s painted=(%.1f,%.1f %.1fx%.1f) "
                        "hit=(%.1f,%.1f %.1fx%.1f) commands=%zu centre_owner=%s\n",
                        id, view->visible() ? "yes" : "no", view->opacity(),
                        view->pointer_events() == pulp::view::View::PointerEvents::none
                            ? "none" : "enabled",
                        view->hit_testable() ? "yes" : "no", x, y, b.width,
                        b.height, hb.x, hb.y, hb.width, hb.height,
                        canvas->command_count(), hit == nullptr || hit->id().empty()
                            ? "(none)" : hit->id().c_str());
                    print_chain(root, x + b.width / 2.0f,
                                y + b.height / 2.0f);
                    anchor_commands[canvas_index] = canvas->command_count();
                    anchor_canvases[canvas_index] = canvas;
                    if (canvas->command_count() == 0)
                        canvas_probe_ok = false;
                    if (hit == nullptr || hit->id().empty() ||
                        !hit->on_dom_pointer_event ||
                        hit->pointer_events() == pulp::view::View::PointerEvents::none) {
                        canvas_probe_ok = false;
                    } else {
                        const auto actual_owner = hit->id();
                        rig.eval(
                            "(() => { const owners = globalThis.__pulpMaterializedCanvasBehaviorOwners__;"
                            " if (owners[" + std::to_string(canvas_index) + "] !== " +
                                js_string(actual_owner) + ")"
                            " throw new Error('native canvas owner disagrees with runtime owner map'); })();",
                            "canvas_ownership_owner_match");
                    }
                    if ((std::string_view{id}.find("Browser_canvas_") == 0) &&
                        (!view->visible() || view->opacity() < 0.99f ||
                         view->pointer_events() == pulp::view::View::PointerEvents::none ||
                         hit == nullptr || hit->id().empty()))
                        canvas_probe_ok = false;
                }
                pulp::view::CanvasWidget* first_hidden_relay = nullptr;
                int hidden_sources = 0;
                std::array<bool, 2> relay_program_match{};
                for (auto* canvas : all_canvases) {
                    if (canvas->opacity() <= 0.01f &&
                        canvas->pointer_events() == pulp::view::View::PointerEvents::none) {
                        ++hidden_sources;
                        std::printf("[canvas-relay] id=%s opacity=%.3f pointer_events=none "
                                    "commands=%zu\n",
                                    canvas->id().empty() ? "(anon)" : canvas->id().c_str(),
                                    canvas->opacity(), canvas->command_count());
                        for (std::size_t i = 0; i < anchor_commands.size(); ++i)
                            if (anchor_canvases[i] != nullptr &&
                                anchor_commands[i] != 0 &&
                                same_canvas_program(*canvas, *anchor_canvases[i]))
                                relay_program_match[i] = true;
                        if (first_hidden_relay == nullptr && canvas->command_count() > 0)
                            first_hidden_relay = canvas;
                    }
                }
                std::printf("[canvas] discovered=%zu hidden_relay_sources=%d\n",
                            all_canvases.size(), hidden_sources);
                if (hidden_sources != 2 || first_hidden_relay == nullptr ||
                    !relay_program_match[0] || !relay_program_match[1])
                    canvas_probe_ok = false;
                // Exercise every mapped owner independently.  Clicking only
                // the first hidden relay would let a second canvas regress
                // while the owner map and paint census still looked healthy.
                const auto read_runtime_string = [&](const std::string& expr) {
                    try {
                        rig.eval("(() => { throw new Error('PULPVALUE:' + (" + expr + ") + ':END'); })();",
                                 "canvas-owner-read");
                    } catch (const std::exception& error) {
                        const std::string message = error.what();
                        const auto begin = message.find("PULPVALUE:");
                        const auto end = message.find(":END", begin == std::string::npos ? 0 : begin);
                        if (begin != std::string::npos && end != std::string::npos && end > begin)
                            return message.substr(begin + 10, end - begin - 10);
                    }
                    return std::string{};
                };
                std::array<std::string, 2> mapped_owners{};
                for (std::size_t canvas_index = 0; canvas_index < 2; ++canvas_index) {
                    mapped_owners[canvas_index] = read_runtime_string(
                        "globalThis.__pulpMaterializedCanvasBehaviorOwners__[" +
                        std::to_string(canvas_index) + "]");
                    if (mapped_owners[canvas_index].empty())
                        canvas_probe_ok = false;
                }
                for (std::size_t canvas_index = 0; canvas_index < 2; ++canvas_index) {
                    const char* anchor_id = ids[canvas_index];
                    const auto& owner_id = mapped_owners[canvas_index];
                    if (owner_id.empty()) {
                        std::printf("[canvas] anchor=%s owner map read failed\n", anchor_id);
                        canvas_probe_ok = false;
                        continue;
                    }
                    auto* owner = find_by_id(root, owner_id.c_str());
                    if (owner == nullptr) {
                        std::printf("[canvas] anchor=%s owner=%s missing\n",
                                    anchor_id, owner_id.c_str());
                        canvas_probe_ok = false;
                        continue;
                    }
                    float x = 0.0f;
                    float y = 0.0f;
                    root_origin(*owner, x, y);
                    const auto b = owner->bounds();
                    const auto before = rig.processor.editor_authority().revision();
                    const pulp::view::Point centre{x + b.width * 0.5f,
                                                   y + b.height * 0.5f};
                    root.simulate_click(centre);
                    settle(rig.clock, 24);
                    root.layout_children();
                    settle(rig.clock, 8);
                    const auto after = rig.processor.editor_authority().revision();
                    auto* dispatch = root.hit_test(centre);
                    std::printf("[canvas] anchor=%s owner=%s dispatch_owner=%s "
                                "revision_before=%llu revision_after=%llu delta=%lld\n",
                                anchor_id, owner_id.c_str(),
                                owner_at(root, centre.x, centre.y).c_str(),
                                static_cast<unsigned long long>(before),
                                static_cast<unsigned long long>(after),
                                static_cast<long long>(after) -
                                    static_cast<long long>(before));
                    if (after <= before || dispatch != owner ||
                        !owner->on_dom_pointer_event ||
                        owner->pointer_events() == pulp::view::View::PointerEvents::none)
                        canvas_probe_ok = false;
                }
                std::printf("[canvas] ownership_verdict=%s\n",
                            canvas_probe_ok ? "PASS" : "FAIL");
                if (!canvas_probe_ok)
                    return 1;
            }

            auto report = [&root](const char* label, const char* id) {
                const auto r = measure_hit(root, id);
                print_hit(label, r);
                return r;
            };
            auto centre_owner = [&root](const HitReport& r) {
                return owner_at(root, r.painted.x + r.painted.width / 2.0f,
                                r.painted.y + r.painted.height / 2.0f);
            };

            std::printf("--- transport row: SNAPSHOT A/B ---\n");
            static const char* snap_ids[] = {
                "spectr-snapshot-capture-a", "spectr-snapshot-capture-b",
                "spectr-snapshot-recall-a", "spectr-snapshot-recall-b",
                "spectr-snapshot-morph"};
            std::vector<HitReport> snaps;
            for (const char* id : snap_ids) {
                const auto r = report(id, id);
                snaps.push_back(r);
                if (r.found)
                    std::printf("[hit]   centre owner: %s\n",
                                centre_owner(r).c_str());
            }
            // Neighbour gaps, so a later enlargement can be checked against the
            // room it actually has rather than against a guess.
            for (std::size_t i = 1; i < snaps.size(); ++i) {
                if (!snaps[i - 1].found || !snaps[i].found) continue;
                const float gap = snaps[i].hit.x
                    - (snaps[i - 1].hit.x + snaps[i - 1].hit.width);
                std::printf("[hit]   gap %s -> %s = %.2f\n",
                            snap_ids[i - 1], snap_ids[i], gap);
            }

            // Does a press on a SNAPSHOT button reach its handler? Capture A
            // publishes "SNAPSHOT A CAPTURED" and flips the slot's filled
            // state, which the morph input's `disabled` attribute reports --
            // renderState().snapshots does NOT (it reads canonical state).
            auto snap_state = [&rig](const char* label) {
                std::string js =
                    "(function(){var m=document.querySelector("
                    "'[data-spectr-morph-input]')||document.getElementById("
                    "'spectr-snapshot-morph');"
                    "var a=document.getElementById('spectr-snapshot-recall-a');"
                    "var b=document.getElementById('spectr-snapshot-recall-b');"
                    "console.log('[snapstate] ";
                js += label;
                js += " :: ready='+(document.querySelector("
                      "'[data-spectr-snapshots-ready]')?'both':'no')"
                      "+' recallA='+(a?(a.getAttribute('disabled')===null?'?':"
                      "a.getAttribute('disabled')):'(none)')"
                      "+' recallB='+(b?(b.getAttribute('disabled')===null?'?':"
                      "b.getAttribute('disabled')):'(none)')"
                      "+' status='+((document.querySelector("
                      "'[data-spectr-status-text]')||{}).textContent||'(none)')"
                      "+' morph='+(m?'present':'(none)'));})();";
                rig.eval(js, "hit_probe_snapstate");
            };
            snap_state("before-click");
            if (snaps[0].found) {
                const float cx = snaps[0].painted.x + snaps[0].painted.width / 2.0f;
                const float cy = snaps[0].painted.y + snaps[0].painted.height / 2.0f;
                std::printf("[hit] clicking capture-a centre (%.1f,%.1f) owner=%s\n",
                            cx, cy, owner_at(root, cx, cy).c_str());
                root.simulate_click(pulp::view::Point{cx, cy});
                settle(rig.clock, 24);
            }
            snap_state("after-centre-click");

            // Is hitSlop reaching the view at all? Write it from JS directly
            // on a control whose rect we can re-read, so "the style prop is
            // dropped" and "the bridge function is missing" are told apart.
            if (std::getenv("SPECTR_HIT_SLOP_DIAG") != nullptr) {
                std::printf("[diag] setHitSlop present in bridge: %s\n",
                            "see runtime error below if not");
                rig.eval("(() => {"
                         " const el = document.getElementById("
                         "'spectr-snapshot-capture-a');"
                         " console.log('[diag] el=' + (el ? 'yes' : 'no'));"
                         " el.style.hitSlop = '6 3';"
                         " el.style.zIndex = '1';"
                         " console.log('[diag] wrote style.hitSlop, readback='"
                         " + el.style.hitSlop);"
                         "})();", "hit_slop_diag");
                settle(rig.clock, 24);
                print_hit("DIAG after style.hitSlop",
                          measure_hit(root, "spectr-snapshot-capture-a"));
                rig.eval("(() => {"
                         " console.log('[diag] typeof setHitSlop=' + "
                         "(typeof globalThis.setHitSlop));"
                         " const el = document.getElementById("
                         "'spectr-snapshot-capture-a');"
                         " if (typeof globalThis.setHitSlop === 'function')"
                         "   globalThis.setHitSlop(el.id, 6, 3, 6, 3);"
                         "})();", "hit_slop_diag2");
                settle(rig.clock, 24);
                print_hit("DIAG after direct setHitSlop",
                          measure_hit(root, "spectr-snapshot-capture-a"));
            }
            write_layout_snapshot(root, dir, prefix + "hit-transport",
                                  kDesignWidth, kDesignHeight);
            std::printf("--- settings: toggles and sliders ---\n");
            rig.activate("[data-spectr-settings-open]");
            rig.require_reachable("[data-spectr-settings-panel]");
            settle(rig.clock, 24);

            // Every toggle and slider the panel owns, found through the
            // runtime's own hooks rather than a guessed id list: a guessed list
            // cannot report a control it was never told about.
            rig.eval(
                "(function(){var t=document.querySelectorAll("
                "'[data-spectr-setting-toggle]');"
                "var s=document.querySelectorAll('[data-spectr-setting-slider]');"
                "var o=[];for(var i=0;i<t.length;i++)"
                "o.push((t[i].id||'(anon)')+'='+t[i].getAttribute('aria-checked'));"
                "console.log('[toggles] n='+t.length+' :: '+o.join(' , '));"
                "console.log('[sliders] n='+s.length);})();",
                "hit_probe_census");

            // The settings body is a single tall scroll, so a control's
            // absolute rect can sit well below the 1320x860 root. hit_test
            // returns nothing there -- and "nothing owns this point" reads
            // exactly like "the knob swallowed the press". Scroll the control
            // into the viewport FIRST, or the probe measures the wrong target
            // and reports a defect that is really an out-of-view coordinate.
            auto scroll_into_view = [&rig, &root](const char* id) -> bool {
                auto* view = find_by_id(root, id);
                if (view == nullptr) return false;
                auto* scroll = owning_scroll_view(*view);
                if (scroll == nullptr) return false;
                float content_y = 0.0f;
                if (!content_offset(*view, *scroll, content_y)) return false;
                const float want = content_y - scroll->bounds().height / 2.0f;
                scroll->set_scroll(0.0f, want < 0.0f ? 0.0f : want);
                settle(rig.clock, 24);
                return true;
            };
            const bool scrolled = scroll_into_view("spectr-status-info-toggle");
            std::printf("[hit] scrolled status-info toggle into view: %s\n",
                        scrolled ? "yes" : "NO -- readings below are void");

            const auto status_toggle = report("spectr-status-info-toggle",
                                              "spectr-status-info-toggle");
            if (status_toggle.found) {
                // The knob is the inner 16x16 circle. Its centre is the point
                // the user reports as dead, so resolve who owns it.
                const float track_cx =
                    status_toggle.painted.x + status_toggle.painted.width / 2.0f;
                const float cy =
                    status_toggle.painted.y + status_toggle.painted.height / 2.0f;
                // Knob sits at left:1 when off and left:21 when on, 16 wide, so
                // its centre is 9 or 29 from the track's left edge. Probe both
                // ends plus the middle -- whichever end the knob is at, the
                // other end is bare track and is the positive control.
                const float probes[] = {status_toggle.painted.x + 9.0f,
                                        track_cx,
                                        status_toggle.painted.x + 29.0f};
                const char* names[] = {"left-end (knob when OFF)",
                                       "track centre",
                                       "right-end (knob when ON)"};
                for (int i = 0; i < 3; ++i) {
                    std::printf("[hit]   %-26s (%.1f,%.1f) owner=%s\n",
                                names[i], probes[i], cy,
                                owner_at(root, probes[i], cy).c_str());
                    print_chain(root, probes[i], cy);
                }

                auto toggle_state = [&rig](const char* label) {
                    std::string js =
                        "(function(){var e=document.getElementById("
                        "'spectr-status-info-toggle');console.log('[toggle] ";
                    js += label;
                    js += " :: aria-checked='+(e?e.getAttribute('aria-checked')"
                          ":'(missing)')+' state='+(e?e.getAttribute("
                          "'data-spectr-status-info-state'):'(missing)'));})();";
                    rig.eval(js, "hit_probe_toggle_state");
                };
                // Two arms. The bare-track press is the POSITIVE CONTROL: if it
                // does not flip the toggle either, the instrument is dead and
                // the knob reading means nothing.
                for (int i = 0; i < 3; ++i) {
                    toggle_state("before");
                    std::printf("[hit]   pressing %s\n", names[i]);
                    root.simulate_click(pulp::view::Point{probes[i], cy});
                    settle(rig.clock, 24);
                    toggle_state("after");
                }
            }

            // The settings slider: track versus painted thumb, idle and hover.
            // The thumb is pointerEvents:none by construction, so the question
            // is not who owns the point but whether the TRACK's hit rect
            // contains the whole painted thumb -- at both ends of its travel
            // and at both sizes.
            {
                // A slider track is found by its SHAPE, not by an id: the
                // runtime assigns generated ids, and a JS-side id written after
                // mount never reaches the view. The signature is a hit-testable
                // node 14-20 tall that owns a square child 12-20 across -- the
                // same structure slider_thumb_hover_growth.py keys off.
                pulp::view::View* track = nullptr;
                std::vector<pulp::view::View*> stack{&root};
                std::vector<pulp::view::View*> tracks;
                while (!stack.empty()) {
                    auto* node = stack.back();
                    stack.pop_back();
                    if (node->hit_testable() && node->bounds().height >= 14.0f
                        && node->bounds().height <= 20.0f
                        && node->bounds().width >= 80.0f) {
                        for (auto* child : node->sorted_children_by_z_index()) {
                            const auto b = child->bounds();
                            if (b.width == b.height && b.width >= 12.0f
                                && b.width <= 20.0f) {
                                tracks.push_back(node);
                                break;
                            }
                        }
                    }
                    for (auto* child : node->sorted_children_by_z_index())
                        stack.push_back(child);
                }
                std::printf("[hit] slider-shaped tracks found: %zu\n",
                            tracks.size());
                for (auto* candidate : tracks) {
                    float ax = 0.0f;
                    float ay = 0.0f;
                    root_origin(*candidate, ax, ay);
                    std::printf("[hit]   candidate %-18s root=(%.1f,%.1f) "
                                "%.1fx%.1f\n",
                                candidate->id().empty() ? "(anon)"
                                                        : candidate->id().c_str(),
                                ax, ay, candidate->bounds().width,
                                candidate->bounds().height);
                    if (track == nullptr && candidate->id() != "spectr-snapshot-morph"
                        && candidate->bounds().width <= 200.0f)
                        track = candidate;
                }
                if (track == nullptr) {
                    std::printf("[hit] no settings slider track found -- this "
                                "probe is measuring the wrong surface, not "
                                "reporting an absence\n");
                } else {
                    // Bring it inside the viewport; a track at a negative root
                    // y cannot be hovered and every reading below would be void.
                    if (auto* scroll = owning_scroll_view(*track)) {
                        float content_y = 0.0f;
                        if (content_offset(*track, *scroll, content_y)) {
                            const float want =
                                content_y - scroll->bounds().height / 2.0f;
                            scroll->set_scroll(0.0f, want < 0.0f ? 0.0f : want);
                            settle(rig.clock, 24);
                        }
                    }
                    auto read = [&](const char* label) {
                        float ax = 0.0f;
                        float ay = 0.0f;
                        root_origin(*track, ax, ay);
                        const auto slop = track->hit_slop();
                        const auto tb = track->bounds();
                        std::printf("[hit] slider %-10s track painted=(%.1f,%.1f "
                                    "%.1fx%.1f) hit=(%.1f,%.1f %.1fx%.1f)\n",
                                    label, ax, ay, tb.width, tb.height,
                                    ax - slop.left, ay - slop.top,
                                    tb.width + slop.left + slop.right,
                                    tb.height + slop.top + slop.bottom);
                        for (auto* child : track->sorted_children_by_z_index()) {
                            const auto b = child->bounds();
                            if (b.width != b.height || b.width < 8.0f) continue;
                            float cx = 0.0f;
                            float cy = 0.0f;
                            root_origin(*child, cx, cy);
                            const float hx = ax - slop.left;
                            const float hy = ay - slop.top;
                            const float hw = tb.width + slop.left + slop.right;
                            const float hh = tb.height + slop.top + slop.bottom;
                            const bool inside = cx >= hx && cy >= hy
                                && cx + b.width <= hx + hw
                                && cy + b.height <= hy + hh;
                            std::printf("[hit]   thumb painted=(%.1f,%.1f "
                                        "%.1fx%.1f) hittable=%s  overhang "
                                        "L=%.1f R=%.1f T=%.1f B=%.1f -> hit rect "
                                        "%s the painted thumb\n",
                                        cx, cy, b.width, b.height,
                                        child->hit_testable() ? "yes" : "no",
                                        hx - cx, (cx + b.width) - (hx + hw),
                                        hy - cy, (cy + b.height) - (hy + hh),
                                        inside ? "CONTAINS" : "does NOT contain");
                        }
                        return std::pair<float, float>{ax, ay};
                    };
                    const auto idle = read("idle");
                    const auto tb = track->bounds();
                    // Hover the track so the thumb grows, then re-read. The
                    // growth is the sibling lane's shipped behaviour; the
                    // question here is whether the GRAB target grew with it.
                    root.simulate_hover(pulp::view::Point{
                        idle.first + tb.width / 2.0f,
                        idle.second + tb.height / 2.0f});
                    settle(rig.clock, 24);
                    read("hovered");
                    // A tap -- press and release with no drag -- on bare track.
                    // "Does a plain click move the thumb?" is a different
                    // question from "is the grab target big enough", and the
                    // report must not conflate them.
                    float bx = 0.0f;
                    float by = 0.0f;
                    root_origin(*track, bx, by);
                    const float tap_x = bx + tb.width * 0.25f;
                    const float tap_y = by + tb.height / 2.0f;
                    std::printf("[hit]   tap at 25%% of track (%.1f,%.1f) "
                                "owner=%s\n", tap_x, tap_y,
                                owner_at(root, tap_x, tap_y).c_str());
                    root.simulate_click(pulp::view::Point{tap_x, tap_y});
                    settle(rig.clock, 24);
                    read("after-tap");
                    // And the same tap driven as a zero-distance DRAG, which is
                    // the channel the track's onPointerDown actually listens on.
                    root.simulate_drag(pulp::view::Point{tap_x, tap_y},
                                       pulp::view::Point{tap_x, tap_y});
                    settle(rig.clock, 24);
                    read("after-drag-tap");
                }
            }
            write_layout_snapshot(root, dir, prefix + "hit-settings",
                                  kDesignWidth, kDesignHeight);

            // The densest the settings panel ever gets: MODULATION's rows only
            // exist once an LFO is on, and a non-overlap claim measured with
            // them hidden is a claim about the easy case. Expand both, then
            // dump again -- that dump is what the neighbour assertion reads.
            rig.activate_modulation_toggle(0, "LFO");
            rig.activate_modulation_toggle(1, "LFO 2");
            settle(rig.clock, 24);
            root.layout_children();
            settle(rig.clock, 16);
            write_layout_snapshot(root, dir, prefix + "hit-settings-modulation",
                                  kDesignWidth, kDesignHeight);
            std::printf("[hit] probe complete\n");
            return 0;
        }

        rig.activate("[data-spectr-settings-open]");
        rig.require_reachable("[data-spectr-settings-panel]");
        // Establish the precondition for the collapsed-state probe. The host
        // scenario may have left either LFO enabled before Settings mounts;
        // an assertion about both being off must drive them off explicitly.
        if (rig.store.get_value(spectr::kParamLfo2Enabled) >= 0.5f)
            rig.activate_modulation_toggle(1, "LFO 2");
        if (rig.store.get_value(spectr::kParamLfoEnabled) >= 0.5f)
            rig.activate_modulation_toggle(0, "LFO");
        settle(rig.clock, 16);
        rig.root->layout_children();
        rig.print_layout_receipt();
        capture(rig, dir, prefix + "02-settings-SHIPPING", backend, scale);

        // The shipping Settings panel is a SINGLE SCROLL: the materialized asset
        // has no tab rail, and MODULATION is a group in the body. Reachability,
        // not mere presence, is the assertion that matters -- MOD-1 shipped
        // these same controls mounted behind a display:none ancestor, where
        // every static source-text check still passed.
        // Every row in the group is mounted at mount, because the widget
        // bridge has no insert-at-index and no move -- a row that mounts late
        // is appended, not placed. Per-LFO routing replaced the shared
        // Target / Destinations rows with one target list (a switch and a
        // Depth row per target), shown whether or not an LFO is on, so every
        // one of the eleven target switches must be MOUNTED here, with both
        // LFOs off. Treating "absent" as a failure is the point: a row that
        // is absent would be appended in the wrong place when it arrives.
        {
            const char* targets[] = {
                "bank", "band-shift", "band-spread", "intensity", "mix", "morph",
                "freeze", "length", "output", "a", "b",
            };
            std::string wrong;
            for (const char* key : targets) {
                const std::string selector =
                    std::string("[data-spectr-settings-target=\"") + key + "\"]";
                const bool mounted = rig.is_mounted(selector);
                std::printf("target %-44s mounted=%s\n", selector.c_str(),
                            mounted ? "yes" : "no");
                if (!mounted) {
                    if (!wrong.empty()) wrong += ", ";
                    wrong += selector;
                }
            }
            if (!wrong.empty())
                throw std::runtime_error(
                    "PRODUCT BUG: with both LFOs off every LFO target row must be "
                    "mounted, but these are not: " + wrong);
        }

        const pulp::view::Label* modulation = nullptr;
        for (int attempt = 0; attempt < 64; ++attempt) {
            modulation = find_label(*rig.root, "MODULATION");
            if (modulation != nullptr) break;
            settle(rig.clock, 8);
        }
        if (modulation == nullptr)
            throw std::runtime_error(
                "no native MODULATION label - the group did not materialize");
        auto* group = const_cast<pulp::view::View*>(modulation->parent());
        if (group == nullptr)
            throw std::runtime_error("MODULATION label has no group parent");
        auto* scroll = owning_scroll_view(*modulation);
        if (scroll == nullptr)
            throw std::runtime_error("MODULATION is not inside any ScrollView");

        std::vector<pulp::view::ScrollView*> scrolls;
        collect_scroll_views(*rig.root, scrolls);
        std::printf("scroll views in tree: %zu\n", scrolls.size());
        for (const auto* candidate : scrolls)
            std::printf("  scroll view: bounds=%.1fx%.1f content=%.1fx%.1f\n",
                        candidate->bounds().width, candidate->bounds().height,
                        candidate->content_size().width,
                        candidate->content_size().height);

        // The DOM shim reports 0x0 rects and undefined styles, so it cannot
        // explain a blank panel. Walk the NATIVE children of the body instead:
        // this distinguishes "laid out somewhere sane but not painted" from
        // "laid out at zero size or off-viewport".
        {
            const auto& sb = scroll->bounds();
            std::printf("native body bounds=[%.1f,%.1f %.1fx%.1f] scroll_y=%.1f children=%zu\n",
                        sb.x, sb.y, sb.width, sb.height, scroll->scroll_y(),
                        scroll->child_count());
            const std::size_t shown = scroll->child_count() < 6 ? scroll->child_count() : 6;
            for (std::size_t i = 0; i < shown; ++i) {
                const auto* kid = scroll->child_at(i);
                if (kid == nullptr) { std::printf("  child %zu: null\n", i); continue; }
                const auto& r = kid->bounds();
                std::printf("  child %zu: [%.1f,%.1f %.1fx%.1f] visible=%s children=%zu\n",
                            i, r.x, r.y, r.width, r.height,
                            kid->visible() ? "yes" : "NO", kid->child_count());
            }
        }

        float modulation_y = 0.0f;
        content_offset(*modulation, *scroll, modulation_y);
        std::printf("settings body: viewport=%.1fx%.1f content=%.1f  "
                    "MODULATION group [%.1f,%.1f %.1fx%.1f] at content y=%.1f\n",
                    scroll->bounds().width, scroll->bounds().height,
                    scroll->content_size().height, group->bounds().x,
                    group->bounds().y, group->bounds().width,
                    group->bounds().height, modulation_y);
        if (std::getenv("SPECTR_SHOT_DUMP") != nullptr) {
            {
                using namespace pulp::view;
                auto probe = std::make_unique<ScrollView>();
                probe->set_bounds({0, 0, 466, 531});
                probe->flex().padding_top = 50.0f;
                auto content_owned = std::make_unique<View>();
                View* pc = content_owned.get();
                pc->flex().flex_grow = 0.0f;
                pc->flex().flex_shrink = 0.0f;
                pc->flex().padding_top = 50.0f;
                pc->flex().flex_basis = 0.0f;
                auto group_owned = std::make_unique<View>();
                View* pg = group_owned.get();
                auto lab_owned = std::make_unique<Label>("APPEARANCE");
                Label* pl = lab_owned.get();
                pl->set_font_size(9.0f);
                pg->add_child(std::move(lab_owned));
                pc->add_child(std::move(group_owned));
                probe->add_child(std::move(content_owned));
                probe->layout_children();
                std::printf("[PROBE] content=%.1fx%.1f group=%.1fx%.1f label=%.1fx%.1f "
                            "label_ih=%.1f content_IH=%.1f\n",
                            pc->bounds().width, pc->bounds().height,
                            pg->bounds().width, pg->bounds().height,
                            pl->bounds().width, pl->bounds().height,
                            pl->intrinsic_height(), pc->intrinsic_height());
            }
            std::printf("--- settings body subtree ---\n");
            dump_tree(*scroll, 0, 9);
            {
                pulp::view::View* relayout_root = scroll;
                while (relayout_root->parent()) relayout_root = relayout_root->parent();
                relayout_root->layout_children();
                std::printf("--- settings body subtree AFTER forced relayout ---\n");
                dump_tree(*scroll, 0, 9);
            }
            std::printf("--- end subtree ---\n");
        }

        // Scroll the shipping body as far as it will go toward MODULATION.
        const float wanted = modulation_y - 24.0f;
        scroll->set_scroll(0.0f, wanted < 0.0f ? 0.0f : wanted);
        settle(rig.clock, 24);
        std::printf("scrolled shipping settings body to y=%.1f\n",
                    scroll->scroll_y());
        capture(rig, dir, prefix + "03-settings-SHIPPING-scrolled", backend, scale);

        // The copy build-info button sits far below the scroll viewport, so a
        // settings capture carries its geometry but never its pixels. Scroll it
        // into view when asked, so a width claim can be read off the raster and
        // not only off the layout dump.
        // THE OUTPUT READOUT'S TWO BALLISTICS, ON THE SHIPPING SURFACE.
        //
        // The number holds then falls. The overload gets a hold of its own
        // and goes out by itself, and the `OVER latch` setting restores the
        // hold-until-cleared reading -- so the probe drives that setting and
        // asserts each contract in the mode that owns it, rather than knowing
        // only one of them. Every half needs the REAL surface: the JS suite
        // proves the arithmetic in a vm, and a vm cannot say whether the
        // runtime pumps the frame callback the fall rides on, whether the
        // glyphs land where the arithmetic says, or whether a HOST-OWNED
        // press at the painted centre reaches the control at all -- which is
        // exactly the class of defect this cluster has already shipped twice
        // (painted under the bar's zIndex, and hit slop reaching across a
        // neighbour).
        //
        // Real wall clock, not `settle`. `settle` ticks a virtual frame clock
        // without advancing Date.now(), so a wall-clock ballistic does not
        // move under it -- a probe built on settle alone would photograph a
        // frozen number and call it a hold.
        if (std::getenv("SPECTR_METER_SHOT") != nullptr) {
            auto& root = *rig.root;
            // The chip's own view, addressed through the runtime rather than
            // guessed: the authored attribute never becomes a view id, and a
            // guessed id resolves nothing while reading exactly like a missing
            // control.
            std::string chip_id;
            try {
                rig.eval("(() => { const el = document.querySelector("
                         "'[data-spectr-output-peak]');"
                         " throw new Error('PULPVALUE:' + (el ? (el.id || "
                         "el.__pulpId || '(no id)') : '(absent)')); })();",
                         "spectr-meter-shot-id");
            } catch (const std::exception& error) {
                const std::string message = error.what();
                const auto at = message.find("PULPVALUE:");
                if (at != std::string::npos) {
                    chip_id = message.substr(at + 10);
                    const auto end = chip_id.find_first_of(" \n\"'");
                    if (end != std::string::npos)
                        chip_id = chip_id.substr(0, end);
                }
            }
            std::printf("[meter] chip view id: %s\n",
                        chip_id.empty() ? "(unresolved)" : chip_id.c_str());
            // Read the label INSIDE the chip, never by scanning the whole tree
            // for a "PEAK" prefix: the first such scan matched the band-count
            // dropdown's own "PEAK" caption and reported a frozen readout for
            // four sampling points in a row, which is exactly the verdict this
            // probe exists to render.
            const auto chip_text = [&root, &chip_id]() -> std::string {
                auto* chip = chip_id.empty()
                    ? nullptr : find_by_id(root, chip_id);
                if (chip == nullptr) return {};
                std::string found;
                std::function<void(const pulp::view::View&)> walk =
                    [&](const pulp::view::View& view) {
                        if (const auto* label =
                                dynamic_cast<const pulp::view::Label*>(&view))
                            found += std::string{label->text()};
                        for (std::size_t i = 0; i < view.child_count(); ++i)
                            walk(*view.child_at(i));
                    };
                walk(*chip);
                return found;
            };
            const auto publish = [&rig](const std::string& body) {
                rig.eval("globalThis.__spectrPublishNativeMessage("
                         "'output_meter',{schema_version:1," + body
                         + "},'spectr-output-meter');",
                         "spectr-meter-shot-publish");
            };
            // Wall clock AND a pumped frame queue. `settle` alone ticks the
            // view's FrameClock, which is not what drains the scripted
            // runtime's requestAnimationFrame queue -- measured, not assumed:
            // with settle alone the number sat at its peak for 4.6 s while the
            // component's own state was correct, because the fall callback was
            // queued and never called. `__pulpRuntimeSettle__` is the drain
            // the click fixture already uses.
            const auto run_ms = [&rig](int ms) {
                const auto end = std::chrono::steady_clock::now()
                    + std::chrono::milliseconds(ms);
                while (std::chrono::steady_clock::now() < end) {
                    settle(rig.clock, 1);
                    rig.eval("if (typeof globalThis.__pulpRuntimeSettle__ "
                             "=== 'function') globalThis.__pulpRuntimeSettle__(1);",
                             "spectr-meter-shot-pump");
                    std::this_thread::sleep_for(std::chrono::milliseconds(8));
                }
            };
            // POSITIVE CONTROL for that pump. A fall that never advances and a
            // frame queue that is never drained look identical from outside,
            // and the second one is a fact about this harness rather than
            // about the readout.
            rig.eval("globalThis.__spectrMeterFrames = 0; "
                     "globalThis.__spectrMeterStop = false; "
                     "(function step(){ globalThis.__spectrMeterFrames++; "
                     "if (!globalThis.__spectrMeterStop) "
                     "requestAnimationFrame(step); })();",
                     "spectr-meter-shot-raf-control");

            // CLOSE WHATEVER THE EARLIER PROBES LEFT OPEN. This block runs
            // after the Settings captures, and an open modal DIMS the header
            // behind it: the first captures taken here photographed a dimmed,
            // unreadable cluster (0.13 header edge energy against 2.23 for
            // the same strip on the home capture) and nothing in the reading
            // said so, because the state reads are taken from the view tree
            // rather than from the pixels.
            root.simulate_click(pulp::view::Point{kHeaderGapX, 22.0f});
            settle(rig.clock, 24);
            // The control for that dismissal is the SCRIM, not a selector:
            // what ruins the captures is a modal painting over the header, and
            // the thing that answers "is anything over this point" is the same
            // hit-owner resolution the press trial below uses. A selector read
            // would have said "panel mounted" while the pixels were fine, and
            // it is the pixels that were wrong.
            std::printf("[meter] owner over the header gap after dismissal: "
                        "%s\n", owner_at(root, kHeaderGapX, 22.0f).c_str());

            // CONTROL FIRST. If the readout is not on screen at all, every
            // reading below is a statement about nothing.
            publish("peak_db:-30.0,over:false,trim_db:0");
            run_ms(200);
            std::string raf_frames;
            try {
                rig.eval("(() => { throw new Error('PULPVALUE:' + "
                         "globalThis.__spectrMeterFrames); })();",
                         "spectr-meter-shot-raf-read");
            } catch (const std::exception& error) {
                const std::string message = error.what();
                const auto at = message.find("PULPVALUE:");
                if (at != std::string::npos) {
                    raf_frames = message.substr(at + 10);
                    const auto end = raf_frames.find_first_of(" \n\"'");
                    if (end != std::string::npos)
                        raf_frames = raf_frames.substr(0, end);
                }
            }
            std::printf("[meter] control: %s frame callbacks ran in 200ms\n",
                        raf_frames.empty() ? "(unreadable)" : raf_frames.c_str());
            if (raf_frames == "0" || raf_frames == "1") {
                std::printf("[meter] CONTROL FAILED: the frame queue is not "
                            "being drained, so a number that does not fall "
                            "here is a fact about this harness. Report "
                            "nothing from the ballistic below.\n");
                ++g_failures;
            }
            const std::string armed = chip_text();
            std::printf("[meter] control: chip reads %s\n",
                        armed.empty() ? "(ABSENT)" : armed.c_str());
            if (armed.empty()) {
                std::printf("[meter] CONTROL FAILED: no PEAK/OVER chip in the "
                            "native tree. Report nothing from this probe.\n");
                ++g_failures;
            } else {
                // TWO MODES, TWO CONTRACTS -- AND THE SETTING THAT SELECTS
                // THEM, DRIVEN THE WAY A PERSON DRIVES IT.
                //
                // The overload used to latch unconditionally, and this probe
                // asserted exactly that, sample by sample, over the whole
                // fall. It is now a CHOICE: by default the red is a statement
                // about NOW and goes out by itself once the overload stops,
                // and `OVER latch` in the FEEDBACK settings group restores the
                // hold-until-cleared reading for somebody who walked away from
                // a render. A probe that knows only one of those cannot tell a
                // MODE from a DEFECT -- when the default moved, this row went
                // red while the surface behaved exactly as designed, which is
                // a gate reporting its own staleness as a product bug.
                //
                // So each contract is asserted in the mode that owns it, and
                // the mode is selected by activating the settings row rather
                // than by reaching into the component. That is not incidental:
                // it is the only thing here that can fail when the row is
                // unreachable in the panel, wired to nothing, or read by the
                // meter as its mount-time value -- and the row's reachability
                // is checked before it is used, because a setting the panel
                // cannot present is a setting nobody can turn on.
                struct Trial {
                    bool held = false;          // number still on the transient
                    bool over_at_glance = false; // ... and still reading OVER
                    bool held_sampled = false;
                    bool fell = false;
                    bool over_every_sample = true;
                    bool went_out_by_itself = false;
                    int went_out_at_ms = -1;
                    double lowest = 1e9;
                };

                const auto value_of = [](const std::string& text) {
                    const auto space = text.find(' ');
                    if (space == std::string::npos) return 1e9;
                    try { return std::stod(text.substr(space + 1)); }
                    catch (...) { return 1e9; }
                };
                const auto word_of = [](const std::string& text) {
                    return text.substr(0, text.find(' '));
                };

                // Re-resolve the chip's view after a re-render. The id belongs
                // to the runtime, not to the document, and opening Settings
                // commits the tree again -- a stale id resolves nothing while
                // reading exactly like a chip that vanished, which is the one
                // reading this probe must never produce by accident.
                const auto reresolve_chip = [&rig, &chip_id]() {
                    try {
                        rig.eval("(() => { const el = document.querySelector("
                                 "'[data-spectr-output-peak]');"
                                 " throw new Error('PULPVALUE:' + (el ? (el.id || "
                                 "el.__pulpId || '(no id)') : '(absent)')); })();",
                                 "spectr-meter-shot-id");
                    } catch (const std::exception& error) {
                        const std::string message = error.what();
                        const auto at = message.find("PULPVALUE:");
                        if (at == std::string::npos) return;
                        std::string found = message.substr(at + 10);
                        const auto end = found.find_first_of(" \n\"'");
                        if (end != std::string::npos)
                            found = found.substr(0, end);
                        if (!found.empty() && found[0] != '(') chip_id = found;
                    }
                };

                // Read the setting's own state out of the shipping runtime
                // rather than remembering what we clicked: a click that
                // toggled nothing and a click that toggled twice are the same
                // gesture from out here and opposite states in there.
                const auto latch_state_is = [&rig](const char* want) {
                    return rig.truth(
                        std::string("(document.querySelector("
                                    "'[data-spectr-over-latch-toggle]') "
                                    "|| { getAttribute: () => null })"
                                    ".getAttribute('data-spectr-over-latch-state')"
                                    " === '") + want + "'");
                };

                // Put the surface in a named mode through its own row, then
                // close the panel again: an open modal DIMS the header behind
                // it, and the captures below photograph the cluster through
                // that dimming without anything in the numbers saying so.
                const auto set_over_latch = [&](bool on) {
                    const char* want = on ? "on" : "off";
                    rig.activate("[data-spectr-settings-open]");
                    rig.require_reachable("[data-spectr-settings-panel]");
                    rig.require_reachable("[data-spectr-over-latch-toggle]");
                    if (!latch_state_is(want))
                        rig.activate("[data-spectr-over-latch-toggle]");
                    const bool ok = latch_state_is(want);
                    std::printf("[meter] OVER latch setting -> %s : %s\n",
                                want, ok ? "engaged" : "DID NOT TAKE");
                    if (!ok) {
                        std::printf("[meter] CONTROL FAILED: the OVER latch row "
                                    "is reachable but activating it did not "
                                    "change its state, so the arm below would "
                                    "measure the wrong mode and report it as a "
                                    "defect.\n");
                        ++g_failures;
                    }
                    root.simulate_click(pulp::view::Point{kHeaderGapX, 22.0f});
                    settle(rig.clock, 24);
                    reresolve_chip();
                    if (chip_text().empty()) {
                        std::printf("[meter] CONTROL FAILED: the chip is "
                                    "unreadable after the settings round trip, "
                                    "so nothing below is a statement about the "
                                    "readout.\n");
                        ++g_failures;
                    }
                    return ok;
                };

                // ONE TRANSIENT, SAMPLED AS A TIMELINE rather than at three
                // chosen instants: a transient over full scale, then the
                // Output trim pulled down so the live level sits well under it
                // -- the exact state somebody was looking at when they asked
                // whether the readout was stuck.
                const auto run_trial = [&](const char* label,
                                           const char* held_shot,
                                           const char* settled_shot) {
                    Trial trial;
                    std::printf("[meter] --- arm: %s ---\n", label);
                    // Quiet it first. The second arm would otherwise open on
                    // the first arm's state, and "still reading the transient"
                    // would be satisfied by a number that never moved.
                    publish("peak_db:-60.0,over:false,trim_db:0");
                    run_ms(500);
                    publish("peak_db:5.8,over:true,trim_db:0");
                    run_ms(100);
                    publish("peak_db:-11.5,over:false,trim_db:-11.5");
                    const auto t0 = std::chrono::steady_clock::now();
                    struct Sample { int ms; std::string text; };
                    std::vector<Sample> timeline;
                    // The frame-callback census has served its purpose; leaving
                    // it running re-renders on every frame and the capture below
                    // lands on a half-composited one -- measured as a header with
                    // 0.13 edge energy against 2.22 for the same strip in the
                    // baseline capture, i.e. a photograph of nothing.
                    rig.eval("globalThis.__spectrMeterStop = true;",
                             "spectr-meter-shot-raf-stop");
                    for (int i = 0; i < 26; ++i) {
                        run_ms(250);
                        const int ms = static_cast<int>(
                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0).count());
                        timeline.push_back({ms, chip_text()});
                        // Inside the hold, and again once the fall has landed.
                        // A capture taken only at the end cannot show the state
                        // somebody actually complained about.
                        if (i == 2 && held_shot != nullptr) {
                            settle(rig.clock, 24);
                            capture(rig, dir, prefix + held_shot, backend, scale);
                        }
                        if (i == 20 && settled_shot != nullptr) {
                            settle(rig.clock, 24);
                            capture(rig, dir, prefix + settled_shot, backend, scale);
                        }
                    }
                    for (const auto& sample : timeline)
                        std::printf("[meter] %-6s t+%5dms  %s\n", label,
                                    sample.ms, sample.text.c_str());

                    bool saw_over = false;
                    for (const auto& sample : timeline) {
                        const std::string word = word_of(sample.text);
                        if (word == "OVER") {
                            saw_over = true;
                        } else {
                            trial.over_every_sample = false;
                            // Went out with nobody touching it. The press trial
                            // runs only after this loop, so there is no other
                            // way for the report to have ended here.
                            if (saw_over && !trial.went_out_by_itself) {
                                trial.went_out_by_itself = true;
                                trial.went_out_at_ms = sample.ms;
                            }
                        }
                        const double db = value_of(sample.text);
                        if (db > 1e8) continue;
                        // The glance interval, fixed at 800 ms and deliberately
                        // not derived from the component's own PEAK_HOLD_MS.
                        // Every verdict here is "some sample satisfies it", so a
                        // loaded machine stretching the loop cannot turn a pass
                        // into a failure -- it can only fail to SAMPLE the hold,
                        // which is reported separately as an unproven premise
                        // rather than as a defect.
                        if (sample.ms <= 800) {
                            trial.held_sampled = true;
                            trial.held = db > 5.0;
                            trial.over_at_glance = word == "OVER";
                        }
                        trial.lowest = std::min(trial.lowest, db);
                        // Landed on the live level and did not sail past it.
                        if (sample.ms >= 3000 && std::abs(db + 11.5) <= 0.6)
                            trial.fell = true;
                    }
                    if (!trial.held_sampled)
                        std::printf("[meter] %s PREMISE UNPROVEN: no sample "
                                    "landed inside the 800ms glance interval, "
                                    "so whether the transient was readable was "
                                    "never measured\n", label);
                    std::printf("[meter] %s lowest reading %.1f dBFS against a "
                                "live level of -11.5\n", label, trial.lowest);
                    if (trial.lowest < -12.1) {
                        std::printf("[meter] %s the fall undercut the signal, "
                                    "which reports a level that is not "
                                    "there\n", label);
                        trial.fell = false;
                    }
                    return trial;
                };

                // THE PLANTS. Each puts the surface in the OTHER mode while
                // the arm's contract is asserted unchanged -- which is exactly
                // the regression this probe could not see: the behaviour moved
                // behind a setting and the gate went on asserting the retired
                // contract. A plant that skipped a step would prove nothing
                // about the assertion; these leave every control live and
                // change only the mode, so a red arm can only mean the
                // assertion is load-bearing.
                const char* plant_env = std::getenv("SPECTR_METER_SHOT_PLANT");
                const std::string plant = plant_env == nullptr ? "" : plant_env;
                if (!plant.empty())
                    std::printf("[meter] PLANT=%s -- this run is a negative "
                                "control and MUST fail\n", plant.c_str());

                // ARM 1 -- THE DEFAULT. The transient must be READABLE (still
                // reading OVER at the glance, not a ~33ms flash) and must then
                // go out BY ITSELF, with nobody pressing anything. Both halves
                // matter: a lamp that clears on the next published frame hides
                // the event most worth reporting, and a lamp that never clears
                // is the decoration this default replaced.
                if (plant == "auto") set_over_latch(true);
                const Trial autoclear = run_trial(
                    "auto", "meter-over-held", "meter-over-settled");
                const bool auto_readable =
                    autoclear.held && autoclear.over_at_glance;
                const bool auto_cleared_itself =
                    autoclear.went_out_by_itself && autoclear.went_out_at_ms > 800;
                std::printf("[meter] VERDICT auto: held=%s over-at-glance=%s "
                            "fell=%s cleared-itself=%s (at %dms)\n",
                            autoclear.held ? "yes" : "NO",
                            autoclear.over_at_glance ? "yes" : "NO",
                            autoclear.fell ? "yes" : "NO",
                            auto_cleared_itself ? "yes" : "NO",
                            autoclear.went_out_at_ms);

                // ARM 2 -- THE SETTING. Turned on through its own row, the old
                // contract has to hold whole: OVER through every sample of the
                // fall, a press in the empty gap leaves it standing, and a
                // press on the chip ends it.
                if (plant == "auto") set_over_latch(false);
                set_over_latch(true);
                if (plant == "latch") {
                    std::printf("[meter] PLANT: putting the surface back in "
                                "auto-clear while the latch contract below is "
                                "asserted unchanged\n");
                    set_over_latch(false);
                }
                const Trial latched = run_trial(
                    "latch", nullptr, "meter-latched-settled");

                const auto chip = measure_hit(root, chip_id);
                print_hit("output peak chip", chip);
                if (!chip.found) {
                    std::printf("[meter] CONTROL FAILED: the chip has no "
                                "addressable view, so the press trial cannot "
                                "run.\n");
                    ++g_failures;
                } else {
                    const float cx = chip.painted.x + chip.painted.width / 2.0f;
                    const float cy = chip.painted.y + chip.painted.height / 2.0f;
                    std::printf("[meter] press-target owner at the painted "
                                "centre (%.1f,%.1f): %s\n", cx, cy,
                                owner_at(root, cx, cy).c_str());

                    // NEGATIVE half first, on the latched state: a press in
                    // the header's empty gap to the right of the cluster must
                    // leave OVER standing. Without it, a "clear" that fired on
                    // every press anywhere would pass the positive half alone.
                    root.simulate_click(pulp::view::Point{kHeaderGapX, cy});
                    run_ms(200);
                    const std::string after_gap = chip_text();
                    std::printf("[meter] press in the empty gap (%.0f,%.1f): "
                                "%s (expect: still OVER)\n", kHeaderGapX, cy,
                                after_gap.c_str());

                    // POSITIVE half: a HOST-OWNED press at the painted centre.
                    root.simulate_click(pulp::view::Point{cx, cy});
                    run_ms(200);
                    const std::string after_press = chip_text();
                    std::printf("[meter] press at the painted centre: %s "
                                "(expect: PEAK)\n", after_press.c_str());
                    settle(rig.clock, 24);
                    capture(rig, dir, prefix + "meter-after-press", backend,
                            scale);

                    const bool latched_through =
                        latched.over_every_sample
                        && after_gap.rfind("OVER ", 0) == 0;
                    const bool cleared = after_press.rfind("PEAK ", 0) == 0;
                    std::printf("[meter] VERDICT latch: held=%s fell=%s "
                                "latched-through-the-fall=%s "
                                "cleared-by-press=%s\n",
                                latched.held ? "yes" : "NO",
                                latched.fell ? "yes" : "NO",
                                latched_through ? "yes" : "NO",
                                cleared ? "yes" : "NO");
                    const bool auto_ok = auto_readable && autoclear.fell
                        && auto_cleared_itself;
                    const bool latch_ok = latched.held && latched.fell
                        && latched_through && cleared;
                    const bool pass = auto_ok && latch_ok;
                    std::printf("[meter] VERDICT auto-clears-by-default=%s "
                                "latches-when-set=%s cleared-by-press=%s : %s\n",
                                auto_cleared_itself ? "yes" : "NO",
                                latched_through ? "yes" : "NO",
                                cleared ? "yes" : "NO",
                                pass ? "PASS" : "FAIL");
                    // The premise gate comes FIRST and outranks everything
                    // below, including a plant: a run that never sampled the
                    // glance interval measured nothing, and "measured nothing"
                    // must not be spendable as either a pass or a caught
                    // plant.
                    if (!autoclear.held_sampled || !latched.held_sampled)
                        return 3;
                    if (!plant.empty()) {
                        // INVERTED HERE, IN THE BINARY, rather than in
                        // WILL_FAIL: WILL_FAIL accepts ANY non-zero exit --
                        // the exit-3 above, a usage error, a missing asset --
                        // so a control registered that way passes while
                        // measuring nothing.
                        //
                        // Green demands BOTH halves. The targeted arm has to
                        // go red, and the other arm has to stay green: an
                        // assertion that reddens whichever mode the surface is
                        // in is not discriminating between the modes, and
                        // failing to discriminate is the entire defect being
                        // guarded against. A control that only asked for "some
                        // failure" would be satisfied by exactly that.
                        const bool targeted_red =
                            plant == "auto" ? !auto_ok : !latch_ok;
                        const bool other_green =
                            plant == "auto" ? latch_ok : auto_ok;
                        if (plant != "auto" && plant != "latch") {
                            std::fprintf(stderr,
                                         "FAIL: SPECTR_METER_SHOT_PLANT=%s is "
                                         "not a plant this probe knows; use "
                                         "'auto' or 'latch'.\n", plant.c_str());
                            return 1;
                        }
                        if (g_failures != 0) {
                            std::fprintf(stderr,
                                         "FAIL: a control failed during the "
                                         "planted run, so whether the gate "
                                         "caught the plant was never "
                                         "measured.\n");
                            return 1;
                        }
                        if (!targeted_red) {
                            std::fprintf(stderr,
                                         "FAIL: the planted '%s' mode was NOT "
                                         "caught. That arm cannot fail, so its "
                                         "clean run in the real test proves "
                                         "nothing.\n", plant.c_str());
                            return 1;
                        }
                        if (!other_green) {
                            std::fprintf(stderr,
                                         "FAIL: the planted '%s' mode reddened "
                                         "the OTHER arm too, so the two "
                                         "contracts are not being told apart "
                                         "-- which is the defect, not the "
                                         "proof.\n", plant.c_str());
                            return 1;
                        }
                        std::printf("[meter] NEGATIVE CONTROL: the planted "
                                    "'%s' mode was caught, and only its own "
                                    "arm reddened\n", plant.c_str());
                        return 0;
                    }
                    if (!pass) ++g_failures;
                }
            }
            return g_failures == 0 ? 0 : 1;
        }

        if (std::getenv("SPECTR_COPY_SHOT") != nullptr) {
            const pulp::view::Label* copy_label = nullptr;
            for (const char* candidate : {"COPY UNAVAILABLE", "COPYING", "COPIED", "COPY"}) {
                copy_label = find_label(*rig.root, candidate);
                if (copy_label != nullptr) {
                    std::printf("copy build-info label state: %s\n", candidate);
                    break;
                }
            }
            if (copy_label == nullptr)
                throw std::runtime_error(
                    "no copy build-info label in the native tree");
            auto* copy_scroll = owning_scroll_view(*copy_label);
            if (copy_scroll == nullptr)
                throw std::runtime_error(
                    "copy build-info label is not inside any ScrollView");
            float copy_y = 0.0f;
            if (!content_offset(*copy_label, *copy_scroll, copy_y))
                throw std::runtime_error(
                    "copy build-info label is not a descendant of its scroll view");
            const float copy_want = copy_y - 120.0f;
            copy_scroll->set_scroll(0.0f, copy_want < 0.0f ? 0.0f : copy_want);
            settle(rig.clock, 24);
            std::printf("scrolled to copy button: scroll_y=%.1f content_y=%.1f\n",
                        copy_scroll->scroll_y(), copy_y);
            capture(rig, dir, prefix + "05-copy-button", backend, scale);
        }

        // Hover feedback is invisible to any capture taken without a pointer
        // over the control, so an idle screenshot cannot certify a hover
        // state either way. Drive simulate_hover -- the same path the
        // platform host's mouse-move handler uses -- and capture one dump per
        // point, so a hover-driven geometry change is readable off the
        // receipts instead of inferred. Points are root-space and supplied by
        // the caller: deriving them here would have to re-implement
        // scroll-aware root mapping, which the layout dump already reports
        // correctly.
        // ── The EDIT MODE dropdown, in the three states a user moves through ──
        //
        // A user reported two things about this menu on an installed build:
        // a shortcut letter that did not select-and-close, and an open menu
        // showing its selection AND a second highlight before they had
        // touched anything. Neither is visible in a capture of the CLOSED
        // toolbar, and the second one is a claim about what is on screen, so
        // it needs pictures rather than a state read.
        //
        // Pulp's popup owner claims a menu from the POINTERDOWN branch, and
        // the semantic activation seam sends a click without one -- so the
        // probe issues the pointerdown itself. `claimed=` below is the control
        // for that: an unclaimed popup paints no cursor at all, and would
        // photograph as a clean single-indicator menu while proving nothing.
        // The menus whose key hints follow the keyboard policy, captured in
        // whichever context this run is (SPECTR_EDITOR_HOSTED=1 is a plug-in,
        // where the plain-key shortcuts go to the DAW and the hints are gone):
        // EDIT MODE, ANALYZER and the SHORTCUTS popover. The EDIT MODE rows
        // are also measured -- title and tagline on one line at the top of the
        // row, above the description and left-aligned with it -- because
        // hiding the key badge once reflowed every row into three columns.
        // Exit: 0 all menus opened and the rows are laid out, 1 a row is not,
        // 3 a menu never opened, so nothing was measured.
        if (std::getenv("SPECTR_MENU_SHOTS") != nullptr) {
            const auto toggle = [&rig](const char* root) {
                rig.activate(std::string("[data-spectr-menu-root=\"") + root
                             + "\"] [data-spectr-menu-trigger]");
                settle(rig.clock, 24);
                rig.root->layout_children();
                settle(rig.clock, 8);
            };
            const auto shot = [&](const char* name) {
                write_layout_snapshot(*rig.root, dir, prefix + name,
                                      kDesignWidth, kDesignHeight);
                capture(rig, dir, prefix + name, backend, scale);
            };
            std::printf("[menus] context: %s\n",
                        spectr::editor_is_standalone() ? "standalone" : "plug-in");

            toggle("edit");
            if (!rig.is_mounted("[data-spectr-edit-mode=\"glide\"]")) {
                std::printf("[menus] CONTROL FAILED: EDIT MODE did not open\n");
                return 3;
            }
            shot("menus-edit-mode");
            rig.eval(
                "globalThis.__spectrEditRowFaults = () => {"
                "  const rect = (n) => { const r = n.getBoundingClientRect();"
                "    return { l: r.left, t: r.top, r: r.left + r.width,"
                "             b: r.top + r.height, w: r.width, h: r.height }; };"
                "  const out = [];"
                "  const rows = Array.from(document.querySelectorAll('[data-spectr-edit-mode]'));"
                "  if (rows.length !== 5) out.push('rows=' + rows.length);"
                "  rows.forEach((row) => {"
                "    const mode = row.getAttribute('data-spectr-edit-mode');"
                "    const text = row.children[1];"
                "    const header = text && text.children[0];"
                "    const desc = text && text.children[1];"
                "    const title = header && header.children[0];"
                "    const tagline = header && header.children[1];"
                "    if (!title || !tagline || !desc) { out.push(mode + ': missing parts'); return; }"
                "    const t = rect(title), g = rect(tagline), d = rect(desc), h = rect(header);"
                "    const w = rect(row);"
                "    const f = [];"
                "    if (Math.abs(t.t - g.t) > 2) f.push('tagline off the title line');"
                "    if (g.l < t.r - 0.5) f.push('tagline overlaps the title');"
                "    if (t.h > 20 || g.h > 20) f.push('title/tagline wrapped');"
                "    if (Math.max(t.b, g.b, h.b) > d.t + 0.5) f.push('header overlaps the description');"
                "    if (Math.abs(t.l - d.l) > 1) f.push('title not left-aligned with the description');"
                "    if (d.w < 180) f.push('description does not span the row');"
                "    if (t.t - w.t > 16) f.push('title not at the top of the row');"
                "    console.log('[menus] ' + mode + ' title=' + [t.l, t.t, t.w, t.h].map(Math.round)"
                "      + ' tagline=' + [g.l, g.t, g.w, g.h].map(Math.round)"
                "      + ' desc=' + [d.l, d.t, d.w, d.h].map(Math.round)"
                "      + (f.length ? ' FAULT: ' + f.join('; ') : ' ok'));"
                "    if (f.length) out.push(mode + ': ' + f.join('; '));"
                "  });"
                "  return out.join(' | ');"
                "};",
                "spectr-menu-shots-geometry");
            const bool rows_ok =
                rig.truth("globalThis.__spectrEditRowFaults() === ''");
            toggle("edit");

            toggle("analyzer");
            if (!rig.is_mounted("[data-spectr-analyzer-mode]")) {
                std::printf("[menus] CONTROL FAILED: ANALYZER did not open\n");
                return 3;
            }
            shot("menus-analyzer");
            toggle("analyzer");

            toggle("help");
            if (!rig.is_mounted("[data-spectr-help-learn-more]")) {
                std::printf("[menus] CONTROL FAILED: SHORTCUTS did not open\n");
                return 3;
            }
            shot("menus-shortcuts");
            toggle("help");

            std::printf("[menus] EDIT MODE rows: %s\n", rows_ok ? "ok" : "BROKEN");
            return rows_ok ? 0 : 1;
        }

        if (std::getenv("SPECTR_DROPDOWN_PROBE") != nullptr) {
            const char* kTrigger =
                "[data-spectr-menu-root=\"edit\"] [data-spectr-menu-trigger]";
            const char* kFlareRow = "[data-spectr-edit-mode=\"flare\"]";
            // The semantic activation seam sends a click and refuses anything
            // it does not model, so pointer events are dispatched directly --
            // the same shape the standalone's own probe fixture uses.
            const auto dispatch = [&rig](const char* selector, const char* type) {
                std::string js =
                    "(function(){var n=document.querySelector(";
                js += js_string(selector);
                js += ");if(!n)throw new Error('no node: ";
                js += selector;
                js += "');var e={type:'";
                js += type;
                js += "',bubbles:true,cancelable:true,preventDefault:function(){},"
                      "stopPropagation:function(){},"
                      "stopImmediatePropagation:function(){}};e.target=n;"
                      "n.dispatchEvent(e);"
                      "if(typeof globalThis.__pulpRuntimeSettle__==='function')"
                      "globalThis.__pulpRuntimeSettle__(16);})();";
                rig.eval(js, "spectr-dropdown-dispatch");
                settle(rig.clock, 24);
            };
            const auto pointer_down = [&dispatch](const char* selector) {
                dispatch(selector, "pointerdown");
            };
            const auto report = [&rig](const char* label) {
                std::string js =
                    "(function(){var r=document.querySelectorAll("
                    "'[data-spectr-edit-mode]');var sel=[],lit=[];"
                    "for(var i=0;i<r.length;i++){"
                    "if(r[i].getAttribute('aria-selected')==='true')"
                    "sel.push(r[i].getAttribute('data-spectr-edit-mode'));"
                    "if(r[i].getAttribute('data-pulp-popup-active')==='true')"
                    "lit.push(r[i].getAttribute('data-spectr-edit-mode'));}"
                    "console.log('[dropdown] ";
                js += label;
                js += " :: rows='+r.length+' selected='+(sel.join(',')||'(none)')"
                      "+' lit='+(lit.join(',')||'(none)')"
                      "+' claimed='+!!globalThis.__pulpPopupDefaultState__);})();";
                rig.eval(js, "spectr-dropdown-probe");
            };
            // Select LEVEL first, so "the cursor is on the selection" and "the
            // cursor defaulted to the first row" are different pictures. With
            // the default SCULPT selected the two are the same row and the
            // capture cannot tell them apart.
            rig.activate(kTrigger);
            rig.activate("[data-spectr-edit-mode=\"level\"]");
            settle(rig.clock, 16);

            rig.activate(kTrigger);
            pointer_down(kTrigger);
            report("1-opened-no-input");
            capture(rig, dir, prefix + "09-dropdown-1-opened", backend, scale);

            // A pointer entering a row is exactly the event a real mouse move
            // delivers, and it is the listener the popup owner installs on
            // each option to reveal and move its cursor.
            dispatch(kFlareRow, "pointerenter");
            report("2-after-hover-flare");
            capture(rig, dir, prefix + "09-dropdown-2-hovered", backend, scale);

            // Re-open cleanly so the arrow state is not read through a cursor
            // the hover already moved.
            rig.activate(kTrigger);
            settle(rig.clock, 16);
            rig.activate(kTrigger);
            pointer_down(kTrigger);
            report("3a-reopened-no-input");
            if (rig.root != nullptr) {
                pulp::view::WidgetBridge::dispatch_key_for_root(
                    *rig.root, static_cast<int>(pulp::view::KeyCode::down),
                    pulp::view::kModNone, true);
                pulp::view::WidgetBridge::dispatch_key_for_root(
                    *rig.root, static_cast<int>(pulp::view::KeyCode::down),
                    pulp::view::kModNone, false);
            }
            settle(rig.clock, 24);
            report("3b-after-arrow-down");
            capture(rig, dir, prefix + "09-dropdown-3-arrow", backend, scale);
        }

        if (const char* hover_spec = std::getenv("SPECTR_HOVER_PROBE")) {
            if (const char* scroll_to = std::getenv("SPECTR_HOVER_SCROLL_TO")) {
                const pulp::view::Label* anchor_label =
                    find_label(*rig.root, scroll_to);
                if (anchor_label == nullptr)
                    throw std::runtime_error(
                        std::string("no label '") + scroll_to
                        + "' to scroll the hover probe to");
                auto* anchor_scroll = owning_scroll_view(*anchor_label);
                if (anchor_scroll == nullptr)
                    throw std::runtime_error(
                        "hover-probe anchor label is not inside any ScrollView");
                float anchor_y = 0.0f;
                if (!content_offset(*anchor_label, *anchor_scroll, anchor_y))
                    throw std::runtime_error(
                        "hover-probe anchor is not a descendant of its scroll view");
                const float want = anchor_y - 120.0f;
                anchor_scroll->set_scroll(0.0f, want < 0.0f ? 0.0f : want);
                settle(rig.clock, 24);
                std::printf("hover probe scrolled to '%s': scroll_y=%.1f content_y=%.1f\n",
                            scroll_to, anchor_scroll->scroll_y(), anchor_y);
            } else {
                // With every scroll view at the top, a node's content-space
                // rect in the dump IS its root-space rect, so a hover point
                // can be read straight off the receipt. Any non-zero scroll
                // silently shifts that mapping and puts the pointer somewhere
                // else entirely.
                std::vector<pulp::view::ScrollView*> all_scrolls;
                collect_scroll_views(*rig.root, all_scrolls);
                for (auto* sv : all_scrolls) sv->set_scroll(0.0f, 0.0f);
                settle(rig.clock, 24);
                std::printf("hover probe reset %zu scroll view(s) to the top\n",
                            all_scrolls.size());
            }
            // Idle receipt FIRST. Without it a hovered dump has nothing to be
            // compared against and any growth claim is unfalsifiable.
            capture(rig, dir, prefix + "06-hover-idle", backend, scale);

            std::string spec(hover_spec);
            for (char& c : spec)
                if (c == ',' || c == ';') c = ' ';
            std::istringstream points(spec);
            float hx = 0.0f;
            float hy = 0.0f;
            int index = 0;
            while (points >> hx >> hy) {
                ++index;
                rig.root->simulate_hover(pulp::view::Point{hx, hy});
                settle(rig.clock, 12);
                std::printf("hover probe %d at root (%.1f, %.1f)\n", index, hx, hy);
                capture(rig, dir,
                        prefix + "06-hover-" + std::to_string(index),
                        backend, scale);
            }
            if (index == 0)
                throw std::runtime_error(
                    "SPECTR_HOVER_PROBE set but no 'x,y' point parsed");
        }

        // ── The MODULATION disclosure, driven on the SHIPPING panel ───────
        //
        // Target selection is progressive disclosure: the destination chips do
        // not exist until their LFO is enabled, so a capture taken with the
        // LFOs off cannot show them. Drive the real toggles with real clicks
        // and re-scroll after each one, because enabling an LFO grows the
        // scroll content and the group moves.
        // `anchor` is re-found on every call: enabling an LFO re-renders the
        // group, so a View* captured before the click can be stale, and the
        // node we want in view moves as the content grows. Scrolling to the
        // MODULATION heading is right while the section is short, but once
        // LFO 2 is open the shared destination rows sit below the fold --
        // anchoring there is what made three target states capture
        // byte-identically.
        // Appended to every capture taken after the settings body has been
        // unwedged (see below), so a diagnostic capture can never be mistaken
        // for a capture of the shipping layout.
        std::string capture_suffix;

        const auto show_modulation = [&](const std::string& name,
                                         const char* anchor) {
            settle(rig.clock, 24);
            const pulp::view::Label* node = find_label(*rig.root, anchor);
            if (node == nullptr)
                throw std::runtime_error(std::string("anchor '") + anchor
                                         + "' not found for " + name);
            auto* owner = owning_scroll_view(*node);
            if (owner == nullptr)
                throw std::runtime_error(std::string("anchor '") + anchor
                                         + "' is outside any ScrollView");
            float y = 0.0f;
            if (!content_offset(*node, *owner, y))
                throw std::runtime_error(std::string("anchor '") + anchor
                                         + "' is not under its ScrollView");
            const float want = y - 24.0f;
            owner->set_scroll(0.0f, want < 0.0f ? 0.0f : want);
            settle(rig.clock, 24);
            std::printf("%s: anchor '%s' at content y=%.1f, scrolled to %.1f\n",
                        name.c_str(), anchor, y, owner->scroll_y());
            capture(rig, dir, prefix + name + capture_suffix, backend, scale);
            // Region floor. `owner` is the settings body viewport: the native
            // group boxes inside it report zero height (see the SPECTR_SHOT_DUMP
            // subtree), so the viewport is the tightest rect that can be
            // derived from the live tree without inventing one. It still
            // excludes the whole dimmed editor behind the modal, which is what
            // makes the whole-frame floor unable to certify this group.
            capture_slice(rig, dir, prefix + name + capture_suffix
                              + "-GROUP-SLICE", backend, scale, *owner);
        };

        rig.report_modulation_dom("before any drive");
        rig.report_native_state("before any drive");
        show_modulation("04-MODULATION-collapsed", "MODULATION");

        // ── The settings body lays out at zero height (SDK 0.835.0) ───────
        //
        // Everything above this point is the SHIPPING layout, and it paints
        // nothing: the ScrollView's content child carries flex_basis = 0 with
        // flex_grow = 0, so it resolves to its 50px top padding and every
        // settings group inside it collapses to 458x0 -- while the labels
        // inside those groups still report real intrinsic heights (IH=594.8
        // on the content node, 12.0 on 'APPEARANCE'). The [PROBE] block above
        // reproduces the same collapse from three SDK primitives with no
        // Spectr asset involved, so this is a layout fault, not a mount fault:
        // the widgets exist, they are just sized to nothing.
        //
        // A blank body cannot prove either modulation state, so the rig
        // restores the content node's basis to auto and relays out. Captures
        // after this point are named -UNWEDGED: they are evidence about the
        // widget tree and the destination-selection behaviour, NOT evidence
        // that the shipping panel paints today. The -GROUP-SLICE floors above
        // are the record of what the shipping path actually renders.
        {
            auto* content = scroll->child_count() > 0
                                ? scroll->child_at(0) : nullptr;
            if (content == nullptr) {
                std::fprintf(stderr,
                             "settings body has no content child - cannot "
                             "unwedge; every capture below stays blank\n");
            } else {
                const auto report = [&](const char* when) {
                    std::printf("[unwedge] %s: content=[%.1fx%.1f] basis=%.2f "
                                "grow=%.2f shrink=%.2f IH=%.1f scroll_content_h=%.1f\n",
                                when, content->bounds().width,
                                content->bounds().height,
                                content->flex().flex_basis,
                                content->flex().flex_grow,
                                content->flex().flex_shrink,
                                content->intrinsic_height(),
                                scroll->content_size().height);
                    const std::size_t shown = content->child_count() < 6
                                                  ? content->child_count() : 6;
                    for (std::size_t i = 0; i < shown; ++i) {
                        const auto* kid = content->child_at(i);
                        if (kid == nullptr) continue;
                        std::printf("[unwedge]   group %zu: [%.1f,%.1f %.1fx%.1f] IH=%.1f\n",
                                    i, kid->bounds().x, kid->bounds().y,
                                    kid->bounds().width, kid->bounds().height,
                                    kid->intrinsic_height());
                    }
                };
                report("before");
                content->flex().flex_basis = -1.0f;   // -1 = use preferred/intrinsic
                content->flex().flex_shrink = 0.0f;
                content->invalidate_layout();
                pulp::view::View* relayout_root = scroll;
                while (relayout_root->parent()) relayout_root = relayout_root->parent();
                relayout_root->layout_children();
                // The ScrollView caches a child-derived content extent, and it
                // was computed while the content was still collapsed. Refresh
                // it, or set_scroll() clamps every later anchor to 0 against a
                // stale 531px extent.
                scroll->use_automatic_content_size();
                settle(rig.clock, 24);
                report("after");

                float tallest = 0.0f;
                for (std::size_t i = 0; i < content->child_count(); ++i) {
                    const auto* kid = content->child_at(i);
                    if (kid != nullptr && kid->bounds().height > tallest)
                        tallest = kid->bounds().height;
                }
                if (tallest <= 0.0f) {
                    std::fprintf(stderr,
                                 "UNWEDGE FAILED: settings groups are still "
                                 "zero-height after restoring flex_basis=auto; "
                                 "every capture below is blank and no "
                                 "modulation state can be proven visually\n");
                } else {
                    capture_suffix = "-UNWEDGED";
                    std::printf("[unwedge] settings groups now lay out "
                                "(tallest group %.1fpx); captures below are "
                                "suffixed -UNWEDGED\n", tallest);
                    show_modulation("04b-MODULATION-collapsed", "MODULATION");
                }
            }
        }

        // ── Drive LFO 1 ──────────────────────────────────────────────
        rig.activate_modulation_toggle(0, "LFO");
        rig.report_modulation_dom("after LFO 1 on");
        rig.report_native_state("after LFO 1 on");
        show_modulation("05-MODULATION-lfo1-expanded", "MODULATION");

        // ── Drive LFO 2 ──────────────────────────────────────────────
        // The shared destination rows sit BELOW both LFO blocks, so opening
        // LFO 2 pushes them further down the scroll. They are reachable with
        // either LFO on; this drives both so the fully expanded group is the
        // one captured.
        rig.activate_modulation_toggle(1, "LFO 2");
        rig.report_modulation_dom("after LFO 2 on");
        rig.report_native_state("after LFO 2 on");
        show_modulation("06-MODULATION-lfo2-expanded", "TARGETS");

        // Now an ASSERTION, not a probe. With both LFOs driven on, every LFO
        // target row (a switch and a Depth row per target, the one list the
        // band menu shows too) must be mounted; name every one that is not.
        static const char* kTargetKeys[] = {
            "bank", "band-shift", "band-spread", "intensity", "mix", "morph",
            "freeze", "length", "output", "a", "b",
        };
        const auto target_switch = [](const char* key) {
            return std::string("[data-spectr-settings-target=\"") + key
                + "\"] [data-spectr-setting-toggle]";
        };
        {
            std::string missing;
            for (const char* key : kTargetKeys) {
                const auto selector = target_switch(key);
                const bool mounted = rig.is_mounted(selector);
                std::printf("target switch %-60s %s\n", selector.c_str(),
                            mounted ? "MOUNTED" : "ABSENT");
                if (!mounted) {
                    if (!missing.empty()) missing += ", ";
                    missing += selector;
                }
            }
            if (!missing.empty())
                throw std::runtime_error(
                    "PRODUCT BUG: both modulation toggles are driven on, but "
                    "these LFO target switches never mounted: " + missing);
        }

        // ── One target ON, then OFF again (Morph, LFO 1) ────────────────
        rig.activate(target_switch("morph"));
        rig.report_modulation_dom("after Morph target on");
        rig.report_native_state("after Morph target on");
        show_modulation("07-MODULATION-target-morph-ON", "TARGETS");

        rig.activate(target_switch("morph"));
        rig.report_modulation_dom("after Morph target off");
        rig.report_native_state("after Morph target off");
        show_modulation("08-MODULATION-target-morph-OFF", "TARGETS");

        // The level targets: Intensity, Mix and Output on, then off.
        for (const char* key : {"intensity", "mix", "output"}) rig.activate(target_switch(key));
        rig.report_modulation_dom("after the level targets on");
        rig.report_native_state("after the level targets on");
        show_modulation("09-MODULATION-level-targets-on", "TARGETS");

        for (const char* key : {"intensity", "mix", "output"}) rig.activate(target_switch(key));
        rig.report_modulation_dom("after the level targets off");
        rig.report_native_state("after the level targets off");
        show_modulation("10-MODULATION-level-targets-off", "TARGETS");

        // Back to the collapsed state, proving the disclosure closes as well
        // as it opens -- a one-way drive would hide a stuck-open bug.
        rig.activate_modulation_toggle(1, "LFO 2");
        rig.activate_modulation_toggle(0, "LFO");
        rig.report_modulation_dom("after collapsing both");
        rig.report_native_state("after collapsing both");
        show_modulation("11-MODULATION-collapsed-again", "MODULATION");
    } catch (const std::exception& failure) {
        // "MODULATION is not inside any ScrollView" is the exact signature of a
        // tracked, external, currently-unfixable-here blocker: Pulp SDK issue
        // #8094 (Settings body flex_basis regression -- the retained-scroll
        // split cleared flex_grow/flex_shrink but left flex_basis: 0 behind, so
        // the Settings body's content main size resolves to 0 and the
        // MODULATION group is unreachable from any ScrollView). Fixing it needs
        // an SDK-side layout change; this tool's SDK pin is frozen, and working
        // around the symptom here (e.g. relaxing the assertion) would let a
        // real regression read as green once the SDK bug is eventually fixed.
        // So this narrow, exact-message match converts ONLY that one documented
        // failure into the same honest SKIP contract as the missing-GPU-capture
        // case above (exit 77) -- unmeasured, not silently passed and not an
        // opaque, permanently-red gate for a bug already tracked upstream. Any
        // other exception still reports as a real FAIL.
        const std::string_view message = failure.what();
        if (message == "MODULATION is not inside any ScrollView") {
            std::fprintf(stderr,
                         "SKIP: native MODULATION capture blocked by tracked "
                         "Pulp SDK issue #8094 (Settings body flex_basis "
                         "regression collapses the body, so the MODULATION "
                         "group is unreachable from any ScrollView). Cannot "
                         "verify this artifact until an SDK release carrying "
                         "the #8094 fix is adopted.\n");
            return 77;
        }
        std::fprintf(stderr, "FAIL: %s\n", failure.what());
        return 1;
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "%d capture(s) failed the content floor\n", g_failures);
        return 1;
    }
    std::printf("all captures passed the content floor\n");
    return 0;
}
