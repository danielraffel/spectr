// Live layout of the editor header, read through the script bridge.
//
// The CPU/GPU chip is pinned to the header's right edge, and the readouts to
// its left are laid out from the captured design. This checks the live boxes:
// whatever the chip says, it must clear every painted sibling by its margin,
// and the invisible placeholder nodes the capture left behind must take no
// room.
#include "vellum_editor_harness.hpp"

#include <pulp/format/headless.hpp>
#include <choc/text/choc_JSON.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

struct Box {
    std::string what;
    double x = 0, y = 0, w = 0, h = 0;
    double right() const { return x + w; }
    double bottom() const { return y + h; }
};

struct HeaderEditor {
    pulp::format::HeadlessHost audio{spectr::create_spectr};
    std::optional<pulp::format::StateStoreParamPort> port;
    std::optional<spectr_test::VellumContext> context;
    vellum::view::FrameClock clock;
    std::unique_ptr<pulp::format::Editor> editor;
    spectr::Spectr* processor = nullptr;
    spectr::vellum_editor::RootView* root = nullptr;

    HeaderEditor() {
        audio.prepare(48000.0, 512);
        processor = audio.processor_as<spectr::Spectr>();
        REQUIRE(processor != nullptr);
        port.emplace(audio.state());
        context.emplace(*port);
        auto* factory = pulp::vellum::generated::SpectrVellumEditor();
        editor = factory->create(*processor, *context, pulp::format::EditorRole::editor);
        REQUIRE(editor != nullptr);
        root = dynamic_cast<spectr::vellum_editor::RootView*>(processor->native_editor_root());
        REQUIRE(root != nullptr);
        root->set_frame_clock(&clock);
        root->editor_opened();
        settle();
    }

    void settle() {
        for (int frame = 0; frame < 20; ++frame) {
            editor->idle();
            clock.tick(1.0f / 60.0f);
        }
    }

    vellum::view::WidgetBridge& bridge() {
        REQUIRE(processor->native_scripted_ui() != nullptr);
        auto* b = processor->native_scripted_ui()->bridge();
        REQUIRE(b != nullptr);
        return *b;
    }

    // Drives the header chip the way the processor does: the latency state the
    // chip reads, then the listeners that wake it.
    void show_chip(const std::string& mode, const std::string& tracking_json) {
        const std::string js = "(() => { const s = globalThis.__spectrLatency || (globalThis.__spectrLatency = {});"
            "s.state = Object.assign({}, s.state || {}, {mode: '" + mode + "', gpu_available: true,"
            "gpu_processing: false, tracking_gpu: " + tracking_json + "});"
            "(s.listeners || []).forEach(f => f()); return 'ok'; })()";
        REQUIRE(spectr_test::evaluate(bridge(), js) == "ok");
        settle();
    }

    // Painted boxes in the header, in design coordinates: every leaf element
    // (an SVG counts as one) that is not an aria-hidden placeholder. The chip is
    // returned separately, with the placeholders' boxes.
    struct Header {
        Box chip;
        std::vector<Box> painted;
        std::vector<Box> placeholders;
        std::string chip_text;
    };

    Header header() {
        const std::string js = R"JS((() => {
          const chip = document.querySelector('[data-spectr-gpu-mode-indicator]');
          const hdr = chip.parentElement;
          const rows = [];
          const rect = e => { const r = e.getBoundingClientRect(); return [r.x, r.y, r.width, r.height]; };
          const walk = e => {
            if (e === chip) return;
            // A boolean aria-hidden reaches the DOM as an empty attribute value.
            const ah = e.getAttribute('aria-hidden');
            const hidden = ah !== null && ah !== undefined && ah !== 'false';
            if (e.tagName === 'SVG' || !e.children || e.children.length === 0) {
              rows.push({k: hidden ? 'h' : 'p', t: e.tagName + ':' + (e.textContent || '').slice(0, 14), r: rect(e)});
              return;
            }
            Array.from(e.children).forEach(walk);
          };
          Array.from(hdr.children).forEach(walk);
          return JSON.stringify({chip: rect(chip), chipText: chip.getAttribute('aria-label') || '', rows});
        })())JS";
        const auto parsed = choc::json::parse(spectr_test::evaluate(bridge(), js));
        auto num = [](const choc::value::ValueView& v) {
            return v.isInt() ? double(v.getInt64()) : v.getFloat64();
        };
        auto box = [&](const choc::value::ValueView& r, std::string what) {
            return Box{std::move(what), num(r[0]), num(r[1]), num(r[2]), num(r[3])};
        };
        Header out;
        out.chip = box(parsed["chip"], "chip");
        out.chip_text = std::string(parsed["chipText"].getString());
        for (const auto& row : parsed["rows"]) {
            auto b = box(row["r"], std::string(row["t"].getString()));
            (std::string(row["k"].getString()) == "h" ? out.placeholders : out.painted).push_back(b);
        }
        return out;
    }
};

