#include "spectr/spectr.hpp"
#include "spectr/test_seams.hpp"
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
#include "spectr_js_bytecode_data.hpp"
#include <vellum/view/js_engine.hpp>
#endif
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
#include <vellum/view/plugin_view_host.hpp>
#include <vellum/view/screenshot.hpp>
#include <vellum/view/script_event_dispatch.hpp>
#include <vellum/view/tracing_badge.hpp>
#include <vellum/view/buttons.hpp>
#include <vellum/view/canvas_widget.hpp>
#include <vellum/view/hover_cursor.hpp>
#include <vellum/view/input_events.hpp>
#include <vellum/view/layout_snapshot.hpp>
#include <vellum/view/overlay_dismissal.hpp>
#include <vellum/view/plugin_key_routing.hpp>
#include <vellum/view/pointer_dispatch.hpp>
#include <vellum/view/ui_components.hpp>
#include <vellum/view/view.hpp>
// The installed mirror also reads Pulp's feature macro, but ships audio
// widgets via the Pulp Vellum adapter, outside the mirror widgets header.
#pragma push_macro("PULP_VIEW_HAS_AUDIO_WIDGETS")
#undef PULP_VIEW_HAS_AUDIO_WIDGETS
#include <vellum/view/widgets.hpp>
#pragma pop_macro("PULP_VIEW_HAS_AUDIO_WIDGETS")
#include <vellum/view/window_host.hpp>
#else
#include <pulp/view/plugin_view_host.hpp>
#include <pulp/view/screenshot.hpp>
#include <pulp/view/script_event_dispatch.hpp>
#include <pulp/view/tracing_badge.hpp>
#include <pulp/view/buttons.hpp>
#include <pulp/view/canvas_widget.hpp>
#include <pulp/view/hover_cursor.hpp>
#include <pulp/view/input_events.hpp>
#include <pulp/view/layout_snapshot.hpp>
#include <pulp/view/overlay_dismissal.hpp>
#include <pulp/view/plugin_key_routing.hpp>
#include <pulp/view/pointer_dispatch.hpp>
#include <pulp/view/ui_components.hpp>
#include <pulp/view/view.hpp>
#include <pulp/view/widgets.hpp>
#include <pulp/view/window_host.hpp>
#endif

#include "spectr/editor_bridge.hpp"
#include "spectr/embedded_package_identity.hpp"
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
#include "spectr/vellum_editor.hpp"
#include <pulp/vellum/editor_env.hpp>
#endif

#include <pulp/runtime/log.hpp>
#include <pulp/runtime/trace.hpp>
#include <pulp/signal/spectral_band_mask.hpp>
#include <pulp/format/plugin_descriptor.hpp>
#include <atomic>
#include <cstdio>
#include <thread>

#include <choc/text/choc_JSON.h>

#include "spectr_native_assets_data.hpp"
#include "spectr_native_embedded_files.hpp"

namespace spectr_cache {

template <typename View>
void retain_static_pixels(View& view) {
    if constexpr (requires(View& candidate) {
                      candidate.set_raster_cached(true);
                  }) {
        view.set_raster_cached(true);
    } else if constexpr (requires(View& candidate) {
                             candidate.set_subtree_cached(true);
                         }) {
        view.set_subtree_cached(true);
    }
}

} // namespace spectr_cache

// ── Band context menu, addressed from the SHIPPING standalone ───────────
//
// A row is found by the text painted on it and pressed at the pixels that
// text occupies, because that is the only thing a human can do. Every other
// way this menu has ever been driven -- SPECTR_CLICK, and every ctest over
// it -- resolves a row by CSS selector and never consults `hit_test`, so it
// drives rows a pointer cannot reach and reports them working.
namespace spectr_menu_probe {

spectr::editor_view::View* nearest_clickable(spectr::editor_view::View* view) {
    for (auto* node = view; node != nullptr; node = node->parent())
        if (node->on_click) return node;
    return nullptr;
}

void root_origin_of(const spectr::editor_view::View& view, float& x, float& y) {
    x = 0.0f;
    y = 0.0f;
    for (const auto* node = &view; node != nullptr; node = node->parent()) {
        x += node->bounds().x;
        y += node->bounds().y;
    }
}

const spectr::editor_view::Label* find_label_if(
        const spectr::editor_view::View& view,
        bool (*match)(const std::string&, const std::string&),
        const std::string& needle, bool include_hidden = false) {
    if (!include_hidden && !view.visible()) return nullptr;
    if (const auto* label = dynamic_cast<const spectr::editor_view::Label*>(&view);
        label != nullptr && match(label->text(), needle))
        return label;
    for (std::size_t i = 0; i < view.child_count(); ++i)
        if (const auto* hit = find_label_if(*view.child_at(i), match, needle, include_hidden))
            return hit;
    return nullptr;
}

bool ends_with(const std::string& text, const std::string& suffix) {
    return text.size() >= suffix.size()
        && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// The group header the menu always draws, "BAND <n>", used to scope every
// row lookup to the menu rather than to an editor that also paints the words
// "Solo" and "Level" elsewhere.
bool is_band_header(const std::string& text, const std::string&) {
    if (text.rfind("BAND ", 0) != 0 || text.size() < 6) return false;
    for (std::size_t i = 5; i < text.size(); ++i)
        if (text[i] < '0' || text[i] > '9') return false;
    return true;
}

// Parent hops from the active overlay to the node whose subtree carries the
// band menu's header, or -1 when the menu is not up. Reported per step so a
// scoping miss is visible instead of reading as a closed menu.
inline int menu_scope_depth = -1;
// The node the band header was found under: it contains the band menu even
// while a submenu is the top overlay, so rows of the band menu itself can be
// aimed at by label.
inline spectr::editor_view::View* menu_band_scope = nullptr;

spectr::editor_view::View* menu_container(spectr::editor_view::View& root, int& band_number) {
    band_number = -1;
    menu_scope_depth = -1;
    menu_band_scope = nullptr;
    auto* overlay = root.interaction().active_overlay;
    if (overlay == nullptr) return nullptr;
    // A submenu panel (`Macros`, `Modulation`) takes the active-overlay slot
    // while the band menu stays mounted underneath it -- Escape has to be
    // pressed twice to get back to the editor, which is how you can tell the
    // menu is still there. So the header that identifies the menu is NOT in
    // the top overlay; it is in an ancestor. Reading only the top overlay
    // made every row behind a submenu report `menu-absent`, which is
    // indistinguishable from the menu having closed, and it blinded this
    // probe to both submenus.
    //
    // The scope returned stays the TOP overlay: that is where a press lands
    // and where the submenu's own rows are. Only the identification walks up.
    // Requiring an active overlay first is what keeps the walk honest -- a
    // closed menu returns before it, so a stray hidden "BAND n" label
    // elsewhere in the editor can never make a closed menu read as open.
    int depth = 0;
    for (auto* node = overlay; node != nullptr; node = node->parent(), ++depth) {
        const auto* header =
            find_label_if(*node, is_band_header, std::string{}, true);
        if (header == nullptr) continue;
        band_number = std::atoi(header->text().c_str() + 5);
        menu_scope_depth = depth;
        menu_band_scope = node;
        return overlay;
    }
    return nullptr;
}

struct RowAim {
    bool found = false;
    spectr::editor_view::View* row = nullptr;
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
    float cx = 0.0f, cy = 0.0f;
};

RowAim aim_row(spectr::editor_view::View& scope, const std::string& suffix) {
    RowAim aim;
    const auto* label = find_label_if(scope, ends_with, suffix);
    if (label == nullptr) return aim;
    auto* live = const_cast<spectr::editor_view::Label*>(label);
    aim.found = true;
    aim.row = nearest_clickable(live);
    root_origin_of(*live, aim.x, aim.y);
    aim.w = live->bounds().width;
    aim.h = live->bounds().height;
    aim.cx = aim.x + aim.w * 0.5f;
    aim.cy = aim.y + aim.h * 0.5f;
    return aim;
}

/// The nearest ancestor of @p view that clips (overflow other than visible)
/// and leaves @p view's centre outside its box, or nullptr. @p dy is set to
/// the direction a wheel must move the content to bring the centre in.
spectr::editor_view::View* clipping_ancestor(spectr::editor_view::View& view, float cx, float cy,
                                    float& wx, float& wy, float& dy) {
    for (auto* a = view.parent(); a != nullptr; a = a->parent()) {
        if (a->overflow() == spectr::editor_view::View::Overflow::visible) continue;
        float ax = 0.0f, ay = 0.0f;
        root_origin_of(*a, ax, ay);
        const auto b = a->bounds();
        if (cx >= ax && cx <= ax + b.width && cy >= ay && cy <= ay + b.height)
            return nullptr;
        wx = ax + b.width * 0.5f;
        wy = ay + b.height * 0.5f;
        dy = cy > ay + b.height ? 60.0f : -60.0f;
        return a;
    }
    return nullptr;
}

std::string json_escape(const std::string& in) {
    std::string out;
    for (char c : in) {
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
        else if (static_cast<unsigned char>(c) < 0x20) out += " ";
        else out.push_back(c);
    }
    return out;
}

}  // namespace spectr_menu_probe


#include <atomic>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <cerrno>
#include <csignal>
#include <unistd.h>
#endif

// The editor relies on Pulp's view-first open: a hosted editor returns its
// sized view before the document is evaluated.
#if !defined(PULP_VIEW_HAS_DEFERRED_DOCUMENT_LOAD)
#error "Spectr's native editor requires a Pulp SDK with view-first document loading"
#endif

namespace spectr {

namespace {
std::atomic<bool> g_editor_owns_resize_grip{false};
}  // namespace

void set_editor_owns_resize_grip(bool value) {
    g_editor_owns_resize_grip.store(value, std::memory_order_relaxed);
}

bool editor_owns_resize_grip() {
    return g_editor_owns_resize_grip.load(std::memory_order_relaxed);
}

namespace {

constexpr float kPublishPeriodSeconds = 1.0f / 30.0f;

// Editor-owned resize affordance, laid into the bottom bar rather than floated
// in the corner behind it — the arrangement Arturia's Efx FRAGMENTS uses in
// Logic, where the grip lines sit at the far right of the plug-in's own bottom
// chrome strip, in line with that strip's controls.
//
// Under the pinned viewport (see make_editor_view_size) the bottom bar's
// geometry is CONSTANT, which is what makes fixed placement correct here: the
// materialized layout always runs at the authored 1320x860 box, so the
// `width < 1200` compact branch that used to move these controls is now
// unreachable and the gutter can no longer change under the grip. Authored
// geometry, read off applySpectrResponsiveLayout:
//   * bar        y = 860 - 56 = 804, height 56, full width
//   * gear / "?" 26x26 at y = 804 + 15.5, the help button ending at x = 1300
//   * gutter     x = 1300 .. 1320, i.e. 20pt
// The full 20pt gutter is the hit target. This keeps the adjacent help button
// untouched while making the corner much easier to acquire than the original
// 14pt target. The painted diagonals remain inset within this box, so the grip
// gains usability without becoming visually heavy. It is flush to the
// plug-in content's bottom-right corner, matching the conventional AU resize
// affordance. `editor resize grip overlaps no other control` pins clearance
// from the adjacent controls.
constexpr float kResizeGripSize = 20.0f;
constexpr float kResizeGripInset = 0.0f;
constexpr float kResizeGripBottomInset = 0.0f;
// The materialized DesignIR tree is a sandwich: `__pulp_materialized_surface__`
// paints at z = -20000 and `__pulp_materialized_behavior__` takes interaction at
// z = +20000. Native chrome that must own its own rect has to clear the
// behaviour layer, not merely the surface — at any z below it the grip paints
// but never receives the press, because `View::hit_test` resolves the
// full-bleed behaviour node first. The SDK does not export that value, so the
// relationship is pinned by `editor resize grip outranks the behaviour layer`
// in test_native_state_parity.cpp: if the materializer ever raises its z, that
// test fails loudly instead of the grip going quietly dead.
constexpr int kResizeGripZIndex = 30000;
constexpr std::size_t kVisibleAnalyzerPointCount = 321;
constexpr std::size_t kOverviewAnalyzerPointCount = 121;
constexpr float kAnalyzerCeilingDb = 24.0f;

// `ResizableCorner` supplies the shape (non-focusable, wants mouse input) but
// NOT the platform arithmetic. Pulp's generic `ResizableCorner` consumes
// host-normalized movement deltas when they are available, so its cumulative
// `on_resize` delta remains invariant while Logic changes the editor and window
// sizes underneath the captured pointer.
class EditorResizeGrip : public spectr::editor_view::ResizableCorner {
public:
    EditorResizeGrip() {
        // Pulp maps this through the shared macOS cursor helper, including in
        // embedded AU editors, so the larger hit target also gets the expected
        // diagonal resize feedback.
        set_cursor(spectr::editor_view::View::CursorStyle::bottom_right_resize);
    }

    std::function<void()> on_drag_begin;

    // ResizableCorner strokes with the theme's `control.border`, which on this
    // near-black background is effectively invisible — instrumenting the live
    // standalone showed paint firing with correct bounds while the corner read
    // as empty in a screenshot. A grip nobody can see is a grip nobody drags,
    // so draw it explicitly at a contrast that survives the dark theme.
    // The diagonals stay clear of the window corner: on macOS 26+ the plug-in
    // window's bottom-right corner is rounded and masks roughly the outer 4pt
    // of the content along the diagonal, which hid the first two strokes of a
    // flush grip in Pro Tools. The hit box is still flush; only the ink moves.
    static constexpr float kCornerClearance = 6.0f;

    void paint(spectr::editor_canvas::Canvas& canvas) override {
        const float w = bounds().width - kCornerClearance;
        const float h = bounds().height - kCornerClearance;
        canvas.set_line_width(1.5f);
        for (int i = 0; i < 3; ++i) {
            const float inset = 2.0f + static_cast<float>(i) * 5.0f;
            canvas.set_stroke_color(spectr::editor_canvas::Color::rgba8(
                190, 200, 214, static_cast<uint8_t>(hovered_ ? 235 : 170)));
            canvas.stroke_line(w - inset, h - 1.0f, w - 1.0f, h - inset);
        }
    }

    void on_mouse_enter() override { hovered_ = true; }
    void on_mouse_leave() override { hovered_ = false; }

