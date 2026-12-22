#pragma once

#include <pulp/format/editor_host.hpp>
#include <vellum/view/view.hpp>

namespace pulp::vellum { struct EditorEnv; }
namespace vellum::view { class ScriptedEditorSession; }

namespace spectr {
class Spectr;

namespace vellum_editor {

class RootView final : public ::vellum::view::View {
public:
    RootView(pulp::vellum::EditorEnv&, pulp::format::Processor&);
    ~RootView() override;

    pulp::format::ViewSize editor_view_size() const;
    bool editor_defers_presentation() const;
    bool editor_content_ready() const;
    void editor_opened();
    void editor_idle();
    void editor_closing();
    // The document session the Pulp editor settles before the frame after the
    // open (pulp::vellum::Editor's first-frame settle); null when this root
    // holds no document.
    ::vellum::view::ScriptedEditorSession* editor_first_frame_session();

private:
    pulp::vellum::EditorEnv& env_;
    Spectr& processor_;
};

} // namespace vellum_editor
} // namespace spectr
