// Render the materialized Spectr editor through the package's GPU host.
#include "vellum_editor_harness.hpp"

#include <pulp/format/headless.hpp>
#include <choc/text/choc_JSON.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <numbers>
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#endif

#ifdef __APPLE__
namespace {

bool metal_available() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        const bool available = device != nil;
        [device release];
        return available;
    }
}

struct Pixels {
    size_t width = 0, height = 0;
    std::vector<uint8_t> rgba;
};

#ifdef __APPLE__
Pixels decode_png(const std::vector<uint8_t>& png) {
    Pixels out;
    CFDataRef data = CFDataCreate(nullptr, png.data(), static_cast<CFIndex>(png.size()));
    CGImageSourceRef source = CGImageSourceCreateWithData(data, nullptr);
    CGImageRef image = source ? CGImageSourceCreateImageAtIndex(source, 0, nullptr) : nullptr;
    if (image) {
        out.width = CGImageGetWidth(image);
        out.height = CGImageGetHeight(image);
        out.rgba.assign(out.width * out.height * 4, 0);
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(
            out.rgba.data(), out.width, out.height, 8, out.width * 4, space,
            CGBitmapInfo(kCGImageAlphaPremultipliedLast) | kCGBitmapByteOrder32Big);
        CGContextDrawImage(ctx, CGRectMake(0, 0, static_cast<CGFloat>(out.width),
                                           static_cast<CGFloat>(out.height)), image);
        CGContextRelease(ctx);
        CGColorSpaceRelease(space);
        CGImageRelease(image);
    }
    if (source) CFRelease(source);
    CFRelease(data);
    return out;
}
#endif


struct GpuEditor {
    pulp::format::HeadlessHost audio{spectr::create_spectr};
    std::optional<pulp::format::StateStoreParamPort> port;
    std::optional<spectr_test::VellumContext> context;
    vellum::view::FrameClock clock;
    std::unique_ptr<pulp::format::Editor> editor;
    spectr::Spectr* processor = nullptr;
    spectr::vellum_editor::RootView* root = nullptr;
    vellum::view::PluginViewHost* gpu = nullptr;

    GpuEditor() {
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
        gpu = root->plugin_view_host();
        if (!gpu || !gpu->is_gpu_backed())
            SKIP("needs a GPU run by the lead");
        root->set_frame_clock(&clock);
        root->editor_opened();
        settle();
        // This fixture mounts the document directly without a native parent,
        // so Editor::attach does not run the production readiness gate.
        REQUIRE(root->editor_content_ready());
        gpu->resume_presentation();
    }

    vellum::view::WidgetBridge& bridge() {
        REQUIRE(processor->native_scripted_ui() != nullptr);
        auto* bridge = processor->native_scripted_ui()->bridge();
        REQUIRE(bridge != nullptr);
        return *bridge;
    }

    void settle() {
        for (int frame = 0; frame < 20; ++frame) {
            editor->idle();
            clock.tick(1.0f / 60.0f);
        }
    }

    Pixels capture() {
        REQUIRE(gpu->present_first_frame());
        const auto png = gpu->capture_back_buffer_png();
        REQUIRE_FALSE(png.empty());
        // SPECTR_VELLUM_CAPTURE_DIR keeps each capture for review by eye. The
        // checks below never read it back.
        if (const char* dir = std::getenv("SPECTR_VELLUM_CAPTURE_DIR")) {
            static int serial = 0;
            const std::string path = std::string(dir) + "/spectr-vellum-editor-" +
                                     std::to_string(serial++) + ".png";
            if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
                std::fwrite(png.data(), 1, png.size(), f);
                std::fclose(f);
            }
        }
        auto pixels = decode_png(png);
        REQUIRE_FALSE(pixels.rgba.empty());
        return pixels;
    }

    // The document's client rect uses design coordinates. Convert to the
    // captured back buffer so the checks work at either backing scale.
    vellum::view::Rect pixels_for(const char* selector, const Pixels& image) {
        const auto result = spectr_test::evaluate(bridge(),
            std::string("(() => {const r = document.querySelector('") + selector
            + "').getBoundingClientRect(); return JSON.stringify([r.x, r.y, r.width, r.height]);})()");
        const auto rect = choc::json::parse(result);
        const float sx = float(image.width) / spectr::kEditorDesignWidth;
        const float sy = float(image.height) / spectr::kEditorDesignHeight;
        auto num = [](const choc::value::ValueView& v) {
            return v.isInt() ? float(v.getInt64()) : float(v.getFloat64());
        };
        return {num(rect[0]) * sx, num(rect[1]) * sy,
                num(rect[2]) * sx, num(rect[3]) * sy};
    }
};