    void on_mouse_down(spectr::editor_view::Point pos) override {
        spectr::editor_view::ResizableCorner::on_mouse_down(pos);
        if (on_drag_begin) on_drag_begin();
    }

private:
    bool hovered_ = false;
};
struct EmbeddedFile {
    const char* relative_path;
    const unsigned char* data;
    std::size_t size;
};

const std::array kEmbeddedFiles{
    SPECTR_NATIVE_EMBEDDED_FILES
};

constexpr const char* kPackagePrefix = "spectr-native-materialized-";

// Identity of the embedded package: file count, total bytes and a content
// digest, hex. Any build that adds, removes, resizes or edits a file names a
// different directory, so two Spectr builds loaded into one host process never
// share a package. Hashed once per process (~8 MB) and cached.
const std::string& embedded_package_stamp() {
    static const std::string stamp = spectr::embedded_package_identity(kEmbeddedFiles);
    return stamp;
}

#if !defined(_WIN32)
// Packages left by host processes that have exited. A package now outlives the
// editor that wrote it (see package_path_for), so without this sweep every
// host session would strand one in the temp directory. Runs once per process,
// off nothing but a directory listing and kill(pid, 0) -- but that listing is
// the whole per-user temp directory (tens of thousands of entries on a
// developer Mac) plus a remove_all of each stranded ~8 MB package, 40-160 ms
// cold. It must never run inside the host's view-creation call, so it runs on
// its own thread; it only ever touches other processes' packages.
void sweep_packages_of_exited_processes_now(const std::filesystem::path& directory,
                                            const std::atomic<bool>& stop) {
    PULP_TRACE_SCOPE_NAMED("io", "spectr_sweep_stale_packages");
    const std::string prefix{kPackagePrefix};
    std::error_code ec;
    for (std::filesystem::directory_iterator it(directory, ec), end;
         !ec && !stop.load(std::memory_order_relaxed) && it != end; it.increment(ec)) {
        const auto name = it->path().filename().string();
        if (name.rfind(prefix, 0) != 0) continue;
        const auto pid_begin = prefix.size();
        const auto pid_end = name.find('-', pid_begin);
        if (pid_end == std::string::npos || pid_end == pid_begin) continue;
        pid_t pid = 0;
        try {
            pid = static_cast<pid_t>(std::stol(name.substr(pid_begin, pid_end - pid_begin)));
        } catch (...) {
            continue;
        }
        if (pid <= 0 || pid == getpid()) continue;
        if (kill(pid, 0) == 0 || errno != ESRCH) continue;  // alive, or not ours to judge
        std::error_code remove_ec;
        std::filesystem::remove_all(it->path(), remove_ec);
    }
}

// Starts the sweep once per process. The thread is a function-local static,
// so unloading the plug-in image (or process exit) requests a stop and joins
// it rather than leaving it running in unmapped code.
void sweep_packages_of_exited_processes(const std::filesystem::path& directory) {
    struct Sweeper {
        std::atomic<bool> stop{false};
        std::thread thread;
        explicit Sweeper(std::filesystem::path dir)
            : thread([this, dir = std::move(dir)] {
                  sweep_packages_of_exited_processes_now(dir, stop);
              }) {}
        ~Sweeper() {
            stop.store(true, std::memory_order_relaxed);
            if (thread.joinable()) thread.join();
        }
    };
    static Sweeper sweeper(directory);
}
#endif

// One package per host process and build, shared by every Spectr editor in
// that process and kept for the life of the process.
//
// It used to be one package per Processor instance, removed when the editor
// closed. Every editor open therefore rewrote ~2.7 MB synchronously inside
// the host's view-creation call (AU v2 `uiViewForAudioUnit:`), the one place
// the host is blocked waiting for us: 18 ms on an idle disk, 273 ms measured
// under build load. The package is immutable for a given build, so a reopen,
// a second instance, or a second window in the same host now finds it on
// disk (stamp + per-file size check in write_embedded_package) and writes
// nothing.
std::filesystem::path package_path_for(const void*) {
    std::error_code ec;
    auto directory = std::filesystem::temp_directory_path(ec);
    if (ec) return {};
    std::ostringstream name;
#if defined(_WIN32)
    const auto process_id = _getpid();
#else
    const auto process_id = getpid();
    sweep_packages_of_exited_processes(directory);
#endif
    name << kPackagePrefix << process_id << '-' << embedded_package_stamp();
    return directory / name.str();
}

// True when every embedded file is already on disk at exactly its embedded
// size. Sizes only -- this runs on the editor-open path where the host is
// blocked, so it must stay a handful of stat() calls and never read content.
// A regenerated package that happened to preserve every file's size byte for
// byte would defeat it, which is why the caller ALSO gates on a stamp that
// changes with the build (count, size and a content digest).
bool embedded_package_is_current(const std::filesystem::path& path) {
    std::error_code ec;
    for (const auto& file : kEmbeddedFiles) {
        const auto size = std::filesystem::file_size(path / file.relative_path, ec);
        if (ec || size != file.size) return false;
    }
    return true;
}

// The materialized package is ~8 MB across runtime.js, the materialized
// document, design.js and the assets, and this used to rewrite all of it with
// `trunc` on EVERY editor open. In a plug-in host that write is synchronous
// inside `uiViewForAudioUnit:`, so Logic sat blocked on it before the editor
// could paint a single frame -- the visible symptom being a two-second sequence
// of Logic's grey placeholder, then the unpainted NSView's white, then the
// cleared GPU surface's black, before the UI finally appeared. Rewriting
// identical bytes on the one path where the host is stalled is pure cost.
//
// Skip when the package on disk already matches this build. The stamp carries
// the file count, total byte count and a content digest, so adding, removing,
// resizing or editing any file invalidates it; the per-file size check then catches a partial or interrupted
// previous write. Anything unexpected falls through to the full write, so the
// worst case is the old behaviour rather than a stale editor.
// Negative-control plant for the group-drag mute contract.
//
// A test that asserts "a group drag leaves mute alone" is worth nothing until
// it has been shown FAILING against the defect, and the only honest way to
// show that is to put the defect back in the shipping asset rather than to
// simulate its symptom. This reverts exactly the load-bearing line of the fix
// -- the group branch's commit -- in the materialized document as it is
// written to the package the editor loads, which restores the real pre-fix
// path: an offset committed through the DRAW commit, which reads a finite
// gain over a muted band as "unmute it".
//
// It aborts rather than continuing when the anchor is not found exactly once.
// A plant that silently failed to apply would leave the control measuring a
// healthy app and reporting a clean pass, which is the one outcome a negative
// control must never produce.
bool plant_once(std::string& document, const char* from, const char* to,
                const char* what) {
    const std::string needle{from};
    const std::size_t at = document.find(needle);
    if (at == std::string::npos) {
        std::fprintf(stderr, "[plant] FATAL: anchor %s absent; the control "
                             "would measure a healthy app\n", from);
        return false;
    }
    if (document.find(needle, at + needle.size()) != std::string::npos) {
        std::fprintf(stderr, "[plant] FATAL: anchor %s occurs more than once\n",
                     from);
        return false;
    }
    document.replace(at, needle.size(), to);
    std::fprintf(stderr, "[plant] %s\n", what);
    return true;
}

// The two ways a group drag can be wrong, each plantable on its own.
//
// UNMUTE is the defect the user reported: the offset goes through the DRAW
// commit, which reads a finite gain over a muted band as "unmute it".
//
// FREEZE is the other wrong answer, and the reason the mute assertion alone is
// not enough. It holds the mute and discards the offset, so the muted bands
// stay silent and stay put while the rest of the selection moves -- which is
// what the draw path does with `unmuteOnDraw` off, and which is invisible in
// any screenshot because a muted band draws no bar to be in the wrong place.
bool plant_group_drag_unmute(std::string& document) {
    return plant_once(document, "commitGroupOffset(map);",
                      "commitDrawnGains(map);",
                      "group drag routed back through the draw commit "
                      "(pre-fix behaviour)");
}

bool plant_group_drag_freeze(std::string& document) {
    return plant_once(document,
                      "mutedGainDbRef.current[index] = clamp(value, -1, 1) * 24;",
                      "mutedGainDbRef.current[index] = "
                      "mutedGainDbRef.current[index];",
                      "group drag holds mute but discards the offset "
                      "(frozen-member behaviour)");
}

bool write_embedded_package(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::create_directories(path / "assets", ec);
    if (ec) return false;

    const bool plant_unmute =
        SPECTR_TEST_ENV("SPECTR_GROUP_DRAG_UNMUTE_PLANT") != nullptr;
    const bool plant_freeze =
        SPECTR_TEST_ENV("SPECTR_GROUP_DRAG_FREEZE_PLANT") != nullptr;
    const bool plant = plant_unmute || plant_freeze;

    const auto& stamp = embedded_package_stamp();
    const auto stamp_path = path / ".package-stamp";

    // A planted package must never be served from the stamp fast path: its
    // bytes differ from the build's by construction, so the stamp describes a
    // package that is not the one on disk.
    if (!plant) {
        std::ifstream existing(stamp_path, std::ios::binary);
        std::string found;
        if (existing && std::getline(existing, found) && found == stamp
            && embedded_package_is_current(path)) {
            return true;
        }
    }

    for (const auto& file : kEmbeddedFiles) {
        std::string body(reinterpret_cast<const char*>(file.data), file.size);
        if (plant
            && std::string_view{file.relative_path}
                   == "materialized-document.runtime.json") {
            if (plant_unmute && !plant_group_drag_unmute(body)) return false;
            if (plant_freeze && !plant_group_drag_freeze(body)) return false;
        }
        std::ofstream stream(path / file.relative_path,
                             std::ios::binary | std::ios::trunc);
        if (!stream) return false;
        stream.write(body.data(),
                     static_cast<std::streamsize>(body.size()));
        if (!stream.good()) return false;
    }

    // A planted package's bytes do not match the stamp this build would write,
    // so it gets none: the next ordinary open rewrites the real asset instead
    // of inheriting the plant.
    if (plant) {
        std::error_code remove_ec;
        std::filesystem::remove(stamp_path, remove_ec);
        return true;
    }

    // Written last: a stamp is only meaningful once every file it describes is
    // on disk, so an interrupted write leaves no stamp and the next open
    // rewrites rather than trusting a partial package.
    std::ofstream stamp_out(stamp_path, std::ios::binary | std::ios::trunc);
    if (!stamp_out) return false;
    stamp_out << stamp << '\n';
    return stamp_out.good();
}

bool finite_spectrum(const pulp_ui::SpectrumData& spectrum) noexcept {
    if (spectrum.num_bins < 2 || spectrum.fft_size < 2
        || !std::isfinite(spectrum.sample_rate) || spectrum.sample_rate <= 0.0f
        || !std::isfinite(spectrum.floor_db) || spectrum.floor_db >= 0.0f)
        return false;
    for (int bin = 0; bin < spectrum.num_bins; ++bin)
        if (!std::isfinite(spectrum.magnitude_db[static_cast<std::size_t>(bin)]))
            return false;
    return true;
}

std::vector<float> analyzer_trace(const pulp_ui::SpectrumData& spectrum,
                                  float min_hz,
                                  float max_hz,
                                  std::size_t point_count) {
    std::vector<float> result(point_count, spectrum.floor_db);
    const auto bin_hz = spectrum.sample_rate / static_cast<float>(spectrum.fft_size);
    const auto last_bin = spectrum.num_bins - 1;
    const auto log_min = std::log(min_hz);
    const auto log_span = std::log(max_hz) - log_min;
    for (std::size_t point = 0; point < point_count; ++point) {
        const auto lower_hz = std::exp(log_min
            + static_cast<float>(point) / static_cast<float>(point_count) * log_span);
        const auto upper_hz = std::exp(log_min
            + static_cast<float>(point + 1) / static_cast<float>(point_count) * log_span);
        const auto first = std::clamp(static_cast<int>(std::ceil(lower_hz / bin_hz)),
                                      0, last_bin);
        const auto last = std::clamp(static_cast<int>(std::floor(upper_hz / bin_hz)),
                                     0, last_bin);
        float peak = spectrum.floor_db;
        if (first <= last) {
            for (int bin = first; bin <= last; ++bin)
                peak = std::max(peak,
                    spectrum.magnitude_db[static_cast<std::size_t>(bin)]);
        } else {
            const auto center_hz = std::sqrt(lower_hz * upper_hz);
            const auto position = std::clamp(center_hz / bin_hz,
                0.0f, static_cast<float>(last_bin));
            const auto left = static_cast<int>(std::floor(position));
            const auto right = std::min(left + 1, last_bin);
            const auto mix = position - static_cast<float>(left);
            peak = spectrum.magnitude_db[static_cast<std::size_t>(left)]
                + (spectrum.magnitude_db[static_cast<std::size_t>(right)]
                   - spectrum.magnitude_db[static_cast<std::size_t>(left)]) * mix;
        }
        result[point] = std::clamp(peak, spectrum.floor_db, kAnalyzerCeilingDb);
    }
    return result;
}

// Payloads are built as values and handed to dispatch_native_message, which
// invokes the page's receiver directly. Formatting them as a script instead
// meant compiling a ~5 KB literal per frame. The object carries no class
// name, so the receiver sees exactly these members and nothing else.
choc::value::Value analyzer_trace_value(float min_hz,
                                        float max_hz,
                                        std::span<const float> values) {
    auto magnitudes = choc::value::createEmptyArray();
    for (const auto value : values)
        magnitudes.addArrayElement(static_cast<double>(value));
    auto trace = choc::value::createObject("");
    trace.addMember("min_hz", static_cast<double>(min_hz));
    trace.addMember("max_hz", static_cast<double>(max_hz));
    trace.addMember("magnitude_db", magnitudes);
    return trace;
}

// Digital silence has no level: `peak_db` is left undefined rather than 0,
// and the receiver reads anything that is not a finite number as silence.
choc::value::Value make_output_meter_payload(float peak_db, bool over,
                                             float trim_db) {
    auto payload = choc::value::createObject("");
    payload.addMember("schema_version", static_cast<std::int32_t>(1));
    payload.addMember("peak_db", std::isfinite(peak_db)
        ? choc::value::createFloat64(static_cast<double>(peak_db))
        : choc::value::Value{});
    payload.addMember("over", over);
    payload.addMember("trim_db", static_cast<double>(trim_db));
    return payload;
}

// The header's level knobs ride the meter's publication: Intensity, Mix and
// Auto Gain are host parameters, so automation must move them, and the
// applied Auto Gain level is what the AUTO pill's tooltip reports.
choc::value::Value make_output_meter_payload(
    const spectr::Spectr::OutputLevelReading& level) {
    auto payload = make_output_meter_payload(level.peak_db, level.over, level.trim_db);
    payload.addMember("intensity_pct", static_cast<double>(level.intensity_percent));
    payload.addMember("mix_pct", static_cast<double>(level.mix_percent));
    payload.addMember("auto_gain", level.auto_gain);
    payload.addMember("auto_gain_db", static_cast<double>(level.auto_gain_db));
    return payload;
}

} // namespace

namespace {
// The settings body is the only scroll container in the panel, but the editor
// tree carries others, so collect them all and let the caller skip any that
// cannot scroll.
void collect_depths(const spectr::editor_view::View& view, int depth, std::vector<int>& out) {
    out.push_back(depth);
    for (const auto* child : view.sorted_children_by_z_index())
        collect_depths(*child, depth + 1, out);
}

// Name a View::CursorStyle so a probe result reads as the cursor a person
// would see, not an enum ordinal that silently shifts when the enum grows.
const char* cursor_style_name(spectr::editor_view::View::CursorStyle style) {
    using CS = spectr::editor_view::View::CursorStyle;
    switch (style) {
        case CS::default_: return "default";
        case CS::pointer: return "pointer";
        case CS::crosshair: return "crosshair";
        case CS::text: return "text";
        case CS::grab: return "grab";
        case CS::grabbing: return "grabbing";
        case CS::not_allowed: return "not-allowed";
        case CS::invisible: return "invisible";
        case CS::horizontal_resize: return "horizontal-resize";
        case CS::vertical_resize: return "vertical-resize";
        case CS::top_left_resize: return "top-left-resize";
        case CS::top_right_resize: return "top-right-resize";
        case CS::bottom_left_resize: return "bottom-left-resize";
        case CS::bottom_right_resize: return "bottom-right-resize";
        case CS::multi_directional_resize: return "multi-directional-resize";
        case CS::alias: return "alias";
        case CS::copy: return "copy";
        case CS::zoom_in: return "zoom-in";
        case CS::zoom_out: return "zoom-out";
        case CS::context_menu: return "context-menu";
    }
    return "?";
}

// The NSCursor a given style resolves to on macOS, transcribed from
// spectr::editor_view::mac_geometry::set_ns_cursor_for_style. The probe runs headless,
// so it cannot ask AppKit what is on screen; naming the mapped NSCursor keeps
// the last hop auditable instead of implied.
const char* ns_cursor_name(spectr::editor_view::View::CursorStyle style) {
    using CS = spectr::editor_view::View::CursorStyle;
    switch (style) {
        case CS::default_: return "arrowCursor";
        case CS::pointer: return "pointingHandCursor";
        case CS::crosshair: return "crosshairCursor";
        case CS::text: return "IBeamCursor";
        case CS::grab: return "openHandCursor";
        case CS::grabbing: return "closedHandCursor";
        case CS::not_allowed: return "operationNotAllowedCursor";
        case CS::invisible: return "hidden";
        case CS::horizontal_resize: return "resizeLeftRightCursor";
        case CS::vertical_resize: return "resizeUpDownCursor";
        case CS::top_left_resize:
        case CS::bottom_right_resize: return "_windowResizeNorthWestSouthEastCursor";
        case CS::top_right_resize:
        case CS::bottom_left_resize: return "_windowResizeNorthEastSouthWestCursor";
        case CS::multi_directional_resize: return "openHandCursor";
        case CS::alias: return "dragLinkCursor";
        case CS::copy: return "dragCopyCursor";
        case CS::zoom_in: return "zoomInCursor";
        case CS::zoom_out: return "zoomOutCursor";
        case CS::context_menu: return "contextualMenuCursor";
    }
    return "?";
}

void collect_settings_scroll_views(spectr::editor_view::View& view,
                                   std::vector<spectr::editor_view::ScrollView*>& out) {
    if (auto* scroll = dynamic_cast<spectr::editor_view::ScrollView*>(&view))
        out.push_back(scroll);
    for (auto* child : view.sorted_children_by_z_index())
        collect_settings_scroll_views(*child, out);
}
} // namespace

std::vector<spectr::editor_view::CommandID> Spectr::commands() const {
    return {kOpenSettingsCommand, kUndoCommand, kRedoCommand};
}

bool Spectr::perform_command(spectr::editor_view::CommandID id) {
    if ((id != kOpenSettingsCommand && id != kUndoCommand && id != kRedoCommand)
        || !native_scripted_ui_ || !native_scripted_ui_->bridge()) {
        return false;
    }
    try {
        if (id == kUndoCommand || id == kRedoCommand) {
            // Routed through the DOCUMENT's own bridge wrapper, not straight
            // at the EditorBridge handler.
            //
            // Measured on the shipping standalone: `performKeyEquivalent:`
            // offers a Command chord to `rootView->on_global_key` first and
            // returns without any script fan-out when that claims it, so
            // Cmd+Z is answered HERE and the document's keydown listener --
            // and with it the `window.pulp.postMessage('undo')` wrapper --
            // never runs. That wrapper is the only thing that turns an undo
            // response into `emit('processing_state_live', ...)`, and a
            // history replay lands via `replace_processing_state`, which does
            // not advance `host_automation_revision_`, so the editor's own
            // live-publication tick does not fire for it either. Calling the
            // handler directly therefore undid the authority's state and left
            // the screen exactly as it was, which is indistinguishable from
            // Cmd+Z doing nothing -- and is what was reported. Clicking the
            // menu's own Undo row worked the whole time, because that row
            // goes through the wrapper.
            //
            // Going through the wrapper means the chord and the row are one
            // path rather than two that have to be kept in agreement.
            //
            // The command is consumed either way, even when history is empty,
            // so the host never treats Cmd/Ctrl+Z as its own project-removal
            // command.
            native_scripted_ui_->bridge()->load_script(
                id == kUndoCommand
                    ? "(() => { window.pulp.postMessage('undo', {}); "
                      "if (typeof globalThis.__pulpRuntimeSettle__ === "
                      "'function') globalThis.__pulpRuntimeSettle__(8); })();"
                    : "(() => { window.pulp.postMessage('redo', {}); "
                      "if (typeof globalThis.__pulpRuntimeSettle__ === "
                      "'function') globalThis.__pulpRuntimeSettle__(8); })();",
                id == kUndoCommand ? "spectr-undo-command"
                                   : "spectr-redo-command");
            return true;
        }
        native_scripted_ui_->bridge()->load_script(
            "(() => { if (!globalThis.__pulpActivateMaterializedElement__("
            "'[data-spectr-settings-open]', 'click', null)) "
            "throw new Error('settings trigger missing'); "
            "if (typeof globalThis.__pulpRuntimeSettle__ === 'function') "
            "globalThis.__pulpRuntimeSettle__(8); })();",
            "spectr-open-settings-command");
        return true;
    } catch (const std::exception& error) {
        pulp::runtime::log_error(
            "[Spectr native] open-settings command failed: {}", error.what());
        return false;
    }
}

#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
namespace {
// Hand the build-time bytecode of the editor's scripts to the script engine
// when the image loads, before any editor opens. The engine accepts a blob
// only for the exact source (length and SHA-256) and engine build it was
// compiled from, so a script that changed since the build compiles as usual.
[[maybe_unused]] const bool g_embedded_bytecode_registered = [] {
    ::vellum::view::register_embedded_script_bytecode(
        spectr_bytecode::runtime_js_vjsbc, spectr_bytecode::runtime_js_vjsbc_size);
    ::vellum::view::register_embedded_script_bytecode(
        spectr_bytecode::design_js_vjsbc, spectr_bytecode::design_js_vjsbc_size);
    ::vellum::view::register_embedded_script_bytecode(
        spectr_bytecode::help_content_js_vjsbc, spectr_bytecode::help_content_js_vjsbc_size);
    return true;
}();
}  // namespace
#endif

#if defined(SPECTR_NATIVE_EDITOR)
pulp::format::Processor::EditorPrewarm Spectr::editor_prewarm() const {
    // Views of the embedded package, the same bytes write_embedded_package()
    // puts on disk and the editor reads back: runtime.js is evaluated whole,
    // it imports materialized-document.runtime.json, and the document bind
    // evaluates design.js and help-content.js.
    const auto view = [](const char* name) {
        for (const auto& file : kEmbeddedFiles)
            if (std::string_view{file.relative_path} == name)
                return std::string_view{reinterpret_cast<const char*>(file.data), file.size};
        return std::string_view{};
    };
    EditorPrewarm request;
    for (const char* script : {"runtime.js", "design.js", "help-content.js"})
        if (auto text = view(script); !text.empty()) request.scripts.push_back(text);
    if (auto document = view("materialized-document.runtime.json"); !document.empty())
        request.materialized_documents.push_back(document);
    return request;
}
#endif

#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
void Spectr::mount_native_editor_(editor_view::View& editor_root,
                                  pulp::vellum::EditorEnv& env) {
    auto* root = &editor_root;
#else
std::unique_ptr<editor_view::View> Spectr::create_native_editor_() {
    auto root_owner = std::make_unique<editor_view::View>();
    auto* root = root_owner.get();
    (void)install_host_view_first_mouse();
#endif
    PULP_TRACE_SCOPE_NAMED("state", "spectr_editor_create");
    // Logic may retain a detached AUv2 NSView and ask the same Processor for a
    // replacement editor before that retained view is deallocated. In that
    // ordering `on_view_closed(old_root)` has not run yet. Spectr has one
    // materialized runtime and one analyzer frame-clock subscription, so the
    // replacement must explicitly supersede the detached runtime here. If we
    // leave the old subscription installed, open_native_editor_ sees a valid
    // subscription id and never subscribes the replacement root; audio keeps
    // processing while the visible analyzer remains frozen.
    //
    // A later close notification for the retained predecessor is harmless:
    // on_view_closed() identity-checks against native_editor_root_ and cannot
    // tear down the replacement.
    if (native_editor_root_ != nullptr) close_native_editor_();

    // A fresh editor has published nothing, so the first publish_native_layout_
    // must run even though the size it is handed has not changed since the last
    // editor. Reset here rather than on close: create is the one path both the
    // normal and the fail-closed construction share.
    native_published_width_ = 0;
    native_published_height_ = 0;
    // Test-only performance fixture: seed the worst supported layout before
    // the authored document mounts. The external harness still drives the
    // gesture through AppKit/WindowHost; this avoids making dropdown geometry
    // part of a Bands rendering benchmark.
    if (const auto* fixture = SPECTR_TEST_ENV("SPECTR_BANDS_PERF_FIXTURE");
        fixture && std::string_view{fixture} == "1") {
        state().set_value(kParamBandCount, 64.0f);
    }
#if defined(SPECTR_ENABLE_PERF_FIXTURES)
    // Test-only performance fixture: arm LFO 1 over every band so the
    // modulation overlay is the workload under measurement. The audio owner
    // advances the phase inside process(), so a capture that wants motion must
    // also keep audio live (PULP_SCREENSHOT_KEEP_AUDIO=1).
    if (const auto* fixture = SPECTR_TEST_ENV("SPECTR_LFO_PERF_FIXTURE");
        fixture && std::string_view{fixture} == "1") {
        const auto* shape = SPECTR_TEST_ENV("SPECTR_LFO_PERF_SHAPE");
        state().set_value(kParamBandCount, 64.0f);
        state().set_value(kParamLfoShape,
                          shape ? static_cast<float>(std::atof(shape)) : 0.0f);
        state().set_value(kParamLfoRate, 4.0f);
        state().set_value(kParamLfoDepth, 1.0f);
        state().set_value(kParamLfoTarget, 0.0f);
        // The legacy target lane selects a destination but does not enable a
        // route in the current routing model. A fresh LFO drives nothing until
        // its destination switch is on; arm Bank explicitly for this fixture.
        state().set_value(lfo_route_enabled_param_id(0, 0), 1.0f);
        state().set_value(lfo_route_amount_param_id(0, 0), 1.0f);
        state().set_value(kParamLfoEnabled, 1.0f);
    }
#endif
    root->set_theme(spectr::editor_view::Theme::dark());
    root->flex().direction = spectr::editor_view::FlexDirection::column;
    root->set_requires_gpu_host(true);
    spectr::editor_view::route_global_keys(*root, native_command_registry_);

    native_package_path_ = package_path_for(this);
    bool package_written = false;
    {
        PULP_TRACE_SCOPE_NAMED("io", "spectr_write_package");
        package_written = !native_package_path_.empty()
            && write_embedded_package(native_package_path_);
    }
    if (!package_written) {
        pulp::runtime::log_error(
            "[Spectr native] materialized editor package could not be written; editor is fail-closed");
        native_editor_root_ = root;
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
        return;
#else
        return root_owner;
#endif
    }

    spectr::editor_view::ScriptedUiOptions options;
    options.script_path = native_package_path_ / "runtime.js";
    options.enable_hot_reload = false;
    options.enable_theme_reload = false;
    options.enable_runtime_import = true;
    native_scripted_ui_ = std::make_unique<spectr::editor_view::ScriptedUiSession>(
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
        *root, env.params, std::move(options));
    native_scripted_ui_->set_host_kind(
        env.context.host_kind() == pulp::format::EditorHostKind::standalone
            ? "standalone" : "plugin");
#else
        *root, state(), std::move(options));
#endif
    // A new document has drawn none of the display-only publications: the
    // next tick sends each of them again rather than assuming the last
    // editor's state.
    native_modulation_controls_key_ = -1;
    native_modulation_field_shown_ = false;
    native_freeze_display_ = -1;
    native_resolution_key_ = -1;

    if (!native_editor_handlers_registered_) {
        register_spectr_editor_handlers(
            native_editor_bridge_, *this, patterns(), editor_authority());
        native_editor_bridge_.add_handler(
            "spectral_resolution_request",
            [this](const choc::value::ValueView&) {
                // Before the processor is prepared there is no sample rate to
                // resolve against. That is a normal state (an editor a host
                // opens before activating the plug-in), not an error: answer
                // "pending", and the tick publishes the resolution once the
                // processor is prepared.
                SpectralResolutionSnapshot snapshot;
                if (!spectral_resolution_snapshot_(snapshot)) {
                    auto pending = choc::value::createObject("SpectrEditorResolution");
                    pending.addMember("pending", true);
                    return pulp::view::EditorBridge::ok_response(pending);
                }
                // The key is deliberately not recorded here: only the tick's
                // dispatch advances it, so a response the UI rejects is retried.
                return pulp::view::EditorBridge::ok_response(
                    *make_spectral_resolution_payload_(snapshot));
            });
        // A read for the editor's first render: the header's level knobs
        // (Intensity, Mix, Auto Gain, Trim) start at the processor's values
        // instead of defaults the first output_meter publication corrects --
        // a commit after the mount, which re-applies the captured document.
        native_editor_bridge_.add_handler(
            "output_levels_get",
            [this](const choc::value::ValueView&) {
                return pulp::view::EditorBridge::ok_response(
                    make_output_meter_payload(read_output_level()));
            });
        native_editor_handlers_registered_ = true;
    }
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
    native_scripted_ui_->attach_native_message_handler(
        "__spectrEditorDispatch", env.native_message_handler([this](std::string_view json) {
            return native_editor_bridge_.dispatch_json(json);
        }));
#else
    native_editor_bridge_.attach_native_runtime(
        *native_scripted_ui_, "__spectrEditorDispatch");
#endif

    // Pulp holds view::ScopedDeferredDocumentLoad around this call for every
    // host-embedded editor, so load_deferrable() returns the view first there.
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
    std::optional<editor_view::ScopedDeferredDocumentLoad> defer;
    if (env.context.host_kind() == pulp::format::EditorHostKind::plugin) defer.emplace();
#endif
    load_native_document_();

    // ── Editor-owned resize grip ────────────────────────────────────────
    //
    // AU v2 has no host->plugin resize contract. `AUCocoaUIBase` declares only
    // `interfaceVersion` and `uiViewForAudioUnit:withSize:` (host->plugin at
    // creation only), and Logic's AU plugin window reports no AXGrowArea and
    // refuses a host-side resize outright. Resizable AU v2 editors therefore
    // draw their own grip and push a size at the host; JUCE's AU wrapper does
    // exactly this in `resizeHostWindow()`, and reverts host-driven parent
    // resizes in `parentSizeChanged()`. `Processor::request_editor_resize` is
    // Pulp's equivalent, and this grip is the gesture that drives it.
    //
    // The grip is a native, unregistered child of the editor root rather than a
    // scripted widget, for two reasons worth recording:
    //   * Realm teardown is ownership-classified.
    //     `WidgetBridge::clear_quarantined_realm` seeds the root's direct
    //     children with `inherited_this_realm = false` and only flips it for
    //     nodes registered in `owned_widgets_`, so an unregistered native child
    //     is never retired with the realm. This is NOT a claim that
    //     Generous-Corp/pulp#7648 is resolved — that issue still needs
    //     re-verification on its own terms; it is why this particular placement
    //     is safe.
    //   * `View::hit_test` walks children topmost-first, so a last-added,
    //     high-z grip owns its own rect without stealing hits from the
    //     scripted tree beneath it.
    //
    // Failure mode is deliberately inert: the grip only REQUESTS a size. The
    // editor's own geometry changes solely through `on_view_resized`, which
    // fires when the host actually applied the new frame. If the host refuses,
    // nothing here moves, so the internal size and the host window cannot
    // disagree.
    // Only where the format gives the user no resize affordance of its own,
    // which today means AU v2 alone — see set_editor_owns_resize_grip(). It is
    // opt-in, so every other format (and the standalone, where macOS owns these
    // exact pixels and consumes press and click before the content view is
    // asked) gets nothing here by default.
    if (editor_owns_resize_grip()) {
    auto grip = std::make_unique<EditorResizeGrip>();
    grip->set_position(spectr::editor_view::View::Position::absolute);
    grip->set_right(kResizeGripInset);
    grip->set_bottom(kResizeGripBottomInset);
    grip->flex().preferred_width = kResizeGripSize;
    grip->flex().preferred_height = kResizeGripSize;
    grip->set_z_index(kResizeGripZIndex);
    grip->on_drag_begin = [this] {
        // Measure from the HOST size, not the root. Under a pinned viewport the
        // root is constant at the authored box, so basing the drag on root
        // bounds makes every gesture start from the same number and the grip
        // can only ever take a single step.
        native_resize_base_width_ = native_host_width_ > 0
            ? native_host_width_ : kEditorPreferredWidth;
        native_resize_base_height_ = native_host_height_ > 0
            ? native_host_height_ : kEditorPreferredHeight;
        native_resize_refused_ = false;
    };
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
    grip->on_resize = [this, &env](float movement_x, float movement_y) {
#else
    grip->on_resize = [this](float movement_x, float movement_y) {
#endif
        if (native_resize_refused_ || native_resize_base_width_ == 0) return;
        const auto target = resolve_editor_resize(
            native_resize_base_width_, native_resize_base_height_,
            movement_x, movement_y);
        // Skip the round trip while the drag still resolves to the size the
        // host is already at; otherwise a slow drag opens one host transaction
        // per mouse-move that changes nothing. Compared against the host size
        // for the same reason the base is: the root does not move under a pin.
        if (native_host_width_ == target.width
            && native_host_height_ == target.height) {
            return;
        }
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
        const bool accepted = env.request_resize({target.width, target.height, 1.0});
#else
        const bool accepted = request_editor_resize(target.width, target.height);
#endif
        if (!accepted) {
            // One log per gesture, not per mouse-move.
            native_resize_refused_ = true;
            pulp::runtime::log_info(
                "[Spectr native] host refused editor resize to {}x{}; "
                "keeping the current editor size",
                target.width, target.height);
        }
    };
    native_resize_grip_ = grip.get();
    root->add_child(std::move(grip));
    }

    native_editor_root_ = root;
#if !defined(SPECTR_VELLUM_EDITOR_PACKAGE)
    return root_owner;
#endif
}

void Spectr::load_native_document_() {
    if (!native_scripted_ui_) return;
    // Pulp decides when the document is evaluated. Inside a host's
    // view-creation call (ViewBridge::Options::hosted_editor(), every plug-in
    // format) load_deferrable() returns at once and the session evaluates on
    // its second idle poll; standalone and in-process harnesses evaluate here.
    // finish_native_document_load_ runs from the session's callback either way.
    native_document_load_reported_ = false;
    native_scripted_ui_->set_document_loaded_callback(
        [this](bool loaded, const std::string& error) {
            native_document_load_reported_ = true;
            finish_native_document_load_(loaded, error, /*from_session=*/true);
        });
    std::string error;
    bool accepted = false;
    {
        PULP_TRACE_SCOPE_NAMED("js", "spectr_session_load");
        accepted = native_scripted_ui_->load_deferrable(&error);
    }
    // A script that cannot even be read fails before any evaluation, so the
    // callback never ran for it.
    if (!accepted && !native_document_load_reported_)
        finish_native_document_load_(false, error, /*from_session=*/false);
    retire_failed_native_session_();
}

void Spectr::retire_failed_native_session_() {
    if (!native_session_failed_) return;
    native_session_failed_ = false;
    native_scripted_ui_.reset();
}

void Spectr::finish_native_document_load_(bool session_loaded,
                                          const std::string& error,
                                          bool from_session) {
    PULP_TRACE_SCOPE_NAMED("state", "spectr_document_bind");
    // A failure reported from inside the session's own load must not destroy
    // that session while its call is still on the stack; it is marked and
    // retired by the caller or the next frame tick instead.
    const auto fail_closed = [this, from_session] {
        detach_native_dispatch_();
        native_session_failed_ = true;
        if (!from_session) retire_failed_native_session_();
    };
    if (!native_scripted_ui_) return;
    if (!session_loaded) {
        pulp::runtime::log_error(
            "[Spectr native] materialized QuickJS load failed: {}; editor is fail-closed",
            error);
        fail_closed();
        std::error_code ec;
        std::filesystem::remove_all(native_package_path_, ec);
        native_package_path_.clear();
    } else if (auto* bridge = native_scripted_ui_->bridge()) {
        std::ifstream stream(native_package_path_ / "design.js", std::ios::binary);
        std::string design((std::istreambuf_iterator<char>(stream)),
                           std::istreambuf_iterator<char>());
        try {
            bridge->set_script_base_dir(native_package_path_);
            {
                PULP_TRACE_SCOPE_NAMED("js", "spectr_design_script");
                bridge->load_script(design, "spectr-materialized-design");
            }
            // The help overlay's copy. Loaded here rather than inlined into
            // the materialized document so the text is editable without
            // patching a checked-in one-line artifact. It assigns one string
            // and reads nothing, so the order relative to the bind script
            // below does not matter; the overlay reads the global when the
            // reader opens it, which is long after both. A missing or empty
            // asset is not fatal -- the panel says the content did not load
            // rather than painting an empty box.
            {
                std::ifstream help_stream(native_package_path_ / "help-content.js",
                                          std::ios::binary);
                std::string help((std::istreambuf_iterator<char>(help_stream)),
                                 std::istreambuf_iterator<char>());
                if (!help.empty())
                    bridge->load_script(help, "spectr-help-content");
                else
                    pulp::runtime::log_error(
                        "[Spectr native] help-content.js was empty; the help "
                        "overlay will report that its content did not load");
            }
            {
                PULP_TRACE_SCOPE_NAMED("js", "spectr_materialized_bind");
                bridge->load_script(
                    "if (typeof globalThis.__pulpApplyMaterializedVisualAuthority__ === 'function') "
                    "globalThis.__pulpApplyMaterializedVisualAuthority__(); "
                    "if (typeof globalThis.__pulpBindMaterializedCanvases__ === 'function') "
                    "globalThis.__pulpBindMaterializedCanvases__();"
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
                    // The mount commit runs before the runtime installs its
                    // canvas sync, and later commits are scoped, so nothing
                    // would alias the plot canvases' pointer and wheel
                    // handlers onto their live widgets until an unrelated
                    // full pass. One explicit full pass makes the first
                    // pointer event reach the canvas.
                    "if (typeof globalThis.__pulpApplyMaterializedImportMetadata__ === 'function') "
                    "globalThis.__pulpApplyMaterializedImportMetadata__();"
#endif
                    ,
                    "spectr-materialized-bind");
            }
#if defined(_WIN32)
            // The authored glow is static leaf artwork. Retain its pixels so
            // WARP does not rerasterize both full-window radial gradients on
            // every audio/modulation frame. The SDK invalidates on style,
            // bounds, backing-scale and device changes. Live bound canvases
            // deliberately retain their ordinary per-frame drawing path.
            const auto* disable_static_cache =
                SPECTR_TEST_ENV("SPECTR_DISABLE_STATIC_RASTER_CACHE");
            if (!disable_static_cache || std::string_view{disable_static_cache} != "1") {
                if (auto* glow = bridge->widget("Pseudo_body_before")) {
                    // Pulp PR11520 exposes leaf-pixel retention as
                    // set_raster_cached(). Released SDKs expose the older
                    // subtree cache contract, so keep this consumer
                    // buildable against both SDK generations.
                    spectr_cache::retain_static_pixels(*glow);
                }
                // The plot owns a separate grid/rulers canvas whose command
                // stream changes only with its geometry/theme key. Resolve its
                // authored marker rather than a generated native widget ID.
                bridge->load_script(R"JS((() => {
                    const node = document.querySelector('canvas[data-spectr-static-canvas]');
                    const id = node && (node.__pulpId || node.id);
                    if (id && typeof setRasterCached === 'function') {
                        setRasterCached(String(id), true);
                        console.log('[spectr-static-plot-cache] ' + id);
                    }
                })();)JS", "spectr-static-plot-cache");
            }
#endif
            // A tracing build carries a "TRACING" reminder. Pulp paints one
            // from the root View at a fixed corner, above the header's line;
            // the header draws its own on that line instead, so Pulp's is
            // hidden while this editor is open (restored on close).
            if constexpr (pulp::runtime::kTracingEnabled) {
                spectr::editor_view::set_tracing_badge_visible(false);
                bridge->load_script(
                    "if (typeof globalThis.__spectrShowTracingBadge === 'function') "
                    "globalThis.__spectrShowTracingBadge(); "
                    "if (typeof globalThis.__pulpRuntimeSettle__ === 'function') "
                    "globalThis.__pulpRuntimeSettle__(4);",
                    "spectr-tracing-badge");
            }
            // The standalone host can screenshot, but it has no way to drive a
            // control before the capture, so the Settings modal could not be
            // photographed in the shipping app at all. Settings renders empty
            // on an SDK without the retained-scroll flex fix, and that is the
            // one surface the whole-image content floor cannot judge, so the
            // capture has to be reachable without a human at the window.
            if (const auto* open_settings = SPECTR_TEST_ENV("SPECTR_OPEN_SETTINGS");
                open_settings && std::string_view{open_settings} == "1") {
                bridge->load_script(
                    "if (!globalThis.__pulpActivateMaterializedElement__("
                    "'[data-spectr-settings-open]', 'click', null)) "
                    "throw new Error('settings trigger missing'); "
                    "globalThis.__pulpRuntimeSettle__(16);",
                    "spectr-open-settings-fixture");
            }
            // A capture can only photograph what a click has already revealed,
            // and the states worth reviewing -- an expanded LFO, a selected
            // target -- exist only after one. Selectors are comma-separated and
            // applied in order; a miss throws rather than producing a capture
            // of the state we did not reach, which would be indistinguishable
            // from a passing capture of a broken one.
            if (const auto* clicks = SPECTR_TEST_ENV("SPECTR_CLICK");
                clicks != nullptr && *clicks != '\0') {
                std::string script;
                std::string_view remaining{clicks};
                while (!remaining.empty()) {
                    const auto comma = remaining.find(',');
                    const auto selector = remaining.substr(0, comma);
                    if (!selector.empty()) {
                        script += "if (!globalThis.__pulpActivateMaterializedElement__('";
                        script += std::string(selector);
                        script += "', 'click', null)) throw new Error('no element: ";
                        script += std::string(selector);
                        script += "'); globalThis.__pulpRuntimeSettle__(8); ";
                    }
                    if (comma == std::string_view::npos) break;
                    remaining.remove_prefix(comma + 1);
                }
                if (!script.empty())
                    bridge->load_script(script, "spectr-click-fixture");
            }

            // Keys go through the runtime's own listener path, not a native
            // KeyEvent. The editor registers window.addEventListener('keydown',
            // ...), so a native event delivered to the View tree is simply not
            // where the handler is -- dispatching one and reading handled=false
            // measured the wrong thing rather than the app.
            // Make `console.error` say what went wrong.
            //
            // An Error's own properties are NON-ENUMERABLE, so whatever the
            // bridge does to serialise one collapses to `{}` -- which is what
            // `script-ui[error] {}` has been printing for every JS failure in
            // this editor. The payload is byte-identical for a benign probe
            // and for a throw that kills the whole editor subtree, so the log
            // could not tell them apart and three separate root causes were
            // found only by re-deriving them from behaviour.
            //
            // Flattening the arguments HERE, before they reach the bridge,
            // makes the message and the stack survive. It is installed
            // unconditionally and before any fixture script, because the
            // errors worth reading are the ones nobody set out to catch.
            static constexpr const char* kErrorShim = R"JS(
(() => {
  if (typeof console === 'undefined' || console.__spectrErrorShim) return;
  const orig = console.error ? console.error.bind(console) : null;
  const fmt = (v) => {
    try {
      if (v instanceof Error)
        return (v.name || 'Error') + ': ' + (v.message || '')
             + (v.stack ? '\n' + v.stack : '');
      if (typeof v === 'string') return v;
      if (v && typeof v === 'object') {
        const own = Object.getOwnPropertyNames(v);
        if (own.length) return '{' + own.map((k) => {
          let s; try { s = String(v[k]); } catch (e) { s = '<throws>'; }
          return k + ': ' + s;
        }).join(', ') + '}';
      }
      return String(v);
    } catch (e) { return '<unformattable>'; }
  };
  console.__spectrErrorShim = true;
  console.error = function () {
    const text = Array.prototype.map.call(arguments, fmt).join(' ');
    if (orig) orig(text);
  };
})();
)JS";
            bridge->load_script(kErrorShim, "spectr-console-error-shim");

            // A raw eval hook. Distinguishing "the reconciler never handed
            // the style over" from "the style was handed over and did not take
            // effect" needs one direct write from JS, and guessing between
            // those two has already cost this session three wrong theories.
            if (const auto* script = SPECTR_TEST_ENV("SPECTR_EVAL");
                script != nullptr && *script != '\0') {
                bridge->load_script(std::string(script), "spectr-eval-fixture");
            }

            if (const auto* key = SPECTR_TEST_ENV("SPECTR_KEY_JS");
                key != nullptr && *key != '\0') {
                // POSITIVE CONTROL, not decoration. A dispatch that reaches
                // no listener looks exactly like a key the app ignores, so the
                // fixture registers its own listener first and reports whether
                // that one fired. Without this line a "the modal stayed open"
                // result cannot be told from "the event never arrived".
                                std::string js =
                    "(() => { const targets = []; "
                    "if (typeof document !== 'undefined') targets.push(document); "
                    "if (typeof window !== 'undefined' && window !== document) targets.push(window); "
                    "let controlFired = 0; "
                    "for (const t of targets) if (typeof t.addEventListener === 'function') "
                    "t.addEventListener('keydown', () => { controlFired++; }, true); "
                    "const ev = { type: 'keydown', key: '";
                js += key;
                js += "', code: '";
                js += key;
                js += "', bubbles: true, cancelable: true, "
                      "preventDefault() { this.defaultPrevented = true; }, "
                      "stopPropagation() {} }; "
                      "for (const t of targets) if (typeof t.dispatchEvent === 'function') "
                      "t.dispatchEvent(ev); "
                      "const guard = (typeof document !== 'undefined' && document.querySelector) "
                      "? document.querySelector(\"[data-pulp-popup-active='true']\") : 'no-qs'; "
                      "console.log('[key-control] targets=' + targets.length + "
                      "' listeners_fired=' + controlFired + ' popup_active_guard=' + guard); "
                      "if (typeof globalThis.__pulpRuntimeSettle__ === 'function') "
                      "globalThis.__pulpRuntimeSettle__(12); })();";
                bridge->load_script(js, "spectr-key-js-fixture");
            }
            if (const auto* fixture = SPECTR_TEST_ENV("SPECTR_BANDS_PERF_FIXTURE");
                fixture && std::string_view{fixture} == "1") {
                bridge->load_script(
                    "globalThis.__pulpActivateMaterializedElement__("
                    "'[data-spectr-menu-root=\\\"bands\\\"] [data-spectr-menu-trigger]',"
                    "'click', null);"
                    "globalThis.__pulpRuntimeSettle__(4);"
                    "globalThis.__pulpActivateMaterializedElement__("
                    "'[data-spectr-band-count=\\\"64\\\"]','click',null);"
                    "globalThis.__pulpRuntimeSettle__(8);",
                    "spectr-bands-perf-fixture-layout");
            }
        } catch (const std::exception& error) {
            pulp::runtime::log_error(
                "[Spectr native] DesignIR materialization failed: {}; editor is fail-closed",
                error.what());
            fail_closed();
        }
    }
    // A deferred document mounts from the idle tick after the host already
    // reported its size; publish it now that there is a document to lay out.
    // (An immediate load runs inside create_view(), before the root is
    // registered, and open_native_editor_ publishes instead.)
    if (session_loaded && native_editor_root_ != nullptr && native_scripted_ui_
        && native_scripted_ui_->bridge() != nullptr) {
        resize_native_editor_(*native_editor_root_,
                        native_host_width_ > 0 ? native_host_width_
                                               : kEditorPreferredWidth,
                        native_host_height_ > 0 ? native_host_height_
                                                : kEditorPreferredHeight);
        native_editor_root_->request_repaint();
    }
}

