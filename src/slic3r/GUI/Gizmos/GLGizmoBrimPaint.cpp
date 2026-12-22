#include "GLGizmoBrimPaint.hpp"

#include "libslic3r/Color.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/Event.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/GUI_Utils.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosCommon.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Shortcuts.hpp"
#include "slic3r/Utils/UndoRedo.hpp"
#include "GLGizmoUtils.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <glad/gl.h>
#include <imgui.h>
#include <wx/busycursor.h>

namespace Slic3r::GUI {

GLGizmoBrimPaint::GLGizmoBrimPaint(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id)
    // Whole faces are what bounds the edges on the bed, so start with the fill tool.
    : GLGizmoPainterBase(parent, icon_filename, sprite_id), m_current_tool(ImGui::FillButtonIcon)
{
}

void GLGizmoBrimPaint::on_shutdown()
{
    m_parent.use_slope(false);
    m_parent.toggle_model_objects_visibility(true);
}

std::string GLGizmoBrimPaint::on_get_name() const
{
    return _u8L("Brim painting");
}

bool GLGizmoBrimPaint::on_init()
{
    m_desc["remove_all"]         = _L("Erase all");
    m_desc["tool_type"]          = _L("Tool type");
    m_desc["cursor_size"]        = _L("Brush size");
    m_desc["enforce"]            = _L("Enforce brim");
    m_desc["block"]              = _L("Block brim");
    m_desc["remove"]             = _L("Erase");
    m_desc["smart_fill_angle"]   = _L("Smart fill angle");
    m_desc["planar_fill_offset"] = _L("Plane offset");
    m_desc["hint"]               = _L("Paint the walls that touch the bed. Painting a bottom face sets all of its edges.");
    return true;
}

bool GLGizmoBrimPaint::on_tool_shortcut(Shortcut shortcut)
{
    switch (shortcut) {
    case Shortcut::PaintToolCircle:   m_current_tool = ImGui::CircleButtonIcon; break;
    case Shortcut::PaintToolSphere:   m_current_tool = ImGui::SphereButtonIcon; break;
    case Shortcut::PaintToolTriangle: m_current_tool = ImGui::TriangleButtonIcon; break;
    case Shortcut::PaintToolFill:     m_current_tool = ImGui::FillButtonIcon; break;
    default: return false;
    }
    unselect_fill();
    return true;
}

void GLGizmoBrimPaint::render_painter_gizmo()
{
    const Selection& selection = m_parent.get_selection();

    glsafe(::glEnable(GL_BLEND));
    glsafe(::glEnable(GL_DEPTH_TEST));

    render_triangles(selection);
    m_c->object_clipper()->render_cut();
    m_c->instances_hider()->render_cut();
    render_cursor();

    glsafe(::glDisable(GL_BLEND));
}

void GLGizmoBrimPaint::unselect_fill()
{
    for (auto& triangle_selector : m_triangle_selectors) {
        triangle_selector->seed_fill_unselect_all_triangles();
        triangle_selector->request_update_render_data();
    }
}

void GLGizmoBrimPaint::render_tooltip_button(float x, float y)
{
    std::vector<std::pair<wxString, wxString>> shortcuts{
        {_L("Left mouse button"), m_desc["enforce"]},
        {_L("Right mouse button"), m_desc["block"]},
        {GUI::shortkey_shift_prefix() + _L("Left mouse button"), m_desc["remove"]}};
    const wxString wheel = GUI::shortkey_ctrl_prefix() + _L("Mouse wheel");
    if (m_tool_type == ToolType::SMART_FILL)
        shortcuts.emplace_back(wheel, m_desc[m_fill_mode == FillMode::Planar ? "planar_fill_offset" : "smart_fill_angle"]);
    else if (m_cursor_type != TriangleSelector::POINTER)
        shortcuts.emplace_back(wheel, m_desc["cursor_size"]);

    GLGizmoUtils::render_tooltip_button(m_imgui, m_parent, shortcuts, x, y);
}

void GLGizmoBrimPaint::render_tool_buttons(float scale)
{
    static const std::array<wchar_t, 4> tool_ids{ImGui::CircleButtonIcon, ImGui::SphereButtonIcon, ImGui::TriangleButtonIcon,
                                                 ImGui::FillButtonIcon};
    static const std::array<wchar_t, 4> dark_icons{ImGui::CircleButtonDarkIcon, ImGui::SphereButtonDarkIcon,
                                                   ImGui::TriangleButtonDarkIcon, ImGui::FillButtonDarkIcon};
    // English, as the tools are named for automation; the tooltips translate them.
    static const std::array<const char*, 4> tool_names{L("Circle"), L("Sphere"), L("Triangle"), L("Fill")};

    const float empty_button_width = m_imgui->calc_button_size("").x;
    for (size_t i = 0; i < tool_ids.size(); ++i) {
        if (i != 0)
            ImGui::SameLine((empty_button_width + m_imgui->scaled(1.75f)) * i + m_imgui->scaled(1.5f));

        const bool   is_active = m_current_tool == tool_ids[i];
        const ImVec4 none(0.f, 0.f, 0.f, 0.f);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.f);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.f * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.f * scale, 4.f * scale));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 1.f, 1.f, 1.f)); // the icons carry their own colors
        ImGui::PushStyleColor(ImGuiCol_Button, is_active ? ImVec4(0.f, .59f, .53f, .25f) : none);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, is_active ? ImVec4(0.f, .59f, .53f, .25f) : ImVec4(.6f, .6f, .6f, .2f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, is_active ? ImVec4(0.f, .59f, .53f, .30f) : none);
        ImGui::PushStyleColor(ImGuiCol_Border, is_active ? ImGuiWrapper::COL_ORCA : none);
        ImGui::PushStyleColor(ImGuiCol_BorderActive, is_active ? ImGuiWrapper::COL_ORCA : none);
        const bool clicked = m_imgui->glyph_button(m_is_dark_mode ? dark_icons[i] : tool_ids[i], ImVec2(16.f * scale, 16.f * scale), tool_names[i]);
        ImGui::PopStyleColor(6);
        ImGui::PopStyleVar(3);

        if (clicked && !is_active) {
            m_current_tool = tool_ids[i];
            unselect_fill();
        }
        if (ImGui::IsItemHovered())
            m_imgui->tooltip(_(tool_names[i]), ImGui::GetFontSize() * 20.0f);
    }
}

