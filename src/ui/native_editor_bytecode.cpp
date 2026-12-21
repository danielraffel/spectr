#include "spectr_js_bytecode_data.hpp"

#include <vellum/view/js_engine.hpp>

namespace spectr {

// Hand the build-time bytecode of the editor's scripts to the script engine.
// The engine accepts a blob only for the exact source (length and SHA-256) and
// engine build it was compiled from, so a script that changed since the build
// compiles as usual. Called from native_editor.cpp when the image loads, before
// any editor opens.
void register_embedded_editor_bytecode() {
    ::vellum::view::register_embedded_script_bytecode(
        spectr_bytecode::runtime_js_vjsbc, spectr_bytecode::runtime_js_vjsbc_size);
    ::vellum::view::register_embedded_script_bytecode(
        spectr_bytecode::design_js_vjsbc, spectr_bytecode::design_js_vjsbc_size);
    ::vellum::view::register_embedded_script_bytecode(
        spectr_bytecode::help_content_js_vjsbc, spectr_bytecode::help_content_js_vjsbc_size);
}

}  // namespace spectr