void Spectr::open_native_editor_(spectr::editor_view::View& view) {
    PULP_TRACE_SCOPE_NAMED("state", "spectr_editor_opened");
    if (&view != native_editor_root_ || !native_scripted_ui_) return;
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
    const auto host_size = view.plugin_view_host()
        ? view.plugin_view_host()->get_size()
        : editor_view::PluginViewHost::Size{kEditorPreferredWidth, kEditorPreferredHeight};
    resize_native_editor_(view, host_size.width, host_size.height);
#else
    const auto bounds = view.bounds();
    const auto width = bounds.width > 0.0f
        ? static_cast<uint32_t>(std::lround(bounds.width))
        : kEditorPreferredWidth;
    const auto height = bounds.height > 0.0f
        ? static_cast<uint32_t>(std::lround(bounds.height))
        : kEditorPreferredHeight;
    resize_native_editor_(view, width, height);
#endif
    native_host_automation_revision_ = host_automation_revision();
    if (native_frame_subscription_ >= 0) return;
    native_frame_clock_ = view.frame_clock();
    if (!native_frame_clock_) return;
    native_frame_subscription_ = native_frame_clock_->subscribe(
        [this](float dt) { return tick_native_analyzer_(dt); });
    // Subscribing does not, by itself, wake an idle render loop. The host reads
    // FrameClock::has_active_subscribers() only at the bottom of a frame it had
    // already decided to render, and FrameClock::subscribe() performs no
    // invalidation -- so a subscriber added while the loop is parked is never
    // observed, and the loop stays parked. Kick it once here; from the next
    // rendered frame on, the subscriber count keeps it alive on its own.
    view.request_repaint();
}

double Spectr::fixture_now_ms_() {
    using clock = std::chrono::steady_clock;
    static const auto origin = clock::now();
    return std::chrono::duration<double, std::milli>(clock::now() - origin)
        .count();
}

void Spectr::settle_native_runtime_(int frames) {
    if (!native_scripted_ui_ || !native_scripted_ui_->bridge()) return;
    try {
        native_scripted_ui_->bridge()->load_script(
            "if (typeof globalThis.__pulpRuntimeSettle__ === 'function') "
            "globalThis.__pulpRuntimeSettle__(" + std::to_string(frames) + ");",
            "spectr-fixture-settle");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[fixture] settle failed: %s\n", error.what());
    }
}

void Spectr::dump_fixture_stage_(const std::string& stage) {
    const auto* prefix = SPECTR_TEST_ENV("SPECTR_DRAG_DUMP_PREFIX");
    if (prefix == nullptr || *prefix == '\0' || native_editor_root_ == nullptr)
        return;
    spectr::editor_view::LayoutTreeSnapshotOptions options;
    options.surface = "standalone";
    options.viewport_width = native_editor_root_->bounds().width;
    options.viewport_height = native_editor_root_->bounds().height;
    const std::string base = std::string(prefix) + "." + stage;
    std::ofstream out(base + ".layout.json");
    out << spectr::editor_view::dump_layout_tree(*native_editor_root_, options);
    out.close();
    std::vector<int> depths;
    collect_depths(*native_editor_root_, 0, depths);
    std::ofstream depth_out(base + ".depths.json");
    depth_out << '[';
    for (std::size_t i = 0; i < depths.size(); ++i)
        depth_out << (i ? "," : "") << depths[i];
    depth_out << "]\n";
    std::fprintf(stderr, "[fixture] stage %s -> %s.layout.json (t=%.0fms)\n",
                 stage.c_str(), base.c_str(), fixture_now_ms_());
}

void Spectr::publish_freeze_display_() {
    if (!native_scripted_ui_ || !native_scripted_ui_->bridge() || !param_store_) return;
    const auto* store = param_store_;
    const auto lfos_on = [&](std::size_t target) {
        int bits = 0;
        const pulp::state::ParamID enabled[2] = {kParamLfoEnabled, kParamLfo2Enabled};
        for (std::size_t lfo = 0; lfo < 2; ++lfo)
            if (store->get_value(enabled[lfo]) >= 0.5f
                && store->get_value(lfo_route_enabled_param_id(lfo, target)) >= 0.5f)
                bits |= 1 << lfo;
        return bits;
    };
    const int freeze_lfos = lfos_on(static_cast<std::size_t>(ModulationTarget::Freeze));
    const int length_lfos = lfos_on(static_cast<std::size_t>(ModulationTarget::Length));
    // The audio owner's answer while it runs; the drivers from the lanes, so
    // the editor knows who to name even before audio has run.
    const bool driven = freeze_lfos != 0;
    const bool frozen = driven ? freeze_effective() : store->get_value(kParamFreeze) >= 0.5f;
    // The modulated LENGTH / BANDS / preset labels ride this message too:
    // what the closed dropdowns show while an LFO moves them.
    const int length_index = freeze_shown_length_index();
    const int bands = modulated_band_count_shown();
    const bool preset_driven = preset_modulation_driven();
    const int preset_step = preset_driven ? preset_modulation_step_shown() : 0;
    const std::int64_t state = static_cast<std::int64_t>(
        (frozen ? 1 : 0) | (driven ? 2 : 0) | (freeze_lfos << 2) | (length_lfos << 4))
        | (static_cast<std::int64_t>(length_index + 1) << 8)
        | (static_cast<std::int64_t>(bands) << 16)
        | (static_cast<std::int64_t>(preset_driven ? 1 : 0) << 24)
        | (static_cast<std::int64_t>(preset_step + 16) << 25);
    if (state == native_freeze_display_) return;
    native_freeze_display_ = state;
    auto payload = choc::value::createObject("SpectrFreezeDisplay");
    payload.addMember("driven", driven);
    payload.addMember("frozen", frozen);
    auto freeze_list = choc::value::createEmptyArray();
    auto length_list = choc::value::createEmptyArray();
    for (int lfo = 0; lfo < 2; ++lfo) {
        if (freeze_lfos & (1 << lfo)) freeze_list.addArrayElement(lfo + 1);
        if (length_lfos & (1 << lfo)) length_list.addArrayElement(lfo + 1);
    }
    payload.addMember("freeze_lfos", freeze_list);
    payload.addMember("length_lfos", length_list);
    payload.addMember("length_index", static_cast<std::int32_t>(length_index));
    payload.addMember("bands", static_cast<std::int32_t>(bands));
    payload.addMember("preset_driven", preset_driven);
    payload.addMember("preset_step", static_cast<std::int32_t>(preset_step));
    payload.addMember("preset_name", preset_driven ? preset_modulation_name(preset_step)
                                                   : std::string());
    try {
        native_scripted_ui_->bridge()->dispatch_native_message(
            "__spectrPublishNativeMessage", "freeze_display", payload,
            "spectr-freeze-display", "spectr-native-freeze-display");
    } catch (const std::exception& error) {
        pulp::runtime::log_error("[Spectr native] freeze display rejected: {}", error.what());
    }
}

std::optional<choc::value::Value> Spectr::make_spectral_resolution_payload_(
    const SpectralResolutionSnapshot& snapshot) {
    const auto& report = snapshot.report;
    auto payload = choc::value::createObject("SpectrEditorResolution");
    payload.addMember("represented_bands", static_cast<std::int32_t>(report.represented_bands));
    payload.addMember("active_bands", static_cast<std::int32_t>(report.active_bands));
    payload.addMember("fully_represented", report.fully_represented());
    payload.addMember("fft_size", static_cast<std::int32_t>(report.fft_size));
    payload.addMember("sample_rate", static_cast<double>(report.sample_rate));
    payload.addMember("min_hz", static_cast<double>(snapshot.min_hz));
    payload.addMember("max_hz", static_cast<double>(snapshot.max_hz));
    return payload;
}

std::int64_t Spectr::spectral_resolution_key_(const SpectralResolutionSnapshot& snapshot) {
    const auto& report = snapshot.report;
    // What the disclosure shows: a change in any of these is a new publication.
    std::uint64_t key = 1469598103934665603ull;
    const auto mix = [&key](std::uint64_t v) { key = (key ^ v) * 1099511628211ull; };
    mix(static_cast<std::uint64_t>(report.represented_bands));
    mix(static_cast<std::uint64_t>(report.active_bands));
    mix(static_cast<std::uint64_t>(report.fft_size));
    mix(static_cast<std::uint64_t>(report.sample_rate));
    mix(static_cast<std::uint64_t>(snapshot.min_hz * 1000.0));
    mix(static_cast<std::uint64_t>(snapshot.max_hz * 1000.0));
    return static_cast<std::int64_t>(key & 0x7fffffffffffffffull);
}

void Spectr::publish_spectral_resolution_() {
    if (!native_scripted_ui_ || !native_scripted_ui_->bridge()) return;
    // Unavailable (not prepared yet), or already shown: nothing to send.
    SpectralResolutionSnapshot snapshot;
    if (!spectral_resolution_snapshot_(snapshot)) return;
    const std::int64_t key = spectral_resolution_key_(snapshot);
    if (key == native_resolution_key_) return;
    auto payload = make_spectral_resolution_payload_(snapshot);
    if (!payload) return;
    try {
        native_scripted_ui_->bridge()->dispatch_native_message(
            "__spectrPublishNativeMessage", "spectral_resolution", *payload,
            "spectr-spectral-resolution", "spectr-native-spectral-resolution");
        // Recorded only after the dispatch succeeded, so a transient failure
        // is retried on the next tick.
        native_resolution_key_ = key;
    } catch (const std::exception& error) {
        pulp::runtime::log_error("[Spectr native] spectral resolution rejected: {}", error.what());
    }
}

void Spectr::publish_modulation_controls_(const ModulatedFieldSnapshot& modulated,
                                          double phase_1, double phase_2,
                                          const LfoShapeFade& fade_1,
                                          const LfoShapeFade& fade_2) {
    const bool driven = modulated.controls_driven;
    const auto& settings = modulated.settings;
    const bool intensity_on = driven && modulation_drives(settings, ModulationTarget::Intensity);
    const bool mix_on = driven && modulation_drives(settings, ModulationTarget::Mix);
    const bool output_on = driven && modulation_drives(settings, ModulationTarget::Output);
    const bool morph_on = driven && modulation_drives(settings, ModulationTarget::Morph);
    ModulationCoordinates coords;
    if (driven)
        coords = modulation_coordinates(settings, lfo_value(fade_1, phase_1),
                                        lfo_value(fade_2, phase_2));
    const float intensity_pull = intensity_on ? level_pull(coords, ModulationTarget::Intensity) : 0.0f;
    const float mix_pull = mix_on ? level_pull(coords, ModulationTarget::Mix) : 0.0f;
    const float output_db = output_on ? output_modulation_db(coords) : 0.0f;
    const float morph_offset = morph_on
        ? coords[ModulationTarget::Morph] * kModulationMorphExcursion : 0.0f;
    // Quantised to well under a pixel of any control's travel: a knob sweeps
    // 270 degrees over 26 pt, so 1/2048 of its range is a twentieth of a
    // degree. A publication that would draw the same pixels is not sent.
    const auto q = [](float v, float scale) {
        return static_cast<std::int64_t>(std::lround(static_cast<double>(v) * scale)) & 0xFFFF;
    };
    const std::int64_t key = (intensity_on ? 1 : 0) | (mix_on ? 2 : 0)
        | (output_on ? 4 : 0) | (morph_on ? 8 : 0)
        | (q(intensity_pull, 2048.0f) << 4) | (q(mix_pull, 2048.0f) << 20)
        | (q(output_db, 256.0f) << 36) | (q(morph_offset, 2048.0f) << 52);
    if (key == native_modulation_controls_key_) return;
    // Nothing driven and nothing shown: the first frames of a field-only
    // modulation have nothing to say about the controls.
    if (native_modulation_controls_key_ < 0 && !driven) {
        native_modulation_controls_key_ = key;
        return;
    }
    native_modulation_controls_key_ = key;
    PULP_TRACE_SCOPE_NAMED("state", "spectr_modulation_controls");
    auto payload = choc::value::createObject("SpectrModulationControls");
    payload.addMember("intensity_on", intensity_on);
    payload.addMember("mix_on", mix_on);
    payload.addMember("output_on", output_on);
    payload.addMember("morph_on", morph_on);
    payload.addMember("intensity_pull", static_cast<double>(intensity_pull));
    payload.addMember("mix_pull", static_cast<double>(mix_pull));
    payload.addMember("output_db", static_cast<double>(output_db));
    payload.addMember("morph_offset", static_cast<double>(morph_offset));
    try {
        native_scripted_ui_->bridge()->dispatch_native_message(
            "__spectrPublishNativeMessage", "modulation_controls", payload,
            "spectr-modulation-controls", "spectr-native-modulation-controls");
    } catch (const std::exception& error) {
        pulp::runtime::log_error("[Spectr native] modulation controls rejected: {}",
                                 error.what());
    }
}