void GLGizmoBrimPaint::on_render_input_window(float x, float y, float bottom_limit)
{
    ModelObject* mo = m_c->selection_info()->model_object();
    if (!mo)
        return;

    float scale = m_parent.get_scale();
#ifdef WIN32
    scale *= (float) get_dpi_for_window(wxGetApp().GetTopWindow()) / (float) DPI_DEFAULT;
#endif // WIN32

    y = std::min(y, bottom_limit - m_imgui->scaled(22.f));
#if BBS_TOOLBAR_ON_TOP
    GizmoImguiSetNextWIndowPos(x, y, ImGuiCond_Always, 0.0f, 0.0f);
#else
    GizmoImguiSetNextWIndowPos(x, y, ImGuiCond_Always, 1.0f, 0.0f);
#endif

    ImGuiWrapper::push_toolbar_style(m_parent.get_scale());
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f, 4.0f * m_parent.get_gizmos_manager().get_layout_scale()));

    GizmoImguiBegin(get_name(), ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar);

    const float space_size         = m_imgui->get_style_scaling() * 8;
    const float slider_icon_width  = m_imgui->get_slider_icon_size().x;
    const float sliders_width      = m_imgui->scaled(7.0f);
    const float drag_left_width    = ImGui::GetStyle().WindowPadding.x + sliders_width - space_size;
    const float sliders_left_width = std::max({m_imgui->calc_text_size(m_desc["cursor_size"]).x, m_imgui->calc_text_size(m_desc["smart_fill_angle"]).x,
                                               m_imgui->calc_text_size(m_desc["planar_fill_offset"]).x}) + m_imgui->scaled(1.5f);

    ImGui::AlignTextToFramePadding();
    m_imgui->text(m_desc["tool_type"]);
    render_tool_buttons(scale);
    ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.1f));

    if (m_current_tool == ImGui::FillButtonIcon) {
        m_cursor_type = TriangleSelector::CursorType::POINTER;
        m_tool_type   = ToolType::SMART_FILL;

        render_fill_mode_switch(scale);
        if (m_fill_mode == FillMode::Smart) {
            ImGui::AlignTextToFramePadding();
            m_imgui->text(m_desc["smart_fill_angle"]);
            const std::string format_str = std::string("%.f") + I18N::translate_utf8("°",
                                                                                     "Face angle threshold,"
                                                                                     "placed after the number with no whitespace in between.");
            ImGui::SameLine(sliders_left_width);
            ImGui::PushItemWidth(sliders_width);
            if (m_imgui->bbl_slider_float_style("##smart_fill_angle", &m_smart_fill_angle, SmartFillAngleMin, SmartFillAngleMax, format_str.data(), 1.0f, true))
                unselect_fill();
            ImGui::SameLine(drag_left_width + sliders_left_width);
            ImGui::PushItemWidth(1.5f * slider_icon_width);
            ImGui::BBLDragFloat("##smart_fill_angle_input", &m_smart_fill_angle, 0.05f, 0.0f, 0.0f, "%.2f");
        } else if (m_fill_mode == FillMode::Planar)
            render_planar_fill_options(m_desc["planar_fill_offset"], sliders_left_width, drag_left_width, sliders_width, slider_icon_width);
    } else {
        m_tool_type = ToolType::BRUSH;
        if (m_current_tool == ImGui::TriangleButtonIcon)
            m_cursor_type = TriangleSelector::CursorType::POINTER;
        else {
            m_cursor_type = m_current_tool == ImGui::CircleButtonIcon ? TriangleSelector::CursorType::CIRCLE : TriangleSelector::CursorType::SPHERE;

            ImGui::AlignTextToFramePadding();
            m_imgui->text(m_desc["cursor_size"]);
            ImGui::SameLine(sliders_left_width);
            ImGui::PushItemWidth(sliders_width);
            m_imgui->bbl_slider_float_style("##cursor_radius", &m_cursor_radius, CursorRadiusMin, CursorRadiusMax, "%.2f", 1.0f, true);
            ImGui::SameLine(drag_left_width + sliders_left_width);
            ImGui::PushItemWidth(1.5f * slider_icon_width);
            ImGui::BBLDragFloat("##cursor_radius_input", &m_cursor_radius, 0.05f, 0.0f, 0.0f, "%.2f");
        }
        render_ortho_switch(scale);
    }

    ImGui::Separator();
    m_imgui->text_wrapped(m_desc["hint"], sliders_left_width + sliders_width + 2.f * slider_icon_width);
    ImGui::Separator();

    render_tooltip_button(x, y);

    ImGui::SameLine();
    m_imgui->disabled_begin(!mo->is_brim_painted());
    if (m_imgui->button(m_desc["remove_all"])) {
        Plater::TakeSnapshot snapshot(wxGetApp().plater(), _u8L("Reset selection"), UndoRedo::SnapshotType::GizmoAction);
        for (auto& triangle_selector : m_triangle_selectors) {
            triangle_selector->reset();
            triangle_selector->request_update_render_data(true);
        }
        update_model_object();
        m_parent.set_as_dirty();
    }
    m_imgui->disabled_end();

    ImGui::SameLine();
    GLGizmoUtils::begin_right_aligned_buttons({_L("Done")});
    if (m_imgui->button(_L("Done")))
        m_parent.reset_all_gizmos();

    ImGui::PopStyleVar(1); // ImGuiStyleVar_FramePadding
    GizmoImguiEnd();
    ImGuiWrapper::pop_toolbar_style();
}