bool changed_in(const Pixels& before, const Pixels& after, const vellum::view::Rect& r) {
    REQUIRE(before.width == after.width);
    REQUIRE(before.height == after.height);
    const auto x0 = std::max(0, int(std::floor(r.x)));
    const auto y0 = std::max(0, int(std::floor(r.y)));
    const auto x1 = std::min(int(before.width), int(std::ceil(r.right())));
    const auto y1 = std::min(int(before.height), int(std::ceil(r.bottom())));
    REQUIRE(x1 > x0);
    REQUIRE(y1 > y0);
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            const auto i = (y * before.width + x) * 4;
            if (std::abs(int(before.rgba[i]) - after.rgba[i])
              + std::abs(int(before.rgba[i + 1]) - after.rgba[i + 1])
              + std::abs(int(before.rgba[i + 2]) - after.rgba[i + 2]) > 12)
                return true;
        }
    return false;
}

} // namespace
#endif

TEST_CASE("Vellum editor repaints a host Mix change on the GPU host", "[vellum][editor][gpu]") {
#ifndef __APPLE__
    SKIP("needs a GPU run by the lead");
#else
    if (!metal_available()) SKIP("needs a GPU run by the lead");
    GpuEditor h;
    const auto before = h.capture();
    const auto bounds = h.pixels_for("[data-spectr-mix]", before);
    auto& store = h.audio.state();
    store.set_value(spectr::kMix, store.get_value(spectr::kMix));
    h.settle();
    CHECK_FALSE(changed_in(before, h.capture(), bounds));

    store.set_value(spectr::kMix, 37.0f);
    h.settle();
    CHECK(spectr_test::evaluate(h.bridge(),
        "document.querySelector('[data-spectr-mix]').getAttribute('aria-valuenow')") == "37");
    CHECK(changed_in(before, h.capture(), bounds));
#endif
}

TEST_CASE("Vellum editor paints the output meter and analyzer after processing audio",
          "[vellum][editor][gpu][audio]") {
#ifndef __APPLE__
    SKIP("needs a GPU run by the lead");
#else
    if (!metal_available()) SKIP("needs a GPU run by the lead");
    GpuEditor h;
    const auto silence = h.capture();
    const auto meter = h.pixels_for("[data-spectr-output-peak]", silence);
    const auto analyzer = h.pixels_for("canvas", silence);
    pulp::audio::Buffer<float> input(2, 512), output(2, 512);
    const float* channels[] = {input.channel(0).data(), input.channel(1).data()};
    pulp::audio::BufferView<const float> input_view(channels, 2, 512);
    for (int block = 0; block < 20; ++block) {
        for (std::size_t i = 0; i < 512; ++i) {
            const float sample = 0.5f * std::sin(
                2.0 * std::numbers::pi * 997.0 * (block * 512 + i) / 48000.0);
            input.channel(0)[i] = sample;
            input.channel(1)[i] = sample;
        }
        auto output_view = output.view();
        h.audio.process(output_view, input_view);
    }
    h.settle();
    const auto signal = h.capture();
    CHECK(changed_in(silence, signal, meter));
    CHECK(changed_in(silence, signal, analyzer));
#endif
}

TEST_CASE("Vellum editor keeps authored layout while the surface resizes",
          "[vellum][editor][gpu][layout]") {
#ifndef __APPLE__
    SKIP("needs a GPU run by the lead");
#else
    if (!metal_available()) SKIP("needs a GPU run by the lead");
    GpuEditor h;
    const auto before = h.capture();
    const auto first = h.pixels_for("[data-spectr-mix]", before);
    REQUIRE(h.editor->set_size({1320, 860, 1.0}));
    h.settle();
    const auto after = h.capture();
    const auto second = h.pixels_for("[data-spectr-mix]", after);
    CHECK(h.root->bounds().width == 1320.0f);
    CHECK(h.root->bounds().height == 860.0f);
    CHECK(after.width > before.width);
    CHECK(after.height > before.height);
    CHECK(second.width > first.width);
    CHECK(second.height > first.height);
#endif
}