void Spectr::publish_modulation_frame_() {
    // Modulation overlay. The audio owner publishes the post-LFO band field
    // once per processed block; drawing it is what makes an LFO assigned to a
    // control visibly animate that control.
    //
    // Deliberately a DISTINCT message rather than a reuse of
    // processing_state_live: that one's handler writes the canonical target
    // refs as well as the paint refs, and a later commit would republish those
    // derived LFO values to native as a real host edit -- the modulator would
    // ratchet its own baseline. modulation_frame touches paint only.
    const auto& modulated = read_modulated_field();
    if (!modulated.active
        && modulated.sequence == native_modulation_sequence_) return;
    PULP_TRACE_SCOPE_NAMED("state", "spectr_modulation_frame");
    const bool fresh = modulated.sequence != native_modulation_sequence_;
    native_modulation_sequence_ = modulated.sequence;

    // Two bounds for one hazard: a publication the audio owner has stopped
    // refreshing is no longer evidence about what is being played, and
    // extrapolating one animates a modulator that may already have stopped.
    // One stale tick of tolerance covers a display refreshing faster than the
    // audio owner publishes; past that the overlay holds exactly what it last
    // drew. The wall-clock bound is the backstop for a producer whose sequence
    // keeps moving while its clock does not.
    constexpr int    kMaximumStaleTicks = 1;
    constexpr double kMaximumExtrapolationSeconds = 0.25;
    native_modulation_stale_ticks_ =
        fresh ? 0 : native_modulation_stale_ticks_ + 1;
    if (native_modulation_stale_ticks_ > kMaximumStaleTicks) return;

    // Evaluate the LFO at THIS frame's time rather than repainting the audio
    // owner's last block sample. The publication cadence is the audio block
    // rate and the consumption cadence is the display's; they are unrelated
    // clocks, so a held sample advances three, four or five producer steps per
    // painted frame and the motion visibly judders -- the jitter is in the
    // resampling, not in the oscillator, which is why no waveform escapes it.
    // Extrapolating the published phase makes the painted value a continuous
    // function of display time.
    //
    // This calls the same pure composition the audio owner calls
    // (`snapshot_audible_field`: the mask's mean-read waves plus Bank's
    // handed-over per-sample share), over the inputs the audio owner
    // published, so no DSP is duplicated and the drawn field cannot drift
    // from the audible one.
    const bool reconstructable =
        modulated.active && modulated.published_ns != 0;
    double phase_1 = modulated.phase;
    double phase_2 = modulated.phase_2;
    LfoShapeFade fade_1 = modulated.shape_fade;
    LfoShapeFade fade_2 = modulated.shape_2_fade;
    if (reconstructable) {
        const auto now_ns = std::chrono::duration_cast<
            std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        const double elapsed = std::clamp(
            static_cast<double>(now_ns - modulated.published_ns) * 1e-9,
            0.0, kMaximumExtrapolationSeconds);
        const auto advance = [](double phase, double per_second,
                                double seconds) {
            const double next = phase + per_second * seconds;
            return next - std::floor(next);
        };
        phase_1 = advance(phase_1, modulated.phase_per_second, elapsed);
        phase_2 = advance(phase_2, modulated.phase_2_per_second, elapsed);
        fade_1 = advance_lfo_shape(fade_1, elapsed);
        fade_2 = advance_lfo_shape(fade_2, elapsed);
    }
    // Once the clamp above pins the phase, every further tick would rebuild
    // and dispatch byte-identical numbers. Nothing changed, so nothing is sent.
    const bool unchanged = !fresh
        && phase_1 == native_modulation_drawn_phase_
        && phase_2 == native_modulation_drawn_phase_2_;
    native_modulation_drawn_phase_ = phase_1;
    native_modulation_drawn_phase_2_ = phase_2;
    if (unchanged) return;

    // The header controls an LFO moves -- INTENSITY, MIX, OUTPUT and the
    // MORPH slider -- are drawn at their modulated value around the value the
    // user set (docs/modulation.md, "The knobs"). Sent as the target's
    // coordinate, not as a value: the editor applies it to the base value the
    // control is showing, so a control that host automation is moving shows
    // the automated base and the LFO's movement around it in one frame.
    // Small, and only when a quantised value moved.
    publish_modulation_controls_(modulated, phase_1, phase_2, fade_1, fade_2);

    // The band overlay. Only a field-moving target claims it; a control-only
    // publication (an LFO on Intensity alone) sends nothing here once the
    // overlay's release has gone out.
    if (!modulated.active) {
        if (!native_modulation_field_shown_) return;
        native_modulation_field_shown_ = false;
    } else {
        native_modulation_field_shown_ = true;
    }

    const BandField* drawn = &modulated.field;
    if (reconstructable) {
        native_modulation_drawn_ = snapshot_audible_field(
            modulated, phase_1, phase_2, fade_1, fade_2);
        drawn = &native_modulation_drawn_;
    }

    const auto visible = visible_count(layout());
    // Smoothness instrumentation. A held tick (the painted value did not
    // advance) and an over-long jump are both visible stutter, and neither
    // appears in frame timing -- the frame was painted, on time, carrying the
    // wrong value. Compiles away outside a PULP_TRACING=ON build.
    PULP_TRACE_COUNTER("state", "spectr_mod_seq",
                       static_cast<double>(modulated.sequence));
    PULP_TRACE_COUNTER("state", "spectr_mod_active",
                       modulated.active ? 1.0 : 0.0);
    {
        double sum = 0.0;
        for (std::size_t band = 0; band < visible; ++band)
            sum += static_cast<double>(drawn->bands[band].gain_db);
        PULP_TRACE_COUNTER("state", "spectr_mod_mean_db",
                           visible > 0
                               ? sum / static_cast<double>(visible) : 0.0);
    }

    auto gains = choc::value::createEmptyArray();
    auto muted = choc::value::createEmptyArray();
    for (std::size_t band = 0; band < visible; ++band) {
        gains.addArrayElement(static_cast<double>(drawn->bands[band].gain_db));
        muted.addArrayElement(drawn->bands[band].muted);
    }
    // The window an LFO is moving (Band shift / Band spread). Evaluated at
    // this frame's phase like the control pulls, from the base window the
    // audio owner modulated, so the drawn window and the audible one come
    // from one derivation. Paint only on the editor side: the user's window
    // is never overwritten by it.
    const auto& settings = modulated.settings;
    const bool viewport_driven = modulated.active
        && (modulation_drives(settings, ModulationTarget::ViewportPosition)
            || modulation_drives(settings, ModulationTarget::ViewportZoom));
    Viewport drawn_viewport = modulated.viewport;
    if (viewport_driven && reconstructable)
        drawn_viewport = apply_viewport_modulation(
            modulated.base_viewport,
            modulation_coordinates(settings, lfo_value(fade_1, phase_1),
                                   lfo_value(fade_2, phase_2)));
    auto payload = choc::value::createObject("SpectrModulationFrame");
    payload.addMember("active", modulated.active);
    payload.addMember("sequence",
                      static_cast<std::int64_t>(modulated.sequence));
    payload.addMember("n_visible", static_cast<std::int32_t>(visible));
    payload.addMember("gain_db", gains);
    payload.addMember("muted", muted);
    payload.addMember("viewport_driven", viewport_driven);
    payload.addMember("min_hz", static_cast<double>(drawn_viewport.min_hz));
    payload.addMember("max_hz", static_cast<double>(drawn_viewport.max_hz));
    try {
        native_scripted_ui_->bridge()->dispatch_native_message(
            "__spectrPublishNativeMessage",
            "modulation_frame",
            payload,
            "spectr-modulation-frame",
            "spectr-native-modulation-frame");
    } catch (const std::exception& error) {
        pulp::runtime::log_error(
            "[Spectr native] modulation frame rejected: {}", error.what());
    }
}