void GLGizmoBrimPaint::update_model_object()
{
    bool         updated = false;
    ModelObject* mo      = m_c->selection_info()->model_object();
    int          idx     = -1;
    for (ModelVolume* mv : mo->volumes)
        if (mv->is_model_part())
            updated |= mv->brim_facets.set(*m_triangle_selectors[++idx]);

    if (updated) {
        const ModelObjectPtrs& mos = wxGetApp().model().objects;
        wxGetApp().obj_list()->update_info_items(std::find(mos.begin(), mos.end(), mo) - mos.begin());

        m_parent.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    }
}

void GLGizmoBrimPaint::update_from_model_object(bool first_update)
{
    wxBusyCursor wait;

    const std::vector<ColorRGBA> ebt_colors{GLVolume::NEUTRAL_COLOR, TriangleSelectorGUI::enforcers_color, TriangleSelectorGUI::blockers_color};
    m_triangle_selectors.clear();
    for (const ModelVolume* mv : m_c->selection_info()->model_object()->volumes) {
        if (!mv->is_model_part())
            continue;
        m_triangle_selectors.emplace_back(std::make_unique<TriangleSelectorPatch>(mv->mesh(), ebt_colors));
        // Reset of TriangleSelector is done inside its constructor, so deserialize() does not need to do it again.
        // Enforcers and blockers are the only states: a higher one in the file is reset to NONE.
        m_triangle_selectors.back()->deserialize(mv->brim_facets.get_data(), false, EnforcerBlockerType::BLOCKER);
        m_triangle_selectors.back()->request_update_render_data();
    }
}

wxString GLGizmoBrimPaint::handle_snapshot_action_name(bool shift_down, GLGizmoPainterBase::Button button_down) const
{
    if (shift_down)
        return _L("Erase brim painting");
    return button_down == Button::Left ? _L("Enforce brim") : _L("Block brim");
}

} // namespace Slic3r::GUI