// A host may open the editor before it activates the plug-in. The mount's
// editor_ready then asks for the spectral resolution while there is no sample
// rate. That must resolve, not reject ("spectral resolution unavailable"), and
// the resolution must reach the editor once the processor is prepared, once
// per change, including a sample-rate change under the open editor.
TEST_CASE("Vellum editor opened before prepare gets its spectral resolution once prepared",
          "[vellum][editor][gpu][resolution]") {
#ifndef __APPLE__
    SKIP("needs a GPU run by the lead");
#else
    if (!metal_available()) SKIP("needs a GPU run by the lead");
    pulp::state::StateStore store;
    spectr::Spectr processor;
    processor.set_state_store(&store);
    processor.define_parameters(store);
    pulp::format::StateStoreParamPort port(store);
    spectr_test::VellumContext context(port);
    vellum::view::FrameClock clock;
    auto* factory = pulp::vellum::generated::SpectrVellumEditor();
    auto editor = factory->create(processor, context, pulp::format::EditorRole::editor);
    REQUIRE(editor != nullptr);
    auto* root = dynamic_cast<spectr::vellum_editor::RootView*>(processor.native_editor_root());
    REQUIRE(root != nullptr);
    root->set_frame_clock(&clock);
    root->editor_opened();
    const auto settle = [&](int frames) {
        for (int frame = 0; frame < frames; ++frame) {
            editor->idle();
            clock.tick(1.0f / 60.0f);
        }
    };
    settle(20);
    REQUIRE(processor.native_scripted_ui() != nullptr);
    REQUIRE(processor.native_scripted_ui()->bridge() != nullptr);
    auto& bridge = *processor.native_scripted_ui()->bridge();

    bridge.load_script(R"js((() => {
      globalThis.__spectrResolutionPublications = 0;
      globalThis.__spectrResolutionRate = 0;
      // Observe what the adapter delivers to subscribers, not the native
      // publish global: the adapter's pending guards sit in front of its
      // local emit.
      window.pulp.on('spectral_resolution', message => {
        globalThis.__spectrResolutionPublications += 1;
        globalThis.__spectrResolutionRate =
          message && message.payload && message.payload.sample_rate;
      });
      globalThis.__spectrReadyOutcome = 'waiting';
      globalThis.__spectrRequestOutcome = 'waiting';
      window.pulp.postMessage('editor_ready').then(
        () => { globalThis.__spectrReadyOutcome = 'ok'; },
        error => { globalThis.__spectrReadyOutcome = 'rejected: ' + error.message; });
      window.pulp.postMessage('spectral_resolution_request').then(
        () => { globalThis.__spectrRequestOutcome = 'ok'; },
        error => { globalThis.__spectrRequestOutcome = 'rejected: ' + error.message; });
    })();)js", "spectr-resolution-before-prepare");
    settle(20);
    CHECK(spectr_test::evaluate(bridge, "globalThis.__spectrReadyOutcome") == "ok");
    CHECK(spectr_test::evaluate(bridge, "globalThis.__spectrRequestOutcome") == "ok");
    CHECK(spectr_test::evaluate(bridge, "globalThis.__spectrResolutionPublications") == "0");

    const auto prepare = [&](double rate) {
        pulp::format::PrepareContext prepare_context;
        prepare_context.sample_rate = rate;
        prepare_context.max_buffer_size = 512;
        prepare_context.input_channels = 2;
        prepare_context.output_channels = 2;
        processor.prepare(prepare_context);
    };
    prepare(48000.0);
    settle(20);
    CHECK(spectr_test::evaluate(bridge, "globalThis.__spectrResolutionPublications") == "1");
    CHECK(spectr_test::evaluate(bridge, "globalThis.__spectrResolutionRate") == "48000");
    settle(30);
    CHECK(spectr_test::evaluate(bridge, "globalThis.__spectrResolutionPublications") == "1");

    // Once prepared, startup and explicit reads must not emit a second
    // report or replay the old sample rate after the next native tick.
    bridge.load_script(R"js((() => {
      globalThis.__spectrPreparedRead = null;
      window.pulp.postMessage('editor_ready');
      window.pulp.postMessage('spectral_resolution_request').then(result => {
        globalThis.__spectrPreparedRead = result.payload.sample_rate;
      });
    })();)js", "spectr-resolution-prepared-reads");
    settle(20);
    CHECK(spectr_test::evaluate(bridge, "globalThis.__spectrPreparedRead") == "48000");
    CHECK(spectr_test::evaluate(bridge, "globalThis.__spectrResolutionPublications") == "1");

    prepare(96000.0);
    settle(20);
    CHECK(spectr_test::evaluate(bridge, "globalThis.__spectrResolutionPublications") == "2");
    CHECK(spectr_test::evaluate(bridge, "globalThis.__spectrResolutionRate") == "96000");

    bridge.load_script(R"js((() => {
      globalThis.__spectrLateResolutionRate = 0;
      window.pulp.on('spectral_resolution', message => {
        globalThis.__spectrLateResolutionRate = message.payload.sample_rate;
      });
    })();)js", "spectr-resolution-late-subscriber");
    settle(3);
    CHECK(spectr_test::evaluate(bridge, "globalThis.__spectrLateResolutionRate") == "96000");
    CHECK(spectr_test::evaluate(bridge, "globalThis.__spectrResolutionPublications") == "2");

    bridge.load_script(R"js((() => {
      window.pulp.postMessage('editor_ready');
      globalThis.__spectrPublishNativeMessage('spectral_resolution', {
        sample_rate: 88200, fft_size: 8192, represented_bands: 32,
        active_bands: 32, fully_represented: true, min_hz: 20, max_hz: 20000
      });
    })();)js", "spectr-resolution-stale-read");
    settle(20);
    CHECK(spectr_test::evaluate(bridge, "globalThis.__spectrResolutionPublications") == "3");
    CHECK(spectr_test::evaluate(bridge, "globalThis.__spectrResolutionRate") == "88200");

    processor.release();
    pulp::signal::SpectralBandResolution resolution;
    CHECK_FALSE(processor.spectral_resolution(resolution));
#endif
}