// A painted box counts only if it has an area; empty flex spacers do not.
bool has_area(const Box& b) { return b.w > 0.5 && b.h > 0.5; }

constexpr double kChipMargin = 8.0;

void check_header(HeaderEditor& h, const char* label) {
    INFO(label);
    const auto header = h.header();
    INFO("chip x=" << header.chip.x << " w=" << header.chip.w);
    REQUIRE(header.chip.w > 0);
    double nearest = 0;
    std::string nearest_what;
    for (const auto& b : header.painted) {
        if (!has_area(b)) continue;
        INFO("sibling " << b.what << " [" << b.x << "," << b.y << " " << b.w << "x" << b.h << "]");
        // Same row as the chip: boxes that share any vertical extent with it.
        if (b.bottom() <= header.chip.y || b.y >= header.chip.bottom()) continue;
        // Nothing painted sits under or to the right of the chip's left edge.
        CHECK(b.x < header.chip.x);
        if (b.right() > nearest) { nearest = b.right(); nearest_what = b.what; }
    }
    INFO("nearest sibling " << nearest_what << " right=" << nearest);
    CHECK(header.chip.x >= nearest + kChipMargin);
    // The zoom readout reserves the width of its longest value, so a zoom of
    // 100.00x is not clipped by the chip. The glyph advance is read from the
    // readout's own separator dot, which is one glyph of the same font.
    const Box* zoom = nullptr;
    const Box* dot = nullptr;
    for (const auto& b : header.painted) {
        if (b.what.rfind("SPAN:1.00", 0) == 0) zoom = &b;
    }
    REQUIRE(zoom != nullptr);
    for (const auto& b : header.painted) {
        if (b.what == "SPAN:\xC2\xB7" && b.x < zoom->x && (!dot || b.x > dot->x)) dot = &b;
    }
    REQUIRE(dot != nullptr);
    INFO("glyph advance " << dot->w << ", zoom box " << zoom->w);
    constexpr int kLongestZoomGlyphs = 12;  // "100.00\xC3\x97 ZOOM"
    CHECK(zoom->w >= kLongestZoomGlyphs * dot->w - 0.01);
    CHECK(header.chip.x >= zoom->right() + kChipMargin);
    // The captured placeholders paint nothing. They must not reserve room under
    // the chip: each lies inside the zoom readout's reserved box. They must
    // also keep a real box. The collapsed-box acceptance sweep reports any
    // labelled node of zero width, so a zero-width placeholder fails that gate
    // even though nothing is drawn.
    for (const auto& b : header.placeholders) {
        INFO("placeholder " << b.what << " [" << b.x << "," << b.y << " " << b.w << "x" << b.h << "]");
        CHECK(b.w > 0.5);
        CHECK(b.h > 0.5);
        CHECK(b.x >= zoom->x - 0.01);
        CHECK(b.right() <= zoom->right() + 0.01);
    }
}

} // namespace