bool Spectr::tick_native_analyzer_(float dt) {
    PULP_TRACE_SCOPE_NAMED_ARGS("state", "spectr_analyzer_tick", "dt_seconds", dt);
    retire_failed_native_session_();
    // Pulp's session evaluates a deferred document from its own idle poll;
    // keep ticking until it has.
    if (native_scripted_ui_ && native_scripted_ui_->document_load_pending())
        return true;
    if (!native_scripted_ui_ || !native_scripted_ui_->bridge()) return false;

    // Host-resize fixture. `on_view_resized` is the one entry point a host uses
    // to report a new editor frame, so driving it directly exercises the same
    // code a window drag reaches -- including the pinned-viewport branch that
    // forces the root back to the authored box. Applied once, before any other
    // fixture, so the layout dump, the cursor probe and the gesture probe below
    // all describe the resized editor rather than a mix of two sizes.
    //
    // What this does NOT reach: the window-space -> design-space pointer
    // transform the GPU host applies under a pin. That lives in WindowHost and
    // needs a real window resize, which a headless capture cannot perform. A
    // row resting on input mapping at scale != 1 is not closed by this.
    if (!resize_fixture_applied_ && native_editor_root_ != nullptr) {
        if (const auto* spec = SPECTR_TEST_ENV("SPECTR_RESIZE");
            spec != nullptr && *spec != '\0') {
            const std::string text{spec};
            const auto x = text.find('x');
            if (x != std::string::npos) {
                const auto w = static_cast<std::uint32_t>(
                    std::strtoul(text.substr(0, x).c_str(), nullptr, 10));
                const auto h = static_cast<std::uint32_t>(
                    std::strtoul(text.substr(x + 1).c_str(), nullptr, 10));
                if (w > 0 && h > 0) {
                    resize_native_editor_(*native_editor_root_, w, h);
                    std::fprintf(stderr,
                                 "[resize-fixture] host=%ux%u root=%gx%g\n",
                                 w, h, native_editor_root_->bounds().width,
                                 native_editor_root_->bounds().height);
                }
            }
        }
        resize_fixture_applied_ = true;
    }

    // The About block and its Status Info description sit below the fold, and
    // a capture of the unscrolled panel cannot show whether they truncate or
    // whether the header stays put while they move. Scrolling at mount is too
    // early -- the settings body measures 466x0 with no content until Yoga has
    // run -- so wait for a laid-out scroll container and act once.
    {
        if (const auto* scroll_to = SPECTR_TEST_ENV("SPECTR_SETTINGS_SCROLL");
            scroll_to != nullptr) {
            std::vector<spectr::editor_view::ScrollView*> found;
            if (native_editor_root_ != nullptr)
                collect_settings_scroll_views(*native_editor_root_, found);
            for (auto* scroll : found) {
                const float max_y = scroll->content_size().height
                                  - scroll->bounds().height;
                if (max_y <= 0.0f) continue;
                scroll->set_scroll(scroll->scroll_x(),
                                   max_y * std::strtof(scroll_to, nullptr));
                // Deliberately NOT latched. A click that expands a disclosure
                // grows the content after the first scroll, so a one-shot
                // scroll lands short and the rows it was meant to reveal stay
                // below the fold — reporting them as laid out while no viewer
                // could see them. Re-applying the same fraction each frame is
                // idempotent and self-corrects as the content grows.
                settings_fixture_scrolled_ = true;
            }
        } else {
            settings_fixture_scrolled_ = true;
        }
    }

    // Prove the LFO controls reach DSP state, not just paint. A waveform chip
    // that highlights while ModulationSettings still says Sine looks identical
    // in every screenshot, so the picture cannot answer this and the parameter
    // has to be read back.
    if (const auto* mod_dump = SPECTR_TEST_ENV("SPECTR_MODULATION_DUMP");
        mod_dump != nullptr && settings_fixture_scrolled_) {
        const auto m = modulation_settings();
        const auto shape_name = [](spectr::LfoShape shape) {
            switch (shape) {
                case spectr::LfoShape::Sine: return "Sine";
                case spectr::LfoShape::Triangle: return "Triangle";
                case spectr::LfoShape::Square: return "Square";
                case spectr::LfoShape::Saw: return "Saw";
            }
            return "?";
        };
        std::ofstream out(mod_dump);
        out << "{\"enabled\":" << (m.enabled ? "true" : "false")
            << ",\"shape\":\"" << shape_name(m.shape) << "\""
            << ",\"beats_per_cycle\":" << m.beats_per_cycle
            << ",\"depth\":" << m.depth
            << ",\"lfo2_enabled\":" << (m.lfo2_enabled ? "true" : "false")
            << ",\"lfo2_shape\":\"" << shape_name(m.lfo2_shape) << "\""
            << ",\"lfo2_beats_per_cycle\":" << m.lfo2_beats_per_cycle
            << ",\"lfo2_depth\":" << m.lfo2_depth
            << ",\"target_mask\":" << static_cast<int>(
                   spectr::resolve_modulation_target_mask(m))
            << ",\"route_mask_1\":" << static_cast<int>(spectr::route_mask(m.routes[0]))
            << ",\"route_mask_2\":" << static_cast<int>(spectr::route_mask(m.routes[1]))
            << "}\n";
    }

    // LIVE-WINDOW capture, as distinct from the offscreen composite.
    //
    // Every capture in this harness has gone through view::render_to_png, which
    // composites the view tree directly and never touches the window server's
    // invalidation path. A control that is laid out, has ink in that composite,
    // and still fails to repaint in a real window is invisible to it -- which
    // is why hand testing found repaint defects that nine detectors passed.
    //
    // WindowHost::capture_png() reads the host surface instead, and
    // supports_compositor_capture() says whether those pixels came from the
    // VISIBLE compositor or from a deterministic back buffer. That flag is
    // reported rather than assumed: a back-buffer capture has the same blind
    // spot as render_to_png, so treating it as a live capture would reintroduce
    // exactly the error this exists to remove.
    if (!live_capture_done_) {
        if (const auto* out = SPECTR_TEST_ENV("SPECTR_LIVE_CAPTURE");
            out != nullptr && *out != '\0' && native_editor_root_ != nullptr) {
            auto* host = native_editor_root_->window_host();
            if (host == nullptr) {
                std::fprintf(stderr, "[live-capture] no WindowHost — cannot "
                                     "capture a live surface\n");
                live_capture_done_ = true;
            } else {
                const auto png = host->capture_png();
                std::fprintf(stderr,
                             "[live-capture] bytes=%zu compositor=%s\n",
                             png.size(),
                             host->supports_compositor_capture() ? "yes"
                                                                 : "NO (back buffer)");
                if (!png.empty()) {
                    std::ofstream f(out, std::ios::binary);
                    f.write(reinterpret_cast<const char*>(png.data()),
                            static_cast<std::streamsize>(png.size()));
                }
                live_capture_done_ = true;
            }
        }
    }

    // Key-driven rows -- Escape closing a modal, a chord opening a manager --
    // cannot be reached by clicking, and a capture that cannot reach a state
    // cannot review it. `SPECTR_KEY` accepts `[mod+]*key`, e.g. `escape` or
    // `cmd+shift+p`; modifiers are cmd, meta, ctrl, alt, shift.
    //
    // Delivery mirrors a macOS host, in the host's own order: the focused-view
    // path first (`View::on_key_event`), then the additive script fan-out via
    // `script_events::dispatch_key_for_root` -- the same entry point the
    // plugin editor host calls (and the sibling of the standalone host's
    // `dispatch_global_key`). That second route is what carries a key into the
    // materialized JS runtime, where it is matched against the bridge's
    // registered-shortcut table and, if unclaimed, dispatched as a DOM
    // `keydown`. Both results are reported so a row can say which answered.
    if (!settings_fixture_key_sent_ && settings_fixture_scrolled_) {
        if (const auto* key = SPECTR_TEST_ENV("SPECTR_KEY");
            key != nullptr && native_editor_root_ != nullptr) {
            std::string spec{key};
            uint16_t mods = 0;
            for (;;) {
                const auto plus = spec.find('+');
                if (plus == std::string::npos || plus + 1 >= spec.size()) break;
                const std::string mod = spec.substr(0, plus);
                if (mod == "cmd")        mods |= spectr::editor_view::kModCmd;
                else if (mod == "meta")  mods |= spectr::editor_view::kModMeta;
                else if (mod == "ctrl")  mods |= spectr::editor_view::kModCtrl;
                else if (mod == "alt")   mods |= spectr::editor_view::kModAlt;
                else if (mod == "shift") mods |= spectr::editor_view::kModShift;
                else break;
                spec.erase(0, plus + 1);
            }
            spectr::editor_view::KeyCode code = spectr::editor_view::KeyCode::unknown;
            if (spec == "escape") code = spectr::editor_view::KeyCode::escape;
            else if (spec == "enter") code = spectr::editor_view::KeyCode::enter;
            else if (spec == "tab") code = spectr::editor_view::KeyCode::tab;
            else if (spec == "up") code = spectr::editor_view::KeyCode::up;
            else if (spec == "down") code = spectr::editor_view::KeyCode::down;
            else if (spec.size() == 1) {
                // Printable single character. Letters fold to lower case: the
                // host reports the physical key, and the bridge's own matcher
                // folds 'A'-'Z' the same way.
                char c = spec[0];
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                code = static_cast<spectr::editor_view::KeyCode>(c);
            }
            if (code == spectr::editor_view::KeyCode::unknown) {
                std::fprintf(stderr, "[key-fixture] unknown key '%s'\n", key);
            } else {
                spectr::editor_view::KeyEvent down; down.key = code;
                down.modifiers = mods; down.is_down = true;
                spectr::editor_view::KeyEvent up;   up.key = code;
                up.modifiers = mods;   up.is_down = false;
                const bool view_handled = native_editor_root_->on_key_event(down);
                const bool script_handled =
                    spectr::editor_view::script_events::dispatch_key_for_root(
                        *native_editor_root_, static_cast<int>(code), mods,
                        /*is_down=*/true);
                spectr::editor_view::script_events::dispatch_key_for_root(
                    *native_editor_root_, static_cast<int>(code), mods,
                    /*is_down=*/false);
                native_editor_root_->on_key_event(up);
                std::fprintf(stderr,
                             "[key-fixture] %s mods=%u view_handled=%s "
                             "script_handled=%s\n",
                             key, static_cast<unsigned>(mods),
                             view_handled ? "yes" : "no",
                             script_handled ? "yes" : "no");
            }
            settings_fixture_key_sent_ = true;
        }
    }

    // ── Cursor probe ────────────────────────────────────────────────────
    //
    // CUR-1..4 are about a cursor a person SEES. The previous close rested on
    // a test named "cursors reach the shipping runtime" -- a value arriving in
    // a View slot, which is not the same claim and is why those rows were
    // reopened. This reproduces the shipping resolution instead, verbatim from
    // the macOS host:
    //
    //   mouseMoved:  rootView->simulate_hover(pt);
    //                style = hover_cursor_at(root, pt);   // hit_test->cursor()
    //                set_ns_cursor_for_style(style);
    //   mouseDown:   dragTarget = hit_test(pt); deliver_mouse_down(...);
    //                set_ns_cursor_for_style(dragTarget->cursor());
    //   mouseDragged: deliver_mouse_drag(...);
    //                set_ns_cursor_for_style(dragTarget->cursor());
    //
    // so what this records is the style the host would hand AppKit, not a slot
    // somebody wrote. The ancestor chain is recorded alongside it because CSS
    // `cursor` inherits and View::cursor() does not: a wrapper holding
    // `crosshair` while the hit child holds `default` is exactly the shape of
    // a cursor that reaches the runtime and never reaches the screen, and
    // without the chain that case is indistinguishable from nothing being set.
    // Latched, unlike the layout dump. The dump is idempotent, but a pointer
    // probe MUTATES the app it measures: a press with no release leaves the
    // surface's pointer mode set, and the next tick's hover then reads the
    // cursor of a drag that is still notionally in progress. That is exactly
    // how the first run reported `grabbing` at every point including the plot
    // -- an instrument artefact that looked like a uniform app defect.
    //
    // A COMPLETED drag mutates it too, which is the subtler trap: the JS sets
    // `cursor` on pointerup, that value persists in the View slot, and a later
    // hover over the same view reports it rather than re-resolving -- because
    // a buttonless move delivers no JS pointermove on this host. Measured at
    // (660,60) on the home screen: `crosshair` when probed cold, `grab` when
    // probed after a drag, same hit view either way. So order drag points LAST
    // in SPECTR_CURSOR_POINTS, or treat a hover that follows one as unsound.
    if (settings_fixture_scrolled_ && !cursor_probe_done_) {
        const auto* probe_out = SPECTR_TEST_ENV("SPECTR_CURSOR_PROBE");
        const auto* probe_points = SPECTR_TEST_ENV("SPECTR_CURSOR_POINTS");
        if (probe_out != nullptr && *probe_out != '\0'
            && probe_points != nullptr && *probe_points != '\0'
            && native_editor_root_ != nullptr) {
            auto& root = *native_editor_root_;
            std::ostringstream out;
            out << "{\"schema\":\"spectr-cursor-probe-v1\""
                << ",\"viewport\":{\"w\":" << root.bounds().width
                << ",\"h\":" << root.bounds().height << "}"
                << ",\"probes\":[";
            bool first = true;
            std::string_view rest{probe_points};
            while (!rest.empty()) {
                const auto semi = rest.find(';');
                const auto spec = rest.substr(0, semi);
                if (semi == std::string_view::npos) rest = {};
                else rest.remove_prefix(semi + 1);
                if (spec.empty()) continue;
                const auto eq = spec.find('=');
                if (eq == std::string_view::npos) continue;
                const std::string name{spec.substr(0, eq)};
                std::string coords{spec.substr(eq + 1)};
                // "x,y" is a hover; "x,y>x2,y2" presses at the first point and
                // drags to the second, which is the only way to reach a
                // grabbing cursor -- it exists only while a button is held.
                std::string a_part = coords;
                std::string b_part;
                if (const auto gt = coords.find('>'); gt != std::string::npos) {
                    a_part = coords.substr(0, gt);
                    b_part = coords.substr(gt + 1);
                }
                const auto parse_point = [](const std::string& text,
                                            spectr::editor_view::Point& value) {
                    const auto comma = text.find(',');
                    if (comma == std::string::npos) return false;
                    value.x = std::strtof(text.substr(0, comma).c_str(), nullptr);
                    value.y = std::strtof(text.substr(comma + 1).c_str(), nullptr);
                    return true;
                };
                spectr::editor_view::Point a{};
                spectr::editor_view::Point b{};
                if (!parse_point(a_part, a)) continue;
                const bool is_drag = !b_part.empty() && parse_point(b_part, b);

                using CS = spectr::editor_view::View::CursorStyle;
                CS resolved = CS::default_;
                std::string hit_id = "<none>";
                std::string phase = is_drag ? "drag" : "hover";
                std::vector<std::pair<std::string, CS>> chain;
                bool hit_missing = false;

                if (is_drag) {
                    // mouseDown then mouseDragged, exactly as the host orders
                    // them. The captured target -- not a fresh hit_test at the
                    // drag point -- is what the host reads the style from, so a
                    // probe that re-hit-tests mid-drag would measure a
                    // different mechanism than the one that runs.
                    spectr::editor_view::ViewCapture capture;
                    capture.set(root.hit_test(a));
                    auto* target = capture.live_in(root);
                    if (target == nullptr) {
                        hit_missing = true;
                    } else {
                        spectr::editor_view::deliver_mouse_down(root, target, a, 0, 1);
                        if (auto* live = capture.live_in(root)) {
                            spectr::editor_view::deliver_mouse_drag(root, live, b, 0, 1);
                        }
                        if (auto* live = capture.live_in(root)) {
                            resolved = live->cursor();
                            hit_id = live->id();
                            for (auto* v = live; v != nullptr; v = v->parent())
                                chain.emplace_back(v->id(), v->cursor());
                        } else {
                            hit_missing = true;
                        }
                        // Release before reading anything else. The style is
                        // sampled above, while the button is still notionally
                        // down, because `grabbing` exists only during a drag --
                        // but leaving the press un-released poisons every later
                        // probe in the same run.
                        if (auto* live = capture.live_in(root)) {
                            spectr::editor_view::MouseUpHost up_host;
                            spectr::editor_view::deliver_mouse_up(root, live, b, 0, 1,
                                                         up_host);
                        }
                    }
                } else {
                    // The shipping macOS hover path, in the host's own order:
                    //
                    //   mouseMoved:  rootView->simulate_hover(pt);
                    //                style = hover_cursor_at(root, pt);
                    //                set_ns_cursor_for_style(style);
                    //
                    // `hover_cursor_at` is Pulp's own factoring of the rule
                    // (`hit_test(p) ? target->cursor() : default_`), called BY
                    // `window_host_mac.mm`'s `resolveHoverCursorAt:` and by
                    // `pulp_plugin_apply_hover_cursor`. Calling the library
                    // function rather than open-coding the hit test is what
                    // keeps this probe from drifting away from the host.
                    //
                    // The order matters and is not cosmetic. `simulate_hover`
                    // runs first because it is what flips `hovered_` and fires
                    // `on_hover_move`, which may restyle the tree; resolving
                    // before it would read the PREVIOUS frame's cursor. That
                    // is the same staleness AppKit's own `-cursorUpdate:` pass
                    // exhibits — it resolves from the hit view's slot without
                    // delivering a hover sample, so it shows the slot's prior
                    // value until the next `-mouseMoved:` lands.
                    //
                    // `hover_cursor_at` collapses "nothing under the pointer"
                    // into `default_`, which is the one thing this probe must
                    // NOT do: a dead probe point and "the app shows an arrow
                    // here" have to read differently. So the hit is taken
                    // separately, from a hit test run AFTER the hover sample,
                    // and reported as `hit:false` when it misses.
                    root.simulate_hover(a);
                    spectr::editor_view::View* hover_target = root.hit_test(a);
                    const auto hover_style =
                        spectr::editor_view::hover_cursor_at(root, a);
                    struct { spectr::editor_view::View* target;
                             spectr::editor_view::View::CursorStyle style; }
                        hover{hover_target, hover_style};
                    if (hover.target == nullptr) {
                        hit_missing = true;
                    } else {
                        resolved = hover.style;
                        hit_id = hover.target->id();
                        for (auto* v = hover.target; v != nullptr; v = v->parent())
                            chain.emplace_back(v->id(), v->cursor());
                    }
                }

                out << (first ? "" : ",") << "\n {\"name\":\"" << name << "\""
                    << ",\"phase\":\"" << phase << "\""
                    << ",\"point\":{\"x\":" << a.x << ",\"y\":" << a.y << "}";
                if (is_drag)
                    out << ",\"to\":{\"x\":" << b.x << ",\"y\":" << b.y << "}";
                // A miss is reported as a miss. Falling back to "default" here
                // would make "nothing was under the pointer" -- a broken probe
                // -- read identically to "the app shows an arrow there", which
                // is the exact confusion this whole exercise exists to reject.
                out << ",\"hit\":" << (hit_missing ? "false" : "true")
                    << ",\"hit_id\":\"" << hit_id << "\""
                    << ",\"resolved_cursor\":\""
                    << (hit_missing ? "<no-hit>" : cursor_style_name(resolved))
                    << "\",\"ns_cursor\":\""
                    << (hit_missing ? "<no-hit>" : ns_cursor_name(resolved))
                    << "\",\"ancestor_cursors\":[";
                for (std::size_t i = 0; i < chain.size(); ++i) {
                    out << (i ? "," : "") << "{\"id\":\"" << chain[i].first
                        << "\",\"cursor\":\"" << cursor_style_name(chain[i].second)
                        << "\"}";
                }
                out << "]}";
                first = false;
            }
            out << "\n]}\n";
            std::ofstream file(probe_out);
            file << out.str();
            cursor_probe_done_ = true;
        }
    }

    // ── Pointer fixtures ────────────────────────────────────────────────
    //
    // The status overlay is judged in states only a DRAG reaches, and a
    // screenshot cannot be taken in the middle of a gesture. So the press,
    // each move, and the release are delivered separately through the same
    // pointer_dispatch verbs a window host calls, and the laid-out tree is
    // written between them. "Updates while dragging" is then a comparison of
    // two trees captured before the release, not an inference from a picture
    // taken after it.
    //
    // The tree is the instrument rather than `textContent`, deliberately: the
    // editor writes the live label straight onto the DOM node, and a value that
    // reads back from the shim proves nothing about what the native Label
    // paints. Only the snapshot carries the painted string.
    if (!drag_fixture_done_ && settings_fixture_scrolled_
        && native_editor_root_ != nullptr) {
        if (const auto* spec = SPECTR_TEST_ENV("SPECTR_DRAG");
            spec != nullptr && *spec != '\0') {
            float coords[5] = {0, 0, 0, 0, 0};
            {
                std::string_view rest{spec};
                for (int i = 0; i < 5 && !rest.empty(); ++i) {
                    const auto comma = rest.find(',');
                    coords[i] = std::strtof(std::string(rest.substr(0, comma)).c_str(),
                                            nullptr);
                    if (comma == std::string_view::npos) break;
                    rest.remove_prefix(comma + 1);
                }
            }
            const int steps = std::max(1, static_cast<int>(coords[4]));
            const spectr::editor_view::Point start{coords[0], coords[1]};
            const spectr::editor_view::Point finish{coords[2], coords[3]};
            auto* target = native_editor_root_->hit_test(start);
            std::fprintf(stderr,
                         "[drag] start=(%.1f,%.1f) end=(%.1f,%.1f) steps=%d "
                         "target=%s\n",
                         start.x, start.y, finish.x, finish.y, steps,
                         target ? (target->id().empty() ? "<anonymous>"
                                                        : target->id().c_str())
                                : "NONE");
            if (target != nullptr) {
                dump_fixture_stage_("press-before");
                spectr::editor_view::deliver_mouse_down(*native_editor_root_, target,
                                               start, 0, 1, true);
                settle_native_runtime_(4);
                dump_fixture_stage_("press");
                for (int i = 1; i <= steps; ++i) {
                    const float t = static_cast<float>(i) / steps;
                    const spectr::editor_view::Point p{
                        start.x + (finish.x - start.x) * t,
                        start.y + (finish.y - start.y) * t};
                    spectr::editor_view::deliver_mouse_drag(*native_editor_root_, target,
                                                   p, 0);
                    settle_native_runtime_(4);
                    dump_fixture_stage_("move" + std::to_string(i));
                }
                spectr::editor_view::deliver_mouse_up(*native_editor_root_, target,
                                             finish, 0, 1,
                                             spectr::editor_view::MouseUpHost{});
                settle_native_runtime_(4);
                dump_fixture_stage_("release");
            }
            drag_fixture_finished_ms_ = fixture_now_ms_();
            std::fprintf(stderr, "[drag] released at t=%.0fms\n",
                         drag_fixture_finished_ms_);
        }
        drag_fixture_done_ = true;
    }

#if defined(SPECTR_ENABLE_PERF_FIXTURES)
    // ── Per-frame gesture-perf fixture ──────────────────────────────────
    //
    // SPECTR_GESTURE_PERF=<mods>,<x0>,<y0>,<x1>,<y1>,<steps>
    //   mods   none | cmd | cmd-shift | shift   (anything else disables)
    //   x,y    normalized to the editor root box, top-left origin
    //   steps  drag samples; the gesture emits steps + 1 events
    //
    // Why this exists rather than the window host's own pointer drive: that
    // drive synthesises every NSEvent with `modifierFlags:0`, so it can
    // express a band drag but never a Command-held marquee. Marquee is a
    // separate branch of the editor's pointer handler, not a variant of the
    // drag, so without modifiers it cannot be measured at all.
    //
    // One sample per frame, through the same pointer_dispatch verbs a window
    // host calls, so the JS handler, the React render it schedules, the
    // native commit and the canvas repaint all run exactly as they do under a
    // human pointer. What it does NOT reach is the window-space ->
    // design-space transform in WindowHost; that cost is per-event and
    // identical for every mods value, so it cancels in an A/B.
    // Latched off once the gesture and its readback are behind us, so the
    // frames AFTER the measured window carry none of this fixture's parsing.
    if (!gesture_perf_done_ && native_editor_root_ != nullptr) {
        if (const auto* spec = SPECTR_TEST_ENV("SPECTR_GESTURE_PERF");
            spec != nullptr && *spec != '\0') {
            std::uint16_t mods = 0;
            float pt[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            int steps = 0;
            bool valid = true;
            {
                std::string_view rest{spec};
                const auto take = [&rest]() -> std::string {
                    const auto comma = rest.find(',');
                    std::string field{rest.substr(0, comma)};
                    rest.remove_prefix(comma == std::string_view::npos
                                           ? rest.size()
                                           : comma + 1);
                    return field;
                };
                const std::string name = take();
                if (name == "none") mods = 0;
                else if (name == "cmd") mods = spectr::editor_view::kModCmd;
                else if (name == "shift") mods = spectr::editor_view::kModShift;
                else if (name == "cmd-shift")
                    mods = spectr::editor_view::kModCmd | spectr::editor_view::kModShift;
                else valid = false;
                for (int i = 0; i < 4 && valid; ++i) {
                    const std::string field = take();
                    if (field.empty()) { valid = false; break; }
                    pt[i] = std::strtof(field.c_str(), nullptr);
                    if (!(pt[i] >= 0.0f && pt[i] <= 1.0f)) valid = false;
                }
                const std::string steps_field = take();
                steps = std::atoi(steps_field.c_str());
                if (steps < 1) valid = false;
            }
            // Refuse rather than guess: a typo that silently dragged off-plot
            // would produce a plausible idle trace with no gesture in it.
            if (!valid) {
                if (gesture_perf_tick_ < 0)
                    std::fprintf(stderr,
                                 "[gesture-perf] refusing unparseable spec '%s'\n",
                                 spec);
                gesture_perf_tick_ = 0;
            } else {
                // Enough frames for the document to mount, the band count to
                // settle and the analyzer to start publishing, so the first
                // sample is not competing with first-frame work.
                constexpr int kWarmupFrames = 90;
                const int tick = gesture_perf_tick_ < 0 ? 0 : gesture_perf_tick_;
                gesture_perf_tick_ = tick + 1;
                const int sample = tick - kWarmupFrames;
                // Readback AFTER the measured window. A gain dump proves the
                // marquee did not drag; it cannot prove it SELECTED. Without
                // this, "marquee changed nothing" and "the fixture never
                // reached the marquee branch" produce identical evidence.
                if (sample == steps + 1 && native_scripted_ui_
                    && native_scripted_ui_->bridge()) {
                    try {
                        native_scripted_ui_->bridge()->load_script(
                            "(() => { const h = globalThis.__spectrTestHooks; "
                            "if (!h || typeof h.renderState !== 'function') { "
                            "console.log('[gesture-perf] selection=<no-hook>'); return; } "
                            "const s = h.renderState().selection; "
                            "console.log('[gesture-perf] selection=' + s.length "
                            "+ ' [' + s.join(',') + ']'); })();",
                            "spectr-gesture-perf-readback");
                    } catch (const std::exception& error) {
                        std::fprintf(stderr, "[gesture-perf] readback failed: %s\n",
                                     error.what());
                    }
                    gesture_perf_done_ = true;
                }
                if (sample >= 0 && sample <= steps) {
                    const auto bounds = native_editor_root_->bounds();
                    const float t = static_cast<float>(sample)
                                  / static_cast<float>(steps);
                    const spectr::editor_view::Point p{
                        (pt[0] + (pt[2] - pt[0]) * t) * bounds.width,
                        (pt[1] + (pt[3] - pt[1]) * t) * bounds.height};
                    PULP_TRACE_SCOPE_NAMED("js", "gesture perf sample");
                    if (sample == 0) {
                        gesture_perf_target_ = native_editor_root_->hit_test(p);
                        std::fprintf(stderr,
                                     "[gesture-perf] mods=0x%x start=(%.1f,%.1f) "
                                     "steps=%d root=%gx%g target=%s\n",
                                     static_cast<unsigned>(mods), p.x, p.y, steps,
                                     bounds.width, bounds.height,
                                     gesture_perf_target_
                                         ? (gesture_perf_target_->id().empty()
                                                ? "<anonymous>"
                                                : gesture_perf_target_->id().c_str())
                                         : "NONE");
                        if (gesture_perf_target_ != nullptr)
                            spectr::editor_view::deliver_mouse_down(*native_editor_root_,
                                                           gesture_perf_target_,
                                                           p, mods, 1, true);
                    } else if (gesture_perf_target_ != nullptr) {
                        if (sample == steps) {
                            spectr::editor_view::deliver_mouse_up(
                                *native_editor_root_, gesture_perf_target_, p,
                                mods, 1, spectr::editor_view::MouseUpHost{});
                            std::fprintf(stderr,
                                         "[gesture-perf] released after %d samples\n",
                                         steps);
                            gesture_perf_target_ = nullptr;
                        } else {
                            spectr::editor_view::deliver_mouse_drag(*native_editor_root_,
                                                           gesture_perf_target_,
                                                           p, mods);
                        }
                    }
                }
            }
        }
    }
#endif

    // Timed probes after the gesture. The overlay's hold and its clean
    // disappearance are both TIME properties, so they are read on the wall
    // clock from the same process, at offsets the caller names.
    if (drag_fixture_done_ && drag_fixture_finished_ms_ >= 0.0) {
        if (const auto* offsets = SPECTR_TEST_ENV("SPECTR_STATUS_PROBE_MS");
            offsets != nullptr && *offsets != '\0') {
            std::vector<double> wanted;
            std::string_view rest{offsets};
            while (!rest.empty()) {
                const auto comma = rest.find(',');
                const auto one = rest.substr(0, comma);
                if (!one.empty())
                    wanted.push_back(std::strtod(std::string(one).c_str(), nullptr));
                if (comma == std::string_view::npos) break;
                rest.remove_prefix(comma + 1);
            }
            const double elapsed = fixture_now_ms_() - drag_fixture_finished_ms_;
            while (status_probe_next_ < wanted.size()
                   && elapsed >= wanted[status_probe_next_]) {
                char tag[64];
                std::snprintf(tag, sizeof(tag), "t%.0f",
                              wanted[status_probe_next_]);
                dump_fixture_stage_(tag);
                std::fprintf(stderr, "[status-probe] %s actual=%.0fms\n", tag,
                             elapsed);
                ++status_probe_next_;
            }
        }
    }

    // Ask the HOST for a different editor size, which in the standalone
    // reaches WindowHost::request_content_size and resizes the real NSWindow.
    // This is the only headless way to get a window whose size differs from
    // the authored design box, and therefore the only way to exercise the
    // pinned-viewport window-space -> design-space pointer transform at a
    // scale other than 1. A capture at the default size cannot see a
    // transform bug at all, because there the transform is the identity.
    if (!resize_request_sent_ && settings_fixture_scrolled_) {
        if (const auto* spec = SPECTR_TEST_ENV("SPECTR_REQUEST_RESIZE");
            spec != nullptr && *spec != '\0') {
            const std::string text{spec};
            const auto x = text.find('x');
            if (x != std::string::npos) {
                const auto w = static_cast<std::uint32_t>(
                    std::strtoul(text.substr(0, x).c_str(), nullptr, 10));
                const auto h = static_cast<std::uint32_t>(
                    std::strtoul(text.substr(x + 1).c_str(), nullptr, 10));
                if (w > 0 && h > 0) {
                    const bool accepted = request_editor_resize(w, h);
                    std::fprintf(stderr,
                                 "[request-resize] asked=%ux%u accepted=%s\n",
                                 w, h, accepted ? "yes" : "no");
                }
            }
        }
        resize_request_sent_ = true;
    }

    // Per-tick state trace. SPECTR_STATE_OUT records where a gesture ENDED;
    // this records the path it took. COR-1's claim -- an edge drag never moves
    // the opposite trim -- is false if the opposite trim moves at any point,
    // even briefly, so it can only be judged frame by frame.
    if (settings_fixture_scrolled_) {
        if (const auto* trace_path = SPECTR_TEST_ENV("SPECTR_STATE_TRACE");
            trace_path != nullptr && *trace_path != '\0') {
            const auto snap = processing_state_snapshot();
            const auto n = visible_count(snap.layout);
            int lo = -1, hi = -1, changed = 0;
            for (std::uint32_t i = 0; i < n; ++i) {
                if (snap.field.bands[i].gain_db == 0.0f
                    && !snap.field.bands[i].muted) continue;
                if (lo < 0) lo = static_cast<int>(i);
                hi = static_cast<int>(i);
                ++changed;
            }
            std::ostringstream line;
            line << "{\"t\":" << native_state_trace_tick_++
                 << ",\"host_w\":" << native_host_width_
                 << ",\"host_h\":" << native_host_height_
                 << ",\"min_hz\":" << snap.viewport.min_hz
                 << ",\"max_hz\":" << snap.viewport.max_hz
                 << ",\"n_changed\":" << changed
                 << ",\"lo\":" << lo << ",\"hi\":" << hi << "}\n";
            native_state_trace_ += line.str();
            std::ofstream file(trace_path);
            file << native_state_trace_;
        }
    }

    // Final processing state, rewritten every tick for the same reason the
    // layout dump is: the file that survives is the one nearest the shutter.
    // This is what an externally driven gesture -- PULP_TEST_POINTER_DRAG,
    // which enters through AppKit and therefore through the host's pointer
    // transform -- leaves behind. The stepped probe below cannot answer that:
    // it injects in root coordinates and so is blind to the transform by
    // construction.
    if (settings_fixture_scrolled_) {
        if (const auto* state_out = SPECTR_TEST_ENV("SPECTR_STATE_OUT");
            state_out != nullptr && *state_out != '\0') {
            const auto snap = processing_state_snapshot();
            const auto n = visible_count(snap.layout);
            std::ostringstream out;
            out << "{\"schema\":\"spectr-state-v1\""
                << ",\"host\":{\"w\":" << native_host_width_
                << ",\"h\":" << native_host_height_ << "}"
                << ",\"root\":{\"w\":"
                << (native_editor_root_ ? native_editor_root_->bounds().width : 0.0f)
                << ",\"h\":"
                << (native_editor_root_ ? native_editor_root_->bounds().height : 0.0f)
                << "},\"min_hz\":" << snap.viewport.min_hz
                << ",\"max_hz\":" << snap.viewport.max_hz
                << ",\"n_visible\":" << n
                << ",\"gain_db\":[";
            for (std::uint32_t i = 0; i < n; ++i)
                out << (i ? "," : "") << snap.field.bands[i].gain_db;
            out << "],\"muted\":[";
            for (std::uint32_t i = 0; i < n; ++i)
                out << (i ? "," : "")
                    << (snap.field.bands[i].muted ? "true" : "false");
            out << "]}\n";
            std::ofstream file(state_out);
            file << out.str();
        }
    }

    // ── Stepped-gesture probe ───────────────────────────────────────────
    //
    // COR-1..3 are claims about what happens DURING a drag: that a minimap
    // edge never moves the opposite trim, that a fast band sweep leaves no
    // band behind, that a viewport pan keeps its span. None of those can be
    // read from a before/after pair, and none can be read from a picture --
    // the picture is taken after the release. So this delivers a real gesture
    // through the host's own verbs and reads the plugin's processing state
    // after EVERY delivered sample.
    //
    // SPECTR_GESTURES is a `;`-separated list of
    //     name=[mods:]x0,y0>x1,y1[@steps]
    // in root coordinates, where mods is `-`-joined from
    // none|shift|cmd|alt|ctrl. Gestures run in order against one live editor,
    // with the runtime settled between them, so a sequence that depends on
    // what the previous gesture selected or muted is expressible.
    //
    // deliver_mouse_down / deliver_mouse_drag / deliver_mouse_up with a
    // ViewCapture is the exact sequence PulpMetalView runs (window_host_mac.mm
    // mouseDown:/mouseDragged:/mouseUp:), so a target that claims the drag
    // keeps it here the same way it would under a real pointer. The one thing
    // this deliberately does not reproduce is the host's PointerCoalescer,
    // which merges motion between presented frames: every sample here is
    // delivered. That makes this the ACCURACY instrument and not the latency
    // one -- coalescing can only ever remove samples, and the row's accuracy
    // claim has to hold for the samples that do arrive.
    if (settings_fixture_scrolled_ && !gesture_probe_done_) {
        const auto* gesture_out = SPECTR_TEST_ENV("SPECTR_GESTURE_OUT");
        const auto* gesture_spec = SPECTR_TEST_ENV("SPECTR_GESTURES");
        if (gesture_out != nullptr && *gesture_out != '\0'
            && gesture_spec != nullptr && *gesture_spec != '\0'
            && native_editor_root_ != nullptr) {
            auto& root = *native_editor_root_;
            std::ostringstream out;
            out << "{\"schema\":\"spectr-gesture-probe-v1\""
                << ",\"viewport\":{\"w\":" << root.bounds().width
                << ",\"h\":" << root.bounds().height << "}"
                << ",\"host\":{\"w\":" << native_host_width_
                << ",\"h\":" << native_host_height_ << "}"
                << ",\"gestures\":[";

            // One state sample. gain_db is emitted for every visible band on
            // every sample on purpose: "which bands did this move touch" is
            // the whole of the accuracy question, and a summary statistic
            // (count changed, a hash) cannot answer "which".
            const auto emit_sample = [this, &out](const char* phase,
                                                  spectr::editor_view::Point pt) {
                const auto snap = processing_state_snapshot();
                const auto n = visible_count(snap.layout);
                out << "\n   {\"phase\":\"" << phase << "\""
                    << ",\"x\":" << pt.x << ",\"y\":" << pt.y
                    << ",\"min_hz\":" << snap.viewport.min_hz
                    << ",\"max_hz\":" << snap.viewport.max_hz
                    << ",\"n_visible\":" << n
                    << ",\"gain_db\":[";
                for (std::uint32_t i = 0; i < n; ++i)
                    out << (i ? "," : "") << snap.field.bands[i].gain_db;
                out << "],\"muted\":[";
                for (std::uint32_t i = 0; i < n; ++i)
                    out << (i ? "," : "")
                        << (snap.field.bands[i].muted ? "true" : "false");
                out << "]}";
            };

            int gesture_probe_settle_frames = 8;
            if (const auto* frames = SPECTR_TEST_ENV("SPECTR_GESTURES_SETTLE"))
                gesture_probe_settle_frames = std::max(1, std::atoi(frames));
            bool first_gesture = true;
            std::string_view rest{gesture_spec};
            while (!rest.empty()) {
                const auto semi = rest.find(';');
                const auto spec = rest.substr(0, semi);
                if (semi == std::string_view::npos) rest = {};
                else rest.remove_prefix(semi + 1);
                if (spec.empty()) continue;
                const auto eq = spec.find('=');
                if (eq == std::string_view::npos) continue;
                const std::string name{spec.substr(0, eq)};
                std::string coords{spec.substr(eq + 1)};
                int steps = 24;
                if (const auto at = coords.find('@'); at != std::string::npos) {
                    steps = std::atoi(coords.substr(at + 1).c_str());
                    coords = coords.substr(0, at);
                }
                if (steps < 1) steps = 1;
                // Optional modifier prefix: `name=mods:x0,y0>x1,y1@steps`.
                // Without it this probe delivered every press with
                // modifierFlags 0, which expresses a band drag and nothing
                // else -- a Shift-held mute brush and a Command-held marquee
                // are separate branches of the editor's pointer handler, not
                // variants of the drag, so no amount of driving the drag
                // reaches them. Coordinates carry commas and never a colon,
                // so the split is unambiguous.
                std::uint16_t mods = 0;
                bool mods_ok = true;
                if (const auto colon = coords.find(':');
                    colon != std::string::npos) {
                    // Copied, not viewed: reassigning `coords` below frees
                    // the buffer a string_view into it would still point at.
                    const std::string mod_names = coords.substr(0, colon);
                    coords = coords.substr(colon + 1);
                    std::string_view names{mod_names};
                    while (!names.empty() && mods_ok) {
                        const auto dash = names.find('-');
                        const auto one = names.substr(0, dash);
                        names = dash == std::string_view::npos
                            ? std::string_view{} : names.substr(dash + 1);
                        if (one == "none") continue;
                        else if (one == "shift") mods |= spectr::editor_view::kModShift;
                        else if (one == "cmd") mods |= spectr::editor_view::kModCmd;
                        else if (one == "alt") mods |= spectr::editor_view::kModAlt;
                        else if (one == "ctrl") mods |= spectr::editor_view::kModCtrl;
                        else mods_ok = false;
                    }
                }
                // Refuse rather than guess. A typo'd modifier silently
                // delivered as mods=0 would drive the PLAIN branch and
                // produce a well-formed sample list in which the gesture
                // under test never ran -- which reads exactly like a control.
                if (!mods_ok) {
                    std::fprintf(stderr,
                                 "[gesture-probe] refusing unknown modifier in "
                                 "'%s'\n", std::string(spec).c_str());
                    continue;
                }
                const auto gt = coords.find('>');
                if (gt == std::string::npos) continue;
                const auto parse_point = [](const std::string& text,
                                            spectr::editor_view::Point& value) {
                    const auto comma = text.find(',');
                    if (comma == std::string::npos) return false;
                    value.x = std::strtof(text.substr(0, comma).c_str(), nullptr);
                    value.y = std::strtof(text.substr(comma + 1).c_str(), nullptr);
                    return true;
                };
                spectr::editor_view::Point a{};
                spectr::editor_view::Point b{};
                if (!parse_point(coords.substr(0, gt), a)) continue;
                if (!parse_point(coords.substr(gt + 1), b)) continue;

                out << (first_gesture ? "" : ",")
                    << "\n  {\"name\":\"" << name << "\""
                    << ",\"from\":{\"x\":" << a.x << ",\"y\":" << a.y << "}"
                    << ",\"to\":{\"x\":" << b.x << ",\"y\":" << b.y << "}"
                    << ",\"steps\":" << steps
                    << ",\"mods\":" << static_cast<unsigned>(mods);
                first_gesture = false;

                spectr::editor_view::ViewCapture capture;
                capture.set(root.hit_test(a));
                auto* target = capture.live_in(root);
                // A miss is reported as a miss and the gesture is skipped. A
                // press delivered to nothing produces a perfectly well-formed
                // sample list in which nothing changes, which reads exactly
                // like a control that ignores the drag.
                out << ",\"hit\":" << (target == nullptr ? "false" : "true")
                    << ",\"hit_id\":\""
                    << (target == nullptr ? std::string{"<none>"} : target->id())
                    << "\",\"samples\":[";
                if (target == nullptr) {
                    out << "]}";
                    continue;
                }
                emit_sample("pre", a);
                spectr::editor_view::deliver_mouse_down(root, target, a, mods, 1);
                out << ",";
                emit_sample("down", a);
                for (int i = 1; i <= steps; ++i) {
                    const float t = static_cast<float>(i)
                                  / static_cast<float>(steps);
                    const spectr::editor_view::Point pt{a.x + (b.x - a.x) * t,
                                               a.y + (b.y - a.y) * t};
                    auto* live = capture.live_in(root);
                    if (live == nullptr) break;
                    spectr::editor_view::deliver_mouse_drag(root, live, pt, mods, 1);
                    out << ",";
                    emit_sample("move", pt);
                }
                if (auto* live = capture.live_in(root)) {
                    spectr::editor_view::MouseUpHost up_host;
                    spectr::editor_view::deliver_mouse_up(root, live, b, mods, 1, up_host);
                }
                out << ",";
                emit_sample("up", b);
                // A gesture SEQUENCE needs the runtime to settle between its
                // members, for two independent reasons. The editor's press
                // handler reads `selection` out of a React closure, so a
                // marquee's `setSelection` reaches the NEXT press only after a
                // commit re-binds the handler. And the field these samples
                // read is published through a queue, so the last sample of a
                // gesture is read before its own commit lands. Settling and
                // then taking one more sample makes the post-gesture reading
                // authoritative instead of one frame stale.
                settle_native_runtime_(gesture_probe_settle_frames);
                out << ",";
                emit_sample("settled", b);
                out << "]}";
            }
            out << "\n ]}\n";
            std::ofstream file(gesture_out);
            file << out.str();
            gesture_probe_done_ = true;
        }
    }

    // ── Band-menu scenario runner (standalone) ──────────────────────────
    //
    // The band context menu could not be driven by ANY existing harness in
    // this repo: the gesture probe above is single-tick and left-button only,
    // so it can neither open the menu (that needs a context press) nor wait
    // the frames a React commit and a relayout take. Every gate over this menu
    // therefore drove it by CSS selector, which never consults `hit_test` --
    // and a selector happily "presses" a row no pointer can reach, which is
    // exactly this menu's failure mode.
    //
    // This runs one step per `SPECTR_MENU_SCENARIO_DELAY` ticks in the real
    // shipping standalone, and after every step records what a human could
    // see and what the DSP actually got: whether the menu is mounted, the
    // container's rect, every row's painted rect and whether a press at that
    // rect's centre resolves inside that same row, plus the band field, the
    // edit-mode parameter and the viewport.
    //
    // Steps (semicolon-separated, `name=kind[:arg]`):
    //   rpress:x,y     a context press -- the call the platform host makes on
    //                  a right-click, which is the only way this menu opens
    //   press:x,y      a left click at root coordinates (down then up)
    //   row:LABEL      a left click at the painted centre of the row whose
    //                  label ENDS WITH LABEL, resolved from the live tree at
    //                  that moment. The honest driver: it is where the words
    //                  the user is reading actually are.
    //   key:SPEC       a KEY PRESS, delivered to script the way the macOS
    //                  standalone delivers one: `[mod+]*key`, e.g. `escape`
    //                  or `cmd+z`. This is NOT the `escape` step below. That
    //                  one calls `route_escape_to_active_overlay` directly,
    //                  so it exercises the native overlay slot and NOTHING
    //                  in JS -- an editor whose own key handling is dead
    //                  passes it. This step calls
    //                  `script_events::dispatch_global_key`, which is the
    //                  first thing `window_host_mac.mm`'s `keyDown:` does
    //                  (and, for a Command chord, what its
    //                  `performKeyEquivalent:` does), and is the only route
    //                  by which a key reaches the document's own listeners.
    //                  It deliberately does not then run the native Escape
    //                  policy, so a dismissal it observes is the document's.
    //   fkey:SPEC      the same key through the macOS host's WHOLE order:
    //                  -performKeyEquivalent: (focused view, then root hook)
    //                  before -keyDown: (inspector, root hook, navigation
    //                  claim, script, overlay Escape, focused view). The
    //                  result names the stage that took it and the focused
    //                  view at the end.
    //   escape         the host's own Escape route for an active overlay
    //   outside:x,y    the host's own outside-press route
    //   param:ID=V     a host parameter write (arrangement, never a verdict).
    //                  NOTE: parameters the processor applies on the audio
    //                  thread (band gain/mute, band count) do NOT land in a
    //                  headless run -- no audio device means `process()` never
    //                  runs. The step still records "written", so use `drag`
    //                  to arrange a level and read `n_visible` before trusting
    //                  a layout change.
    //   resize:w,h     a host window resize, through `on_view_resized`
    //   psel:SELECTOR  a left click at the painted centre of the element a
    //                  CSS selector names, measured from the live layout
    //   fpsel:SELECTOR as psel, but input focus moves to the pressed view
    //                  first, as the macOS host's -mouseDown: does
    //   hsel:SELECTOR  a pointer move there (-mouseMoved:)
    //   wsel:SELECTOR|DY|N  N wheel steps of DY (Pulp's sign: positive scrolls
    //                  down) at the centre of the element a selector names
    //   exists:SELECTOR  whether the selector matches anything (a reading)
    //   lenprobe       the Freeze LENGTH control and the processor's length
    //   shot:PATH      a Skia raster of the editor, written to PATH
    //   wait           nothing at all -- the ambient control
    //
    // An unrecognised verb records `unknown-step` and changes nothing. A
    // scenario that emits one is measuring less than it claims, so
    // `tools/menu_scenario_check.py` refuses to report a verdict when any
    // step comes back that way.
    if (settings_fixture_scrolled_ && !menu_scenario_done_
        && native_editor_root_ != nullptr) {
        const auto* spec = SPECTR_TEST_ENV("SPECTR_MENU_SCENARIO");
        const auto* out_path = SPECTR_TEST_ENV("SPECTR_MENU_SCENARIO_OUT");
        if (spec != nullptr && *spec != '\0'
            && out_path != nullptr && *out_path != '\0') {
            if (menu_scenario_steps_.empty()) {
                std::string_view rest{spec};
                while (!rest.empty()) {
                    const auto semi = rest.find(';');
                    const auto one = rest.substr(0, semi);
                    if (semi == std::string_view::npos) rest = {};
                    else rest.remove_prefix(semi + 1);
                    if (!one.empty()) menu_scenario_steps_.emplace_back(one);
                }
                menu_scenario_json_ = "{\"schema\":\"spectr-menu-scenario-v1\","
                                      "\"steps\":[";
                if (const auto* delay = SPECTR_TEST_ENV("SPECTR_MENU_SCENARIO_DELAY"))
                    menu_scenario_delay_ = std::max(1, std::atoi(delay));
            }
            if (++menu_scenario_tick_ >= menu_scenario_delay_) {
                menu_scenario_tick_ = 0;
                auto& root = *native_editor_root_;
                const std::string step = menu_scenario_steps_[menu_scenario_index_];
                const auto eq = step.find('=');
                const std::string name = eq == std::string::npos
                    ? step : step.substr(0, eq);
                const std::string body = eq == std::string::npos
                    ? std::string{} : step.substr(eq + 1);
                const auto colon = body.find(':');
                const std::string kind = colon == std::string::npos
                    ? body : body.substr(0, colon);
                const std::string arg = colon == std::string::npos
                    ? std::string{} : body.substr(colon + 1);

                const auto point_of = [](const std::string& text,
                                         spectr::editor_view::Point& pt) {
                    const auto comma = text.find(',');
                    if (comma == std::string::npos) return false;
                    pt.x = std::strtof(text.substr(0, comma).c_str(), nullptr);
                    pt.y = std::strtof(text.substr(comma + 1).c_str(), nullptr);
                    return true;
                };
                // The platform host's OWN press sequence, in its order
                // (window_host_mac.mm -mouseDown:/-mouseUp:), because any
                // shortcut here measures the shortcut. Two parts of it are
                // load-bearing and easy to omit:
                //
                //   * a press inside the active overlay is routed by
                //     route_press_to_active_overlay and delivered with
                //     bubble=FALSE, so it never reaches the ancestors the
                //     overlay is mounted inside. A driver that skips this and
                //     hit-tests directly bubbles the press into the spectrum
                //     surface underneath and measures a defect the host does
                //     not have.
                //   * the CLICK is fired by mouseUp's MouseUpHost::fire_click.
                //     With a default-constructed host nothing fires, every row
                //     reads inert, and the run looks like a product failure.
                // `host_focus`: also transfer input focus to the pressed view
                // before delivering the press, as the macOS window host's
                // -mouseDown: does (prepareDragTarget). The `f*` verbs set it.
                bool host_focus = false;
                const auto click_at = [&root, &host_focus](spectr::editor_view::Point pt) {
                    spectr::editor_view::ViewCapture capture;
                    std::string route = "hit-test";
                    bool bubble = true;
                    const auto overlay_press =
                        spectr::editor_view::route_press_to_active_overlay(root, pt);
                    if (overlay_press.routing
                        == spectr::editor_view::OverlayPressRouting::routed) {
                        capture.set(overlay_press.target);
                        bubble = false;
                        route = "overlay-routed";
                    } else if (overlay_press.consume_press) {
                        return std::string{"dismiss-consumed-press"};
                    } else {
                        capture.set(root.hit_test(pt));
                    }
                    if (host_focus) {
                        auto* candidate = capture.live_in(root);
                        if (candidate == nullptr
                            || !spectr::editor_view::transfer_input_focus(root, candidate))
                            return route + ":focus-refused";
                    }
                    auto* target = capture.live_in(root);
                    if (target == nullptr) return route + ":no-target";
                    if (!spectr::editor_view::deliver_mouse_down(root, target, pt, 0, 1,
                                                       bubble))
                        capture.reset();
                    auto* live = capture.live_in(root);
                    if (live == nullptr) return route + ":unmounted-on-down";
                    std::string clicked{"<none>"};
                    spectr::editor_view::MouseUpHost up_host;
                    up_host.fire_click =
                        [&clicked](const std::function<void()>& handler,
                                   const std::string& id, std::uint16_t) {
                            clicked = id.empty() ? std::string{"<anon>"} : id;
                            if (handler) handler();
                        };
                    spectr::editor_view::deliver_mouse_up(root, live, pt, 0, 1, up_host);
                    return route + ":click=" + clicked;
                };

                std::string action = kind;
                std::string detail;
                float press_x = -1.0f, press_y = -1.0f;
                bool attributable = false;
                if (kind == "rpress") {
                    spectr::editor_view::Point pt{};
                    if (point_of(arg, pt)) {
                        const auto res = spectr::editor_view::route_context_press(root, pt);
                        press_x = pt.x; press_y = pt.y;
                        detail = res.handled ? "handled" : "not-handled";
                    } else detail = "bad-arg";
                } else if (kind == "press") {
                    spectr::editor_view::Point pt{};
                    if (point_of(arg, pt)) {
                        press_x = pt.x; press_y = pt.y;
                        detail = click_at(pt);
                    } else detail = "bad-arg";
                } else if (kind == "row") {
                    int number = -1;
                    auto* scope = spectr_menu_probe::menu_container(root, number);
                    if (scope == nullptr) detail = "menu-absent";
                    else {
                        auto aim = spectr_menu_probe::aim_row(*scope, arg);
                        // A row scrolled out of a clipping viewport (the
                        // Modulation submenu's target list) is wheeled into
                        // view first, the way a user reaches it.
                        for (int turn = 0; turn < 40 && aim.found && aim.row != nullptr;
                             ++turn) {
                            float wx = 0.0f, wy = 0.0f, dy = 0.0f;
                            if (spectr_menu_probe::clipping_ancestor(
                                    *aim.row, aim.cx, aim.cy, wx, wy, dy) == nullptr)
                                break;
                            spectr::editor_view::deliver_mouse_wheel(root, {wx, wy}, 0.0f, dy, {});
                            root.layout_children();
                            aim = spectr_menu_probe::aim_row(*scope, arg);
                        }
                        if (!aim.found || aim.row == nullptr) detail = "row-absent";
                        else if (aim.w <= 0.0f || aim.h <= 0.0f) detail = "zero-area";
                        else {
                            press_x = aim.cx; press_y = aim.cy;
                            auto* hit = root.hit_test(
                                spectr::editor_view::Point{aim.cx, aim.cy});
                            attributable =
                                spectr_menu_probe::nearest_clickable(hit) == aim.row;
                            detail = click_at(
                                spectr::editor_view::Point{aim.cx, aim.cy});
                        }
                    }
                } else if (kind == "hroot" || kind == "proot") {
                    // A row of the BAND menu by its painted label, whatever
                    // overlay is on top: hover it (-mouseMoved:) or press it
                    // through the host's own overlay routing.
                    int number = -1;
                    if (spectr_menu_probe::menu_container(root, number) == nullptr
                        || spectr_menu_probe::menu_band_scope == nullptr)
                        detail = "menu-absent";
                    else {
                        const auto aim = spectr_menu_probe::aim_row(
                            *spectr_menu_probe::menu_band_scope, arg);
                        if (!aim.found || aim.row == nullptr) detail = "row-absent";
                        else {
                            press_x = aim.cx; press_y = aim.cy;
                            if (kind == "hroot") {
                                spectr::editor_view::deliver_hover_move(root, {aim.cx, aim.cy});
                                detail = "hovered";
                            } else {
                                detail = click_at(spectr::editor_view::Point{aim.cx, aim.cy});
                            }
                        }
                    }
                } else if (kind == "hover" || kind == "hrow") {
                    // Pointer movement with no button down -- the host's
                    // -mouseMoved: path -- aimed at a point or at a row by its
                    // painted label, like `row`.
                    spectr::editor_view::Point pt{};
                    bool aimed = false;
                    if (kind == "hover") {
                        aimed = point_of(arg, pt);
                        if (!aimed) detail = "bad-arg";
                    } else {
                        int number = -1;
                        auto* scope = spectr_menu_probe::menu_container(root, number);
                        if (scope == nullptr) detail = "menu-absent";
                        else {
                            const auto aim = spectr_menu_probe::aim_row(*scope, arg);
                            if (!aim.found || aim.row == nullptr) detail = "row-absent";
                            else { pt = {aim.cx, aim.cy}; aimed = true; }
                        }
                    }
                    if (aimed) {
                        press_x = pt.x; press_y = pt.y;
                        spectr::editor_view::deliver_hover_move(root, pt);
                        detail = "hovered";
                    }
                } else if (kind == "key" || kind == "pkey" || kind == "fkey") {
                    // Same spec grammar as the SPECTR_KEY fixture above.
                    // `key` replays the standalone window's -keyDown: order;
                    // `pkey` replays the embedded plugin editor's, which is the
                    // one that decides whether a DAW receives the key.
                    std::string spec = arg;
                    uint16_t key_mods = 0;
                    bool bad_mod = false;
                    for (;;) {
                        const auto plus = spec.find('+');
                        if (plus == std::string::npos || plus + 1 >= spec.size())
                            break;
                        const std::string mod = spec.substr(0, plus);
                        if (mod == "cmd")        key_mods |= spectr::editor_view::kModCmd;
                        else if (mod == "meta")  key_mods |= spectr::editor_view::kModMeta;
                        else if (mod == "ctrl")  key_mods |= spectr::editor_view::kModCtrl;
                        else if (mod == "alt")   key_mods |= spectr::editor_view::kModAlt;
                        else if (mod == "shift") key_mods |= spectr::editor_view::kModShift;
                        else { bad_mod = true; break; }
                        spec.erase(0, plus + 1);
                    }
                    spectr::editor_view::KeyCode code = spectr::editor_view::KeyCode::unknown;
                    if (spec == "escape") code = spectr::editor_view::KeyCode::escape;
                    else if (spec == "enter") code = spectr::editor_view::KeyCode::enter;
                    else if (spec == "tab") code = spectr::editor_view::KeyCode::tab;
                    else if (spec == "up") code = spectr::editor_view::KeyCode::up;
                    else if (spec == "down") code = spectr::editor_view::KeyCode::down;
                    else if (spec == "left") code = spectr::editor_view::KeyCode::left;
                    else if (spec == "right") code = spectr::editor_view::KeyCode::right;
                    else if (spec == "home") code = spectr::editor_view::KeyCode::home;
                    else if (spec == "end") code = spectr::editor_view::KeyCode::end_;
                    else if (spec == "backspace") code = spectr::editor_view::KeyCode::backspace;
                    else if (spec == "delete") code = spectr::editor_view::KeyCode::delete_;
                    else if (spec == "minus") code = static_cast<spectr::editor_view::KeyCode>('-');
                    else if (spec.size() == 1) {
                        char c = spec[0];
                        if (c >= 'A' && c <= 'Z')
                            c = static_cast<char>(c - 'A' + 'a');
                        code = static_cast<spectr::editor_view::KeyCode>(c);
                    }
                    if (bad_mod || code == spectr::editor_view::KeyCode::unknown) {
                        detail = "bad-arg";
                    } else if (kind == "fkey") {
                        // The WHOLE AppKit order for one key press in the
                        // macOS standalone, not just -keyDown:'s tail.
                        // NSApplication offers every key down to
                        // -performKeyEquivalent: first, whose FIRST stage is
                        // the focused view's own on_key_event; only when
                        // that and the root hook decline does -keyDown: run
                        // (inspector hook, root hook, navigation claim,
                        // script fan-out, overlay Escape, focused view).
                        // `key` starts at the root hook, so a focused view
                        // that swallows a key is invisible to it.
                        spectr::editor_view::KeyEvent down;
                        down.key = code;
                        down.modifiers = key_mods;
                        down.is_down = true;
                        std::string stage;
                        if (auto* fv = spectr::editor_view::focused_input_under_root(root);
                            fv != nullptr && fv->on_key_event(down)) {
                            stage = "pke-focused";
                        } else if (root.on_global_key && root.on_global_key(down)) {
                            stage = "pke-root";
                        } else if (spectr::editor_view::View::call_inspector_key_hook(down)) {
                            stage = "inspector";
                        } else if (root.on_global_key && root.on_global_key(down)) {
                            stage = "root";
                        } else if (root.accepts_navigation_input()
                                   && root.on_navigation_key
                                   && root.on_navigation_key(down)) {
                            stage = "navigation";
                        } else {
                            spectr::editor_view::script_events::dispatch_global_key(
                                static_cast<int>(code), key_mods, /*is_down=*/true);
                            stage = "script";
                            if (code == spectr::editor_view::KeyCode::escape
                                && spectr::editor_view::route_escape_to_active_overlay(
                                       root, key_mods, false)
                                       != spectr::editor_view::OverlayEscapeResult::none) {
                                stage = "script+overlay";
                            } else if (auto* fv2 =
                                           spectr::editor_view::focused_input_under_root(root)) {
                                stage += fv2->on_key_event(down) ? "+focused" : "";
                            }
                        }
                        const auto* fv_now = spectr::editor_view::focused_input_under_root(root);
                        detail = stage + "|focused="
                            + (fv_now ? (fv_now->id().empty() ? std::string{"<anon>"}
                                                              : fv_now->id())
                                      : std::string{"<none>"});
                    } else if (kind == "pkey") {
                        // PluginViewHost -keyDown: -- route_plugin_key, then
                        // the root-scoped script delivery, and whatever
                        // neither consumed is handed to the host. A key the
                        // editor wrongly keeps is a key the DAW never sees.
                        spectr::editor_view::PluginKeyOffer offer;
                        offer.key.key = code;
                        offer.key.modifiers = key_mods;
                        offer.key.is_down = true;
                        offer.is_function_key = true;
                        const auto disposition =
                            spectr::editor_view::route_plugin_key(root, offer);
                        if (disposition
                            != spectr::editor_view::PluginKeyDisposition::forward_to_host) {
                            detail = "plugin-consumed";
                        } else if (spectr::editor_view::script_events::dispatch_key_for_root(
                                       root, static_cast<int>(code), key_mods,
                                       /*is_down=*/true)) {
                            detail = "script-consumed";
                        } else {
                            detail = "forward-to-host";
                        }
                    } else {
                        // The macOS standalone's order, not a convenient one.
                        // `performKeyEquivalent:` offers the chord to the
                        // root hook FIRST and, when that claims it, returns
                        // without any script fan-out -- so a chord the native
                        // CommandRegistry owns never reaches the document's
                        // own keydown listener at all. Reproducing that order
                        // is the whole point: it is what decides which half
                        // of a key path is answering.
                        spectr::editor_view::KeyEvent down;
                        down.key = code;
                        down.modifiers = key_mods;
                        down.is_down = true;
                        //
                        // After the root hook, -keyDown: offers the key to a
                        // root that holds a bounded navigation claim (an open
                        // popup Pulp owns), then fans it out to script, then
                        // routes Escape to the overlay stack. The stage that
                        // answered is named; "script" means no native stage
                        // took the key.
                        const bool root_claimed =
                            root.on_global_key && root.on_global_key(down);
                        bool navigation_claimed = false;
                        bool overlay_escaped = false;
                        if (!root_claimed && root.accepts_navigation_input()
                            && root.on_navigation_key)
                            navigation_claimed = root.on_navigation_key(down);
                        if (!root_claimed && !navigation_claimed) {
                            spectr::editor_view::script_events::dispatch_global_key(
                                static_cast<int>(code), key_mods,
                                /*is_down=*/true);
                            if (code == spectr::editor_view::KeyCode::escape)
                                overlay_escaped =
                                    spectr::editor_view::route_escape_to_active_overlay(
                                        root, key_mods, false)
                                    != spectr::editor_view::OverlayEscapeResult::none;
                        }
                        detail = root_claimed ? "root"
                            : navigation_claimed ? "navigation"
                            : overlay_escaped ? "script+overlay"
                            : "script";
                    }
                } else if (kind == "escape") {
                    const auto res =
                        spectr::editor_view::route_escape_to_active_overlay(root);
                    detail = res == spectr::editor_view::OverlayEscapeResult::overlay
                        ? "overlay"
                        : (res == spectr::editor_view::OverlayEscapeResult::none
                               ? "none" : "modal");
                } else if (kind == "outside") {
                    spectr::editor_view::Point pt{};
                    if (point_of(arg, pt)) {
                        press_x = pt.x; press_y = pt.y;
                        const auto res =
                            spectr::editor_view::route_press_to_active_overlay(root, pt);
                        detail = res.routing
                                     == spectr::editor_view::OverlayPressRouting::dismissed
                            ? "dismissed" : "not-dismissed";
                    } else detail = "bad-arg";
                } else if (kind == "param") {
                    const auto assign = arg.find('=');
                    if (assign != std::string::npos && param_store_ != nullptr) {
                        param_store_->set_value(
                            static_cast<pulp::state::ParamID>(
                                std::atoi(arg.substr(0, assign).c_str())),
                            static_cast<float>(
                                std::atof(arg.substr(assign + 1).c_str())));
                        detail = "written";
                    } else detail = "bad-arg";
                } else if (kind == "drag") {
                    // A real band drag, delivered through the same verbs the
                    // host runs. This is the ONLY way to arrange a band level
                    // here: a host-parameter write reaches the field through
                    // apply_parameters on the AUDIO thread, and a headless
                    // run opens no audio device, so process() never runs and
                    // the write is invisible. Arranging through the editor is
                    // also the more faithful arrangement.
                    // An optional leading "cmd+" holds Command for the whole
                    // gesture, which is how a marquee selection is drawn.
                    std::uint16_t drag_mods = 0;
                    std::string drag_arg = arg;
                    // A trailing "!hold" leaves the button down, so later
                    // steps run mid-gesture; a `release` step lets go.
                    bool drag_hold = false;
                    if (drag_arg.size() > 5
                        && drag_arg.compare(drag_arg.size() - 5, 5, "!hold") == 0) {
                        drag_hold = true;
                        drag_arg.resize(drag_arg.size() - 5);
                    }
                    if (drag_arg.rfind("cmd+", 0) == 0) {
                        drag_mods = spectr::editor_view::kModCmd;
                        drag_arg = drag_arg.substr(4);
                    }
                    const auto gt = drag_arg.find('>');
                    int dsteps = 16;
                    std::string coords = drag_arg;
                    if (const auto at = coords.find('@'); at != std::string::npos) {
                        dsteps = std::max(1, std::atoi(coords.substr(at + 1).c_str()));
                        coords = coords.substr(0, at);
                    }
                    spectr::editor_view::Point a{}, b{};
                    const auto gt2 = coords.find('>');
                    if (gt == std::string::npos || !point_of(coords.substr(0, gt2), a)
                        || !point_of(coords.substr(gt2 + 1), b)) {
                        detail = "bad-arg";
                    } else {
                        spectr::editor_view::ViewCapture capture;
                        capture.set(root.hit_test(a));
                        auto* target = capture.live_in(root);
                        if (target == nullptr) detail = "no-target";
                        else {
                            spectr::editor_view::deliver_mouse_down(root, target, a, drag_mods, 1);
                            for (int i = 1; i <= dsteps; ++i) {
                                const float t = static_cast<float>(i)
                                              / static_cast<float>(dsteps);
                                auto* live = capture.live_in(root);
                                if (live == nullptr) break;
                                spectr::editor_view::deliver_mouse_drag(
                                    root, live,
                                    spectr::editor_view::Point{a.x + (b.x - a.x) * t,
                                                      a.y + (b.y - a.y) * t},
                                    drag_mods, 1);
                            }
                            if (drag_hold) {
                                scenario_held_point_ = b;
                                scenario_held_mods_ = drag_mods;
                                scenario_drag_held_ = true;
                                detail = "held";
                            } else {
                                if (auto* live = capture.live_in(root)) {
                                    spectr::editor_view::MouseUpHost up_host;
                                    spectr::editor_view::deliver_mouse_up(root, live, b, drag_mods, 1,
                                                                 up_host);
                                }
                                detail = "dragged";
                            }
                        }
                    }
                } else if (kind == "release") {
                    // Ends a `drag:...!hold` gesture where it was left.
                    if (!scenario_drag_held_) detail = "not-held";
                    else {
                        scenario_drag_held_ = false;
                        if (auto* target = root.hit_test(scenario_held_point_)) {
                            spectr::editor_view::MouseUpHost up_host;
                            spectr::editor_view::deliver_mouse_up(root, target, scenario_held_point_,
                                                         scenario_held_mods_, 1, up_host);
                            detail = "released";
                        } else detail = "no-target";
                    }
                } else if (kind == "wheel") {
                    // The real zoom gesture, through the host's own wheel verb.
                    // arg is "x,y,dy[,count]".
                    float wx = 0.0f, wy = 0.0f, dy = 0.0f;
                    int count = 1;
                    {
                        std::vector<std::string> parts;
                        std::string cur;
                        for (char c : arg) {
                            if (c == ',') { parts.push_back(cur); cur.clear(); }
                            else cur.push_back(c);
                        }
                        parts.push_back(cur);
                        if (parts.size() >= 3) {
                            wx = std::strtof(parts[0].c_str(), nullptr);
                            wy = std::strtof(parts[1].c_str(), nullptr);
                            dy = std::strtof(parts[2].c_str(), nullptr);
                            if (parts.size() >= 4)
                                count = std::max(1, std::atoi(parts[3].c_str()));
                            spectr::editor_view::WheelHost wheel_host;
                            for (int i = 0; i < count; ++i)
                                spectr::editor_view::deliver_mouse_wheel(
                                    root, {wx, wy}, 0.0f, dy, wheel_host);
                            detail = "wheeled";
                        } else detail = "bad-arg";
                    }
                } else if (kind == "wheel2") {
                    // A two-axis wheel, as a trackpad delivers one: most
                    // two-finger scrolls carry some horizontal component.
                    // arg is "x,y,dx,dy[,count]".
                    std::vector<float> v;
                    std::string cur;
                    for (char c : arg + ",") {
                        if (c == ',') { v.push_back(std::strtof(cur.c_str(), nullptr)); cur.clear(); }
                        else cur.push_back(c);
                    }
                    if (v.size() >= 4) {
                        const int count = v.size() >= 5 ? std::max(1, static_cast<int>(v[4])) : 1;
                        spectr::editor_view::WheelHost wheel_host;
                        for (int i = 0; i < count; ++i)
                            spectr::editor_view::deliver_mouse_wheel(
                                root, {v[0], v[1]}, v[2], v[3], wheel_host);
                        press_x = v[0]; press_y = v[1];
                        detail = "wheeled";
                    } else detail = "bad-arg";
                } else if (kind == "slider") {
                    // `slider:<Label>@<fraction>`: a press at `fraction` of
                    // the track in the menu row whose label paints <Label>.
                    // The row is [label, track, value]; the track is found
                    // from the label's row, never from fixed coordinates.
                    const auto at = arg.rfind('@');
                    int number = -1;
                    auto* scope = spectr_menu_probe::menu_container(root, number);
                    if (at == std::string::npos) detail = "bad-arg";
                    else if (scope == nullptr) detail = "menu-absent";
                    else {
                        const auto* label = spectr_menu_probe::find_label_if(
                            *scope, spectr_menu_probe::ends_with, arg.substr(0, at));
                        // Walk up from the label to the first node holding the
                        // three parts, rather than assuming how deep the span
                        // that paints the label sits.
                        const spectr::editor_view::View* row_view = label;
                        while (row_view != nullptr && row_view->child_count() < 3)
                            row_view = row_view->parent();
                        if (row_view == nullptr || row_view == scope) detail = "row-absent";
                        else {
                            const auto* track = row_view->child_at(1);
                            float tx = 0.0f, ty = 0.0f;
                            spectr_menu_probe::root_origin_of(*track, tx, ty);
                            const float f = std::clamp(std::strtof(arg.c_str() + at + 1, nullptr), 0.0f, 1.0f);
                            const spectr::editor_view::Point pt{tx + track->bounds().width * f,
                                                       ty + track->bounds().height * 0.5f};
                            press_x = pt.x; press_y = pt.y;
                            detail = click_at(pt);
                        }
                    }
                } else if (kind == "modframe" || kind == "modstop") {
                    // A modulation frame through the real native->JS message
                    // the audio owner's publication path sends, with every
                    // visible band at `arg` dB. Drives the editor's animation
                    // without an audio device, which a screenshot launch has
                    // none of.
                    const auto visible = visible_count(layout());
                    auto gains = choc::value::createEmptyArray();
                    auto muted = choc::value::createEmptyArray();
                    // `wave<phase>` sends a sine across the bands instead of
                    // one level, so a look can be judged on shaped motion.
                    const bool wave = arg.rfind("wave", 0) == 0;
                    const double db = kind == "modframe" && !wave
                        ? std::strtod(arg.c_str(), nullptr) : 0.0;
                    const double phase = wave ? std::strtod(arg.c_str() + 4, nullptr) : 0.0;
                    for (std::size_t band = 0; band < visible; ++band) {
                        const double value = wave
                            ? 10.0 * std::sin(6.283185307179586 * (static_cast<double>(band)
                                  / static_cast<double>(visible)) + phase)
                            : db;
                        gains.addArrayElement(kind == "modframe" ? value : 0.0);
                        muted.addArrayElement(false);
                    }
                    auto payload = choc::value::createObject("SpectrModulationFrame");
                    payload.addMember("active", kind == "modframe");
                    payload.addMember("sequence",
                                      static_cast<std::int64_t>(++scenario_mod_sequence_));
                    payload.addMember("n_visible", static_cast<std::int32_t>(visible));
                    payload.addMember("gain_db", gains);
                    payload.addMember("muted", muted);
                    try {
                        native_scripted_ui_->bridge()->dispatch_native_message(
                            "__spectrPublishNativeMessage", "modulation_frame", payload,
                            "spectr-modulation-frame", "spectr-native-modulation-frame");
                        detail = "dispatched";
                    } catch (const std::exception&) { detail = "rejected"; }
                } else if (kind == "wsel") {
                    // A wheel over the element a selector names, through the
                    // host's wheel route, aimed like psel.
                    const auto bar1 = arg.find('|');
                    const auto bar2 = bar1 == std::string::npos ? bar1 : arg.find('|', bar1 + 1);
                    spectr::editor_view::Point pt{};
                    bool aimed = false;
                    if (bar2 != std::string::npos) {
                        try {
                            native_scripted_ui_->bridge()->load_script(
                                "(() => { const n = document.querySelector(\"" + spectr_menu_probe::json_escape(arg.substr(0, bar1)) + "\""
                                + "); const r = n && n.getBoundingClientRect ? "
                                  "n.getBoundingClientRect() : null; throw new Error('PULPVALUE:' "
                                  "+ (r && r.width > 0 && r.height > 0 ? (r.left + r.width / 2) + ',' "
                                  "+ (r.top + r.height / 2) : 'none')); })();",
                                "spectr-scenario-wheel-aim");
                        } catch (const std::exception& e) {
                            const std::string msg = e.what();
                            const auto at = msg.find("PULPVALUE:");
                            if (at != std::string::npos) {
                                const auto value = msg.substr(
                                    at + 10, msg.find_first_of("\n\"", at + 10) - (at + 10));
                                aimed = value != "none" && point_of(value, pt);
                            }
                        }
                    }
                    if (bar2 == std::string::npos) detail = "bad-arg";
                    else if (!aimed) detail = "selector-absent";
                    else {
                        const float dy = std::strtof(arg.substr(bar1 + 1, bar2 - bar1 - 1).c_str(), nullptr);
                        const int count = std::max(1, std::atoi(arg.substr(bar2 + 1).c_str()));
                        spectr::editor_view::WheelHost wheel_host;
                        for (int i = 0; i < count; ++i)
                            spectr::editor_view::deliver_mouse_wheel(root, pt, 0.0f, dy, wheel_host);
                        press_x = pt.x; press_y = pt.y;
                        detail = "wheeled";
                    }
                } else if (kind == "psel" || kind == "hsel" || kind == "fpsel") {
                    // A left click (psel) or a pointer move (hsel) at the
                    // painted centre of the element a CSS selector names,
                    // measured from the live layout at that moment -- the
                    // place a person would aim -- and then delivered through
                    // the host's own press or hover route like `press`.
                    spectr::editor_view::Point pt{};
                    bool aimed = false;
                    try {
                        native_scripted_ui_->bridge()->load_script(
                            "(() => { const n = document.querySelector(\"" + spectr_menu_probe::json_escape(arg) + "\""
                            + "); const r = n && n.getBoundingClientRect ? "
                              "n.getBoundingClientRect() : null; throw new Error('PULPVALUE:' "
                              "+ (r && r.width > 0 && r.height > 0 ? (r.left + r.width / 2) + ',' "
                              "+ (r.top + r.height / 2) : 'none')); })();",
                            "spectr-scenario-selector-aim");
                    } catch (const std::exception& e) {
                        const std::string msg = e.what();
                        const auto at = msg.find("PULPVALUE:");
                        if (at != std::string::npos) {
                            const auto value = msg.substr(
                                at + 10, msg.find_first_of("\n\"", at + 10) - (at + 10));
                            aimed = value != "none" && point_of(value, pt);
                        }
                    }
                    if (!aimed) detail = "selector-absent";
                    else {
                        press_x = pt.x; press_y = pt.y;
                        auto* hit = root.hit_test(pt);
                        attributable = hit != nullptr;
                        if (kind == "psel") detail = click_at(pt);
                        else if (kind == "fpsel") {
                            host_focus = true;
                            detail = click_at(pt);
                            host_focus = false;
                        }
                        else { spectr::editor_view::deliver_hover_move(root, pt); detail = "hovered"; }
                    }
                } else if (kind == "exists") {
                    // Whether a selector matches anything now (a reading).
                    try {
                        native_scripted_ui_->bridge()->load_script(
                            "(() => { throw new Error('PULPVALUE:' + (document.querySelector(\""
                            + spectr_menu_probe::json_escape(arg)
                            + "\") ? 'present' : 'absent')); })();",
                            "spectr-scenario-exists");
                        detail = "no-value";
                    } catch (const std::exception& e) {
                        const std::string msg = e.what();
                        const auto at = msg.find("PULPVALUE:");
                        detail = at == std::string::npos ? "probe-error"
                            : msg.substr(at + 10, msg.find_first_of("\n\"", at + 10) - (at + 10));
                    }
                } else if (kind == "lenprobe") {
                    // The Freeze LENGTH control as a person sees it, and the
                    // length the processor holds: the collapsed label, the
                    // menu's rows (* checked, ^ the highlight), the editor's
                    // fields and focus, the Fraction list's checked and
                    // highlighted rows.
                    try {
                        native_scripted_ui_->bridge()->load_script(
                            "(() => { const q = (s) => document.querySelector(s);"
                            " const all = (s) => Array.from(document.querySelectorAll(s));"
                            " const mark = (n, id) => n.getAttribute(id)"
                            "   + (n.getAttribute('aria-selected') === 'true' ? '*' : '')"
                            "   + (n.getAttribute('data-pulp-popup-active') === 'true' ? '^' : '');"
                            " const len = q('[data-spectr-freeze-length]');"
                            " const menu = q('[data-spectr-menu-root=\"length\"] [data-spectr-menu-options]');"
                            " const ed = q('[data-spectr-length-editor]');"
                            " const fr = q('[data-spectr-length-fraction-options]');"
                            " throw new Error('PULPVALUE:' + encodeURIComponent(JSON.stringify({"
                            "  label: len && len.getAttribute('data-spectr-freeze-length-label'),"
                            "  menu: menu ? all('[data-spectr-menu-root=\"length\"] [data-spectr-length-option]')"
                            "    .map((n) => mark(n, 'data-spectr-length-option')) : null,"
                            "  editor: !!ed,"
                            "  focus: ed ? ed.getAttribute('data-spectr-length-focus') : null,"
                            "  bars: ed ? q('[data-spectr-length-bars]').getAttribute('data-spectr-length-bars') : null,"
                            "  fraction: ed ? q('[data-spectr-length-fraction]').getAttribute('data-spectr-length-fraction') : null,"
                            "  valid: ed ? q('[data-spectr-length-preview]').getAttribute('data-spectr-length-valid') : null,"
                            "  message: ed ? q('[data-spectr-length-preview]').getAttribute('data-spectr-length-message') : null,"
                            "  fractions: fr ? all('[data-spectr-length-fraction-option]')"
                            "    .map((n) => mark(n, 'data-spectr-length-fraction-option'))"
                            "    .filter((t) => /[*^]$/.test(t)) : null }))); })();",
                            "spectr-scenario-length-probe");
                        detail = "no-value";
                    } catch (const std::exception& e) {
                        const std::string msg = e.what();
                        const auto at = msg.find("PULPVALUE:");
                        detail = at == std::string::npos ? "probe-error"
                            : msg.substr(at + 10, msg.find_first_of("\n\"", at + 10) - (at + 10));
                    }
                    detail += "|processor=" + length_label(freeze_length());
                } else if (kind == "shot") {
                    // A Skia raster of the editor as it stands, to the path
                    // given (the screenshot backend the GPU compositor matches).
                    const auto box = root.bounds();
                    detail = spectr::editor_view::render_to_file(
                                 root, static_cast<int>(box.width),
                                 static_cast<int>(box.height), arg, 2.0f,
                                 spectr::editor_view::ScreenshotBackend::skia)
                        ? "written" : "not-written";
                } else if (kind == "rgprobe") {
                    // The editor's PAINTED band heights (normalised, four
                    // from band `arg`, default 0), read back through a throw
                    // -- load_script returns nothing, so the value rides the
                    // exception text.
                    const int first_band = std::max(0, std::atoi(arg.c_str()));
                    try {
                        native_scripted_ui_->bridge()->load_script(
                            "(() => { const s = globalThis.__spectrTestHooks && "
                            "globalThis.__spectrTestHooks.renderState ? "
                            "globalThis.__spectrTestHooks.renderState() : null; "
                            "throw new Error('PULPVALUE:' + (s ? s.gains.slice("
                            + std::to_string(first_band) + ", " + std::to_string(first_band + 4)
                            + ").map((v) => "
                            "Number.isFinite(v) ? v.toFixed(4) : String(v)).join('|') : 'none')); })();",
                            "spectr-scenario-render-probe");
                        detail = "no-value";
                    } catch (const std::exception& e) {
                        const std::string msg = e.what();
                        const auto at = msg.find("PULPVALUE:");
                        detail = at == std::string::npos ? "probe-error"
                            : "rg=" + msg.substr(at + 10, msg.find_first_of("\n\"", at + 10) - (at + 10));
                    }
                } else if (kind == "neutral") {
                    // Arrangement primitive: every band back to 0 dB and
                    // unmuted, through the host parameters. Never a verdict.
                    if (param_store_ != nullptr) {
                        for (std::size_t i = 0; i < kMaxBands; ++i) {
                            param_store_->set_value(band_gain_param_id(i), 0.0f);
                            param_store_->set_value(band_mute_param_id(i), 0.0f);
                        }
                        detail = "neutralised";
                    } else detail = "no-store";
                } else if (kind == "resize") {
                    // A host window resize, through the same entry point the
                    // platform host calls -- `on_view_resized` -- so the whole
                    // tree re-solves exactly as it does when a person drags the
                    // window corner. arg is "w,h".
                    //
                    // The scenario has emitted this verb since the reopen
                    // sequence was written, to answer the other half of the
                    // field report ("i can't tell if it's fixed after resizing
                    // explicitly or not"). Nothing implemented it, so both
                    // steps recorded `unknown-step`, the window never moved,
                    // and the two reopens after them measured the unresized
                    // window while reading as though a resize had happened.
                    spectr::editor_view::Point size{};
                    if (point_of(arg, size) && size.x > 0.0f && size.y > 0.0f) {
                        // BOTH axes, before and after. "resized" on its own is a
                        // claim about the CALL, and the two outcomes a reader
                        // has to tell apart look identical from the verb name:
                        // a resize that never arrived, and a resize the pinned
                        // design viewport deliberately absorbs.
                        //
                        // It is the second one here. Under the pin the HOST
                        // owns the scale and `on_view_resized` holds the root
                        // at the authored box at every host size, so the host
                        // figure moves and the root figure does not. That is
                        // why these two steps cannot answer "is the menu
                        // repaired by resizing" -- under a pin the menu's
                        // design-space geometry is resize-invariant by
                        // construction, so there is nothing for a resize to
                        // repair or to break.
                        const auto before = root.bounds();
                        const auto host_before_w = native_host_width_;
                        const auto host_before_h = native_host_height_;
                        resize_native_editor_(root,
                                        static_cast<std::uint32_t>(size.x),
                                        static_cast<std::uint32_t>(size.y));
                        const auto after = root.bounds();
                        std::ostringstream note;
                        note << "resized host " << host_before_w << "x"
                             << host_before_h << "->" << native_host_width_
                             << "x" << native_host_height_ << " root "
                             << before.width << "x" << before.height << "->"
                             << after.width << "x" << after.height;
                        detail = note.str();
                    } else detail = "bad-arg";
                } else if (kind == "wait" || kind.empty()) {
                    detail = "ambient";
                } else {
                    detail = "unknown-step";
                }

                // ── the reading ──
                int band_number = -1;
                auto* scope = spectr_menu_probe::menu_container(root, band_number);
                const auto snap = processing_state_snapshot();
                const auto n = visible_count(snap.layout);
                std::ostringstream js;
                js << (menu_scenario_index_ ? ",\n  " : "\n  ")
                   << "{\"step\":\"" << spectr_menu_probe::json_escape(name)
                   << "\",\"kind\":\"" << spectr_menu_probe::json_escape(kind)
                   << "\",\"arg\":\"" << spectr_menu_probe::json_escape(arg)
                   << "\",\"result\":\"" << spectr_menu_probe::json_escape(detail)
                   << "\",\"press\":[" << press_x << "," << press_y << "]"
                   << ",\"attributable\":" << (attributable ? "true" : "false")
                   << ",\"menu_mounted\":" << (scope != nullptr ? "true" : "false")
                   << ",\"menu_band\":" << band_number
                   << ",\"menu_scope_depth\":"
                   << spectr_menu_probe::menu_scope_depth;
                if (scope != nullptr) {
                    float mx = 0.0f, my = 0.0f;
                    spectr_menu_probe::root_origin_of(*scope, mx, my);
                    js << ",\"menu_rect\":[" << mx << "," << my << ","
                       << scope->bounds().width << "," << scope->bounds().height
                       << "],\"menu_children\":" << scope->child_count()
                       << ",\"rows\":[";
                    bool first_row = true;
                    std::vector<spectr::editor_view::View*> seen;
                    std::function<void(spectr::editor_view::View&)> walk =
                        [&](spectr::editor_view::View& v) {
                            if (!v.visible()) return;
                            if (const auto* label =
                                    dynamic_cast<const spectr::editor_view::Label*>(&v);
                                label != nullptr && !label->text().empty()) {
                                float lx = 0.0f, ly = 0.0f;
                                spectr_menu_probe::root_origin_of(v, lx, ly);
                                const auto box = v.bounds();
                                auto* own = spectr_menu_probe::nearest_clickable(
                                    const_cast<spectr::editor_view::View*>(&v));
                                bool self = false;
                                std::string covered_by;
                                if (own != nullptr && box.width > 0.0f
                                    && box.height > 0.0f) {
                                    auto* hit = root.hit_test(spectr::editor_view::Point{
                                        lx + box.width * 0.5f,
                                        ly + box.height * 0.5f});
                                    auto* winner =
                                        spectr_menu_probe::nearest_clickable(hit);
                                    self = winner == own;
                                    // NAME what wins the row's own centre. A
                                    // bare `owns_own_centre:false` says a row
                                    // is unreachable but not what is over it,
                                    // and guessing that from y-bands has
                                    // already produced two wrong theories.
                                    if (!self) {
                                        const auto* who =
                                            winner == nullptr ? nullptr
                                            : spectr_menu_probe::find_label_if(
                                                  *winner,
                                                  [](const std::string& t,
                                                     const std::string&) {
                                                      return !t.empty();
                                                  },
                                                  std::string{}, true);
                                        covered_by = winner == nullptr
                                            ? "<nothing-clickable>"
                                            : (who == nullptr ? "<unlabelled>"
                                                              : who->text());
                                    }
                                }
                                // Scrolled out of a clipping ancestor (the
                                // Modulation submenu's target viewport): not
                                // painted, so not a row a press can aim at
                                // at this scroll position.
                                bool clipped = false;
                                for (auto* a = v.parent(); a != nullptr && !clipped;
                                     a = a->parent()) {
                                    if (a->overflow() == spectr::editor_view::View::Overflow::visible)
                                        continue;
                                    float ax = 0.0f, ay = 0.0f;
                                    spectr_menu_probe::root_origin_of(*a, ax, ay);
                                    const float cx = lx + box.width * 0.5f;
                                    const float cy = ly + box.height * 0.5f;
                                    clipped = cx < ax || cy < ay
                                        || cx > ax + a->bounds().width
                                        || cy > ay + a->bounds().height;
                                    if (a == scope) break;
                                }
                                js << (first_row ? "" : ",")
                                   << "{\"label\":\""
                                   << spectr_menu_probe::json_escape(label->text())
                                   << "\",\"rect\":[" << lx << "," << ly << ","
                                   << box.width << "," << box.height << "]"
                                   << ",\"pressable\":" << (own != nullptr && own->enabled()
                                                              ? "true" : "false")
                                   << ",\"owns_own_centre\":"
                                   << (self ? "true" : "false")
                                   << ",\"clipped\":" << (clipped ? "true" : "false")
                                   // The row's painted fill: a keyboard or
                                   // hover cursor is only real if it shows.
                                   << ",\"bg\":\""
                                   << (own != nullptr && own->has_background_color()
                                           ? std::to_string(own->background_color().a)
                                           : std::string{})
                                   << "\""
                                   << ",\"covered_by\":\""
                                   << spectr_menu_probe::json_escape(covered_by)
                                   << "\"}";
                                first_row = false;
                            }
                            for (std::size_t i = 0; i < v.child_count(); ++i)
                                walk(*v.child_at(i));
                        };
                    walk(*scope);
                    js << "]";
                }
                // With no audio device (the screenshot launch), nothing runs
                // the parameter-sync worker that process() spawns, so an LFO
                // lane written through `param_set` never reaches
                // ModulationSettings and the reading below would measure the
                // missing audio thread. Run the worker's own apply step
                // instead. Gated on the same switch native_main.cpp reads to
                // keep audio in a screenshot launch: with it set the real
                // worker runs, and this must not race it. (Being prepared is
                // not the signal -- the standalone prepares without a device.)
                if (const auto* keep = SPECTR_TEST_ENV("SPECTR_SCREENSHOT_KEEPS_AUDIO");
                    keep == nullptr || std::string_view{keep} != "1")
                    (void)apply_surface_params(/*apply_morph=*/true);
                {
                    // Where the Settings scroller sits, if one is open: a
                    // vertical panel must never have moved sideways.
                    std::vector<spectr::editor_view::ScrollView*> scrollers;
                    collect_settings_scroll_views(root, scrollers);
                    if (!scrollers.empty()) {
                        auto* sv = scrollers.front();
                        js << ",\"settings_scroll\":[" << sv->scroll_x() << ","
                           << sv->scroll_y() << ","
                           << (sv->content_size().width - sv->bounds().width) << ","
                           << (sv->content_size().height - sv->bounds().height) << ","
                           << (sv->wants_wheel_scroll() ? 1 : 0) << ","
                           << scrollers.size() << "]";
                    {
                        // Any view under Settings that can move sideways.
                        js << ",\"settings_hscroll\":[";
                        bool first = true;
                        std::function<void(spectr::editor_view::View&)> walk_h =
                            [&](spectr::editor_view::View& v) {
                                if (v.max_scroll_offset_x() > 0.0f || v.scroll_offset_x() != 0.0f) {
                                    js << (first ? "" : ",") << "[\""
                                       << spectr_menu_probe::json_escape(v.id()) << "\","
                                       << v.scroll_offset_x() << "," << v.max_scroll_offset_x()
                                       << "," << v.scroll_offset_y() << "," << v.max_scroll_offset_y() << "]";
                                    first = false;
                                }
                                for (std::size_t i = 0; i < v.child_count(); ++i)
                                    walk_h(*v.child_at(i));
                            };
                        walk_h(*sv);
                        js << "]";
                    }
                    if (press_x >= 0.0f) {
                        auto* hit = root.hit_test(spectr::editor_view::Point{press_x, press_y});
                        bool under = false;
                        for (auto* a = hit; a; a = a->parent()) if (a == sv) under = true;
                        float ox = 0.0f, oy = 0.0f;
                        spectr_menu_probe::root_origin_of(*sv, ox, oy);
                        js << ",\"wheel_probe\":[\"" << (hit ? spectr_menu_probe::json_escape(hit->id()) : std::string("<none>"))
                           << "\"," << (under ? 1 : 0) << "," << ox << "," << oy << ","
                           << sv->bounds().width << "," << sv->bounds().height << "]";
                    }
                    }
                }
                const auto modulation = modulation_settings();
                js << ",\"lfo1_enabled\":" << (modulation.enabled ? "true" : "false")
                   << ",\"lfo2_enabled\":" << (modulation.lfo2_enabled ? "true" : "false")
                   << ",\"lfo1_depth\":" << modulation.depth
                   // LFO 1's Bank target Depth: the first Depth row of the
                   // band menu's target list (there is no LFO-level Depth).
                   << ",\"lfo1_bank_depth\":" << modulation.routes[0][0].amount
                   << ",\"lfo1_rate\":" << modulation.beats_per_cycle
                   << ",\"lfo1_shape\":" << static_cast<int>(modulation.shape)
                   << ",\"lfo_target\":" << static_cast<int>(modulation.target)
                   << ",\"lfo_target_mask\":" << static_cast<int>(resolve_modulation_target_mask(modulation))
                   << ",\"n_visible\":" << n
                   << ",\"edit_mode\":"
                   << (param_store_ != nullptr
                           ? param_store_->get_value(kParamEditMode) : -1.0f)
                   << ",\"min_hz\":" << snap.viewport.min_hz
                   << ",\"max_hz\":" << snap.viewport.max_hz
                   << ",\"gain_db\":[";
                for (std::uint32_t i = 0; i < n; ++i)
                    js << (i ? "," : "") << snap.field.bands[i].gain_db;
                js << "],\"undo_depth\":" << editor_authority().undo_depth()
                   << ",\"redo_depth\":" << editor_authority().redo_depth()
                   << ",\"macros\":[";
                for (std::size_t m = 0; m < kMacroCount; ++m) {
                    js << (m ? "," : "") << "[";
                    const auto members = macro_members(m);
                    bool first = true;
                    for (std::uint32_t i = 0; i < n; ++i) {
                        if (!members.test(i)) continue;
                        js << (first ? "" : ",") << i;
                        first = false;
                    }
                    js << "]";
                }
                js << "],\"muted\":[";
                for (std::uint32_t i = 0; i < n; ++i)
                    js << (i ? "," : "")
                       << (snap.field.bands[i].muted ? "true" : "false");
                js << "]}";
                menu_scenario_json_ += js.str();

                if (++menu_scenario_index_ >= menu_scenario_steps_.size()) {
                    menu_scenario_json_ += "\n ]}\n";
                    std::ofstream file(out_path);
                    file << menu_scenario_json_;
                    file.close();
                    menu_scenario_done_ = true;
                    pulp::runtime::log_info(
                        "Spectr: band-menu scenario complete ({} steps) -> {}",
                        menu_scenario_steps_.size(), out_path);
                }
            }
        }
    }

    // Diagnostic readback of the previous paint's native per-view timers.
    // Kept separate from a timed trace: file I/O is not part of its workload.
    if (const auto* path = SPECTR_TEST_ENV("SPECTR_PAINT_COST_DUMP");
        path && native_editor_root_) {
        auto rows = choc::value::createEmptyArray();
        const auto visit = [&](const auto& self, const spectr::editor_view::View& view,
                               int depth, bool ancestors_visible) -> void {
            auto row = choc::value::createObject("");
            row.addMember("id", view.id());
            row.addMember("depth", depth);
            row.addMember("visible", view.visible() && ancestors_visible);
            row.addMember("parent", view.parent() ? view.parent()->id() : "");
            row.addMember("opacity", view.opacity());
            row.addMember("background", view.has_background_color());
            row.addMember("blend", static_cast<int>(view.mix_blend_mode()));
            row.addMember("backdrop_blur", view.backdrop_blur());
            row.addMember("shadow_count", static_cast<int>(view.box_shadows().size()));
            if (const auto* widget = dynamic_cast<const spectr::editor_view::CanvasWidget*>(&view)) {
                row.addMember("canvas_commands", static_cast<int>(widget->command_count()));
                row.addMember("canvas_isolation", widget->needs_backdrop_isolation());
            }
            // Timers belong to the last paint of this node. A hidden node can
            // retain an old sample, so consumers must filter visible ancestry.
            auto gradients = choc::value::createEmptyArray();
            for (const auto& gradient : view.background_gradient_layers()) {
                auto layer = choc::value::createObject("");
                layer.addMember("type", gradient.type);
                layer.addMember("stops", static_cast<int>(gradient.colors.size()));
                gradients.addArrayElement(layer);
            }
            row.addMember("gradients", gradients);
            row.addMember("self_ns", static_cast<std::int64_t>(view.last_paint_self_ns()));
            row.addMember("total_ns", static_cast<std::int64_t>(view.last_paint_with_children_ns()));
            row.addMember("w", static_cast<double>(view.bounds().width));
            row.addMember("h", static_cast<double>(view.bounds().height));
            rows.addArrayElement(row);
            for (const auto* child : view.sorted_children_by_z_index())
                self(self, *child, depth + 1, ancestors_visible && view.visible());
        };
        visit(visit, *native_editor_root_, 0, true);
        std::ofstream out(path);
        out << choc::json::toString(rows);
    }

    // Dump the laid-out tree from the SAME process that produces the
    // screenshot, and rewrite it every tick so the final file is the one
    // nearest the shutter. Latching it wrote the tree at the FIRST settled
    // frame while the PNG lands ~100 frames later, which reopens the very
    // seam this was meant to close: the picture and the measurement then
    // describe different instants.
    if (settings_fixture_scrolled_) {
        if (const auto* dump = SPECTR_TEST_ENV("SPECTR_LAYOUT_DUMP");
            dump != nullptr && native_editor_root_ != nullptr) {
            spectr::editor_view::LayoutTreeSnapshotOptions options;
            options.surface = "standalone";
            options.viewport_width = native_editor_root_->bounds().width;
            options.viewport_height = native_editor_root_->bounds().height;
            std::ofstream out(dump);
            out << spectr::editor_view::dump_layout_tree(*native_editor_root_, options);
            out.close();
            // dump_layout_tree emits pre-order nodes with no depth, and a
            // consumer that infers ancestry from rect containment gets it
            // WRONG for any node that escapes its parent's bounds -- which is
            // every scrolled row. Without this sidecar a chip scrolled far
            // below a clipping modal resolves to no clipping ancestor at all
            // and reads as on-screen.
            std::vector<int> depths;
            collect_depths(*native_editor_root_, 0, depths);
            std::string depth_path{dump};
            const auto suffix = depth_path.rfind(".layout.json");
            depth_path = suffix == std::string::npos
                ? depth_path + ".depths.json"
                : depth_path.substr(0, suffix) + ".depths.json";
            std::ofstream depth_out(depth_path);
            depth_out << '[';
            for (std::size_t i = 0; i < depths.size(); ++i)
                depth_out << (i ? "," : "") << depths[i];
            depth_out << "]\n";
        }
    }


#if defined(SPECTR_ENABLE_PERF_FIXTURES)
    // Test-only: forces an extra host-automation projection every tick to
    // stress the live-state dispatch path under load. Gated by
    // SPECTR_ENABLE_PERF_FIXTURES (CMakeLists.txt, default OFF) so this
    // getenv check -- and the SPECTR_AUTOMATION_PERF_FIXTURE literal itself
    // -- do not exist in a shipping binary.
    const bool automation_perf_fixture = [] {
        const auto* value = SPECTR_TEST_ENV("SPECTR_AUTOMATION_PERF_FIXTURE");
        return value != nullptr && std::string_view{value} == "1";
    }();
#else
    constexpr bool automation_perf_fixture = false;
#endif
    const auto host_revision = host_automation_revision();
    const auto projection_revision = automation_perf_fixture
        ? native_host_automation_revision_ + 1
        : host_revision;
    if (automation_perf_fixture
        || host_revision != native_host_automation_revision_) {
        PULP_TRACE_SCOPE_NAMED("state", "spectr_host_automation_project");
        FieldSnapshot shown;
        const auto payload = [&] {
            PULP_TRACE_SCOPE_NAMED(
                "state", "spectr_host_automation_snapshot");
            return make_editor_live_state_payload(
                *this, projection_revision, &shown);
        }();
        try {
            {
                PULP_TRACE_SCOPE_NAMED(
                    "state", "spectr_host_automation_dispatch");
                native_scripted_ui_->bridge()->dispatch_native_message(
                    "__spectrPublishNativeMessage",
                    "processing_state_live",
                    payload,
                    "spectr-processing-state-live",
                    "spectr-native-host-automation-live");
            }
            native_host_automation_revision_ = projection_revision;
            editor_authority().note_editor_shown(shown, projection_revision);
        } catch (const std::exception& error) {
            pulp::runtime::log_error(
                "[Spectr native] host automation hydration rejected: {}",
                error.what());
        }
    }
    publish_modulation_frame_();
    publish_freeze_display_();
    publish_spectral_resolution_();

    // Audio arrives in host time, independently of the animation clock. A
    // long render frame can make HostFramePump report a nominal resume dt;
    // throttling capture draining with that dt then skips another whole slow
    // frame and can overflow the ring before the next poll. Drain on every
    // delivered frame; only UI publication below uses the display cadence.
    {
        PULP_TRACE_SCOPE_NAMED("state", "spectr_analyzer_drain");
        drain_analyzer();
    }

    const float tick_seconds = std::isfinite(dt) ? std::max(0.0f, dt) : 0.0f;
    native_analyzer_elapsed_ += tick_seconds;
    if (native_analyzer_elapsed_ < kPublishPeriodSeconds) return true;
    native_analyzer_elapsed_ = std::fmod(native_analyzer_elapsed_, kPublishPeriodSeconds);

    // ── Output level ────────────────────────────────────────────────────
    //
    // Published BEFORE the spectrum guard below on purpose. That guard drops
    // the tick when the analyzer sequence has not advanced, which is exactly
    // the silent/stopped case -- and a level readout that stops updating when
    // the signal stops is a readout that lies about the signal stopping.
    // This costs one triple-buffer read per tick and touches no audio thread.
    {
        const auto level = read_output_level();
        // Publish only a CHANGED reading. A meter that republishes an
        // unchanged one 30 times a second is another per-frame dispatch
        // into the page and another handler run for a number that did not
        // move -- the same cost the hover readout's 700ms throttle and the
        // zoom readout's live guard were both written to avoid. It is also
        // load bearing for the test fleet: an unconditional per-tick
        // publication perturbed settle timing enough to revert a native
        // bounds write, which turned `Spectr-preset-operations-negative-
        // control` from a working plant into a silent pass.
        //
        // Compared at the resolution the editor PRINTS (0.1 dB), so
        // dither-level movement below the last displayed digit is not a
        // change. The hold only rises, so a still signal publishes nothing.
        const auto quantised = std::isfinite(level.peak_db)
            ? std::round(level.peak_db * 10.0f)
            : std::numeric_limits<float>::lowest();
        const float auto_gain_db = std::round(level.auto_gain_db * 10.0f);
        const bool moved = quantised != native_output_level_peak_
            || level.over != native_output_level_over_
            || level.trim_db != native_output_level_trim_db_
            || level.intensity_percent != native_output_level_intensity_
            || level.mix_percent != native_output_level_mix_
            || static_cast<int>(level.auto_gain) != native_output_level_auto_gain_
            || auto_gain_db != native_output_level_auto_gain_db_;
        native_output_level_peak_ = quantised;
        native_output_level_over_ = level.over;
        native_output_level_trim_db_ = level.trim_db;
        native_output_level_intensity_ = level.intensity_percent;
        native_output_level_mix_ = level.mix_percent;
        native_output_level_auto_gain_ = static_cast<int>(level.auto_gain);
        native_output_level_auto_gain_db_ = auto_gain_db;

        // Only the publication is skipped, never the rest of the tick: the
        // analyzer frame below has its own cadence and its own guard.
        if (moved) {
            PULP_TRACE_SCOPE_NAMED("state", "spectr_output_meter_dispatch");
            try {
                native_scripted_ui_->bridge()->dispatch_native_message(
                    "__spectrPublishNativeMessage",
                    "output_meter",
                    make_output_meter_payload(level),
                    "spectr-output-meter",
                    "spectr-native-output-meter");
            } catch (const std::exception& error) {
                pulp::runtime::log_error(
                    "[Spectr native] output meter publication rejected: {}",
                    error.what());
            }
        }
    }

    const auto& spectrum = read_spectrum();
    PULP_TRACE_COUNTER("state", "spectr_analyzer_sequence", spectrum.sequence_number);
    PULP_TRACE_COUNTER("state", "spectr_analyzer_dropped_frames", spectrum.dropped_frames);
    PULP_TRACE_COUNTER("state", "spectr_analyzer_bins", spectrum.num_bins);
    if (!finite_spectrum(spectrum)
        || spectrum.sequence_number == native_analyzer_sequence_)
        return true;
    native_analyzer_sequence_ = spectrum.sequence_number;

    const auto nyquist = spectrum.sample_rate * 0.5f;
    const auto visible_min = std::clamp(viewport().min_hz, 1.0f, nyquist);
    const auto visible_max = std::min(viewport().max_hz, nyquist);
    const auto overview_min = 20.0f;
    const auto overview_max = std::min(20000.0f, nyquist);
    if (!(visible_max > visible_min) || !(overview_max > overview_min)) return true;
    const auto visible = analyzer_trace(spectrum, visible_min, visible_max,
                                        kVisibleAnalyzerPointCount);
    const auto overview = analyzer_trace(spectrum, overview_min, overview_max,
                                         kOverviewAnalyzerPointCount);
    {
        // Compare at 0.01 dB, far below a pixel of the analyzer's scale, so a
        // visible change always publishes and an unchanged frame never does.
        const auto q = [](float v) {
            return std::isfinite(v)
                ? static_cast<std::int32_t>(std::lround(v * 100.0f))
                : std::numeric_limits<std::int32_t>::min();
        };
        std::vector<std::int32_t> key;
        key.reserve(visible.size() + overview.size() + 6);
        key.push_back(static_cast<std::int32_t>(spectrum.epoch));
        key.push_back(q(spectrum.floor_db));
        key.push_back(q(visible_min));
        key.push_back(q(visible_max));
        key.push_back(q(overview_max));
        key.push_back(static_cast<std::int32_t>(spectrum.source_channels));
        for (const float v : visible) key.push_back(q(v));
        for (const float v : overview) key.push_back(q(v));
        if (key == native_analyzer_published_) return true;
        native_analyzer_published_ = std::move(key);
    }
    auto payload = choc::value::createObject("");
    payload.addMember("schema_version", static_cast<std::int32_t>(1));
    payload.addMember("epoch", static_cast<std::int64_t>(spectrum.epoch));
    payload.addMember("sequence_number",
                      static_cast<std::int64_t>(spectrum.sequence_number));
    payload.addMember("dropped_frames",
                      static_cast<std::int64_t>(spectrum.dropped_frames));
    payload.addMember("source_channels",
                      static_cast<std::int32_t>(spectrum.source_channels));
    payload.addMember("fft_size", static_cast<std::int32_t>(spectrum.fft_size));
    payload.addMember("sample_rate", static_cast<double>(spectrum.sample_rate));
    payload.addMember("floor_db", static_cast<double>(spectrum.floor_db));
    payload.addMember("ceiling_db", static_cast<double>(kAnalyzerCeilingDb));
    payload.addMember("visible",
                      analyzer_trace_value(visible_min, visible_max, visible));
    payload.addMember("overview",
                      analyzer_trace_value(overview_min, overview_max, overview));
    try {
        PULP_TRACE_SCOPE_NAMED("state", "spectr_analyzer_frame_dispatch");
        native_scripted_ui_->bridge()->dispatch_native_message(
            "__spectrPublishNativeMessage",
            "analyzer_frame",
            payload,
            "spectr-analyzer-frame",
            "spectr-native-analyzer");
    } catch (const std::exception& error) {
        pulp::runtime::log_error(
            "[Spectr native N1] analyzer publication rejected: {}", error.what());
    }
    return true;
}

void Spectr::detach_native_dispatch_() {
    if (!native_scripted_ui_) return;
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
    native_scripted_ui_->detach_native_message_handler("__spectrEditorDispatch");
#else
    native_editor_bridge_.detach_native_runtime(
        *native_scripted_ui_, "__spectrEditorDispatch");
#endif
}

void Spectr::close_native_editor_() {
    if constexpr (pulp::runtime::kTracingEnabled)
        spectr::editor_view::set_tracing_badge_visible(true);
    if (native_frame_subscription_ >= 0 && native_frame_clock_)
        native_frame_clock_->unsubscribe(native_frame_subscription_);
    native_frame_subscription_ = -1;
    native_frame_clock_ = nullptr;
    native_analyzer_elapsed_ = 0.0f;
    native_analyzer_sequence_ = 0;
    native_analyzer_published_.clear();
    // Forget the last published level, so reopening the editor republishes
    // rather than sitting at "--" until the reading happens to move.
    native_output_level_peak_ = std::numeric_limits<float>::max();
    native_output_level_over_ = false;
    native_output_level_trim_db_ = std::numeric_limits<float>::max();
    native_output_level_intensity_ = std::numeric_limits<float>::max();
    native_output_level_mix_ = std::numeric_limits<float>::max();
    native_output_level_auto_gain_ = -1;
    native_output_level_auto_gain_db_ = std::numeric_limits<float>::max();
    native_host_automation_revision_ = host_automation_revision();
    editor_authority().reset_transient_state();
#if defined(SPECTR_ENABLE_PERF_FIXTURES)
    // The gesture-perf fixture holds a raw View* into the tree being torn
    // down, and its tick counter would otherwise resume mid-gesture against a
    // freshly mounted editor. Both are dropped with the tree they belong to.
    gesture_perf_target_ = nullptr;
    gesture_perf_tick_ = -1;
    gesture_perf_done_ = false;
#endif
#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
    if (native_resize_grip_ && native_editor_root_)
        native_editor_root_->remove_child(native_resize_grip_);
    native_resize_grip_ = nullptr;
    native_host_width_ = 0;
    native_host_height_ = 0;
#endif
    native_editor_root_ = nullptr;
    detach_native_dispatch_();
    native_scripted_ui_.reset();
    // The package is shared by every editor in this process and is reused by
    // the next open (see package_path_for); forget it, do not delete it.
    native_package_path_.clear();
}

} // namespace spectr

