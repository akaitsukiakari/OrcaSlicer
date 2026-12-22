#ifndef slic3r_GLGizmoBrimPaint_hpp_
#define slic3r_GLGizmoBrimPaint_hpp_

#include "GLGizmoPainterBase.hpp"

#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoBase.hpp"

#include <map>
#include <string>
#include <utility>
#include <vector>

#include <wx/string.h>

namespace Slic3r::GUI {

// Paints which edges of the first layer get a brim (enforcers) or none (blockers), whatever the brim type.
class GLGizmoBrimPaint : public GLGizmoPainterBase
{
public:
    GLGizmoBrimPaint(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id);

    void render_painter_gizmo() override;

    bool on_tool_shortcut(Shortcut shortcut) override;

protected:
    void        on_render_input_window(float x, float y, float bottom_limit) override;
    std::string on_get_name() const override;

    wxString handle_snapshot_action_name(bool shift_down, Button button_down) const override;

    std::string get_gizmo_entering_text() const override { return _u8L("Entering Brim painting"); }
    std::string get_gizmo_leaving_text() const override { return _u8L("Leaving Brim painting"); }
    std::string get_action_snapshot_name() const override { return _u8L("Brim painting editing"); }

private:
    bool on_init() override;

    void update_model_object() override;
    void update_from_model_object(bool first_update) override;

    void             on_opening() override {}
    void             on_shutdown() override;
    PainterGizmoType get_painter_type() const override { return PainterGizmoType::BRIM; }

    void render_tool_buttons(float scale);
    void render_tooltip_button(float x, float y);
    void unselect_fill();

    wchar_t m_current_tool = 0;

    // This map holds all translated description texts, so they can be easily referenced during layout calculations
    // etc. When language changes, GUI is recreated and this class constructed again, so the change takes effect.
    std::map<std::string, wxString> m_desc;
};

} // namespace Slic3r::GUI

#endif // slic3r_GLGizmoBrimPaint_hpp_