TEST_CASE("Header chip clears the readouts in every chip mode", "[vellum][editor][header]") {
    HeaderEditor h;
    SECTION("tracking, CPU") {
        h.show_chip("zero_latency", "{processing:false}");
        check_header(h, "tracking CPU");
    }
    SECTION("tracking, GPU used (the widest label)") {
        h.show_chip("zero_latency", "{processing:true, provider_state:'shared_ready', actual:{gpu_selected:'5', cpu_fallback:'0'}}");
        check_header(h, "tracking GPU used");
    }
    SECTION("tracking, Ready") {
        h.show_chip("zero_latency", "{processing:true, eligibility:'ready', provider_state:'shared_ready', actual:{gpu_selected:'0', cpu_fallback:'0'}}");
        check_header(h, "tracking Ready");
    }
    SECTION("tracking, GPU set") {
        h.show_chip("zero_latency", "{processing:true}");
        check_header(h, "tracking GPU set");
    }
    SECTION("tracking, no status") {
        h.show_chip("zero_latency", "null");
        check_header(h, "tracking no status");
    }
    SECTION("mixing, CPU") {
        h.show_chip("linear_phase", "{processing:false}");
        check_header(h, "mixing CPU");
    }
}

TEST_CASE("Tracing badge clears the header controls", "[vellum][editor][header]") {
    HeaderEditor h;
    h.show_chip("zero_latency", "{processing:true, provider_state:'shared_ready', actual:{gpu_selected:'5', cpu_fallback:'0'}}");
    REQUIRE(spectr_test::evaluate(h.bridge(),
        "(() => { globalThis.__spectrShowTracingBadge(); return 'ok'; })()") == "ok");
    h.settle();
    const auto boxes = spectr_test::evaluate(h.bridge(), R"JS((() => {
        const badge = document.querySelector('[data-spectr-tracing-badge]');
        const chip = document.querySelector('[data-spectr-gpu-mode-indicator]');
        const b = badge.getBoundingClientRect();
        const c = chip.getBoundingClientRect();
        return JSON.stringify({badge_top:b.y, badge_height:b.height, chip_bottom:c.y+c.height});
    })())JS");
    const auto bounds = choc::json::parse(boxes);
    CHECK(bounds["badge_height"].getWithDefault(0.0) > 0);
    CHECK(bounds["badge_top"].getWithDefault(0.0) > bounds["chip_bottom"].getWithDefault(0.0));
}

// Writes the editor's back buffer for each chip mode when
// SPECTR_HEADER_CAPTURE_DIR is set, so the header can be looked at. Nothing is
// asserted from the pixels.
TEST_CASE("Header captures", "[vellum][editor][header][capture]") {
    const char* dir = std::getenv("SPECTR_HEADER_CAPTURE_DIR");
    if (!dir) SKIP("set SPECTR_HEADER_CAPTURE_DIR to write the captures");
    HeaderEditor h;
    auto* gpu = h.root->plugin_view_host();
    if (!gpu || !gpu->is_gpu_backed()) SKIP("needs a GPU");
    REQUIRE(h.root->editor_content_ready());
    gpu->resume_presentation();
    const auto grab = [&](const char* name) {
        REQUIRE(gpu->present_first_frame());
        const auto png = gpu->capture_back_buffer_png();
        REQUIRE_FALSE(png.empty());
        const std::string path = std::string(dir) + "/header-" + name + ".png";
        if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fwrite(png.data(), 1, png.size(), f);
            std::fclose(f);
        }
    };
    h.show_chip("zero_latency", "{processing:false}");
    grab("tracking-cpu");
    h.show_chip("zero_latency", "{processing:true, provider_state:'shared_ready', actual:{gpu_selected:'5', cpu_fallback:'0'}}");
    grab("tracking-gpu-used");
    h.show_chip("linear_phase", "{processing:false}");
    grab("mixing-cpu");
}

TEST_CASE("Header dump", "[vellum][editor][header][dump]") {
    HeaderEditor h;
    const auto header = h.header();
    std::printf("HEADER chip=[%.1f,%.1f %.1fx%.1f]\n", header.chip.x, header.chip.y, header.chip.w, header.chip.h);
    for (const auto& b : header.painted)
        std::printf("  painted %-22s [%7.1f,%5.1f %6.1fx%5.1f] right=%7.1f\n", b.what.c_str(), b.x, b.y, b.w, b.h, b.right());
    for (const auto& b : header.placeholders)
        std::printf("  hidden  %-22s [%7.1f,%5.1f %6.1fx%5.1f] right=%7.1f\n", b.what.c_str(), b.x, b.y, b.w, b.h, b.right());
    SUCCEED();
}