#if defined(SPECTR_VELLUM_EDITOR_PACKAGE)
namespace spectr::vellum_editor {

RootView::RootView(pulp::vellum::EditorEnv& env, pulp::format::Processor& processor)
    : env_(env), processor_(static_cast<Spectr&>(processor)) {
    processor_.mount_native_editor_(*this, env_);
}

RootView::~RootView() {
    editor_closing();
}

pulp::format::ViewSize RootView::editor_view_size() const {
    return processor_.view_size();
}

bool RootView::editor_defers_presentation() const {
    // The Vellum editor session does not use Pulp's legacy ViewBridge.
    // Keep the same host override and first-frame test control.
    const char* order = std::getenv("PULP_EDITOR_OPEN");
    return !order || std::string_view(order) != "view-first";
}

bool RootView::editor_content_ready() const {
    const auto& session = processor_.native_scripted_ui_;
    return processor_.native_editor_root_ == this && session &&
           processor_.native_document_load_reported_ && session->bridge() &&
           !session->document_load_pending() && !processor_.native_session_failed_;
}

void RootView::editor_opened() {
    if (!processor_.native_editor_root_)
        processor_.mount_native_editor_(*this, env_);
    if (processor_.native_editor_root_ != this) return;
    if (auto* host = plugin_view_host(); host && processor_.native_scripted_ui_)
        processor_.native_scripted_ui_->attach_gpu_surface(host->gpu_surface());
    processor_.open_native_editor_(*this);
}

void RootView::editor_idle() {
    if (processor_.native_editor_root_ != this) return;
    if (auto* host = plugin_view_host()) {
        const auto size = host->get_size();
        if (size.width != processor_.native_host_width_ ||
            size.height != processor_.native_host_height_)
            processor_.resize_native_editor_(*this, size.width, size.height);
    }
    if (processor_.native_scripted_ui_) processor_.native_scripted_ui_->poll();
    processor_.retire_failed_native_session_();
}

::vellum::view::ScriptedEditorSession* RootView::editor_first_frame_session() {
    if (processor_.native_editor_root_ != this) return nullptr;
    return processor_.native_scripted_ui_.get();
}

void RootView::editor_closing() {
    if (processor_.native_editor_root_ == this) processor_.close_native_editor_();
}

} // namespace spectr::vellum_editor
#endif
