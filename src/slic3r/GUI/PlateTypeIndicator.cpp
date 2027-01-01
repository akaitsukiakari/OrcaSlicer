#include "PlateTypeIndicator.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <string>
#include <vector>

#include <wx/bitmap.h>
#include <wx/brush.h>
#include <wx/checkbox.h>
#include <wx/colordlg.h>
#include <wx/colour.h>
#include <wx/dcmemory.h>
#include <wx/font.h>
#include <wx/pen.h>
#include <wx/sizer.h>
#include <wx/statbmp.h>
#include <wx/stattext.h>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "GLCanvas3D.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "GUI_Utils.hpp"
#include "I18N.hpp"
#include "PartPlate.hpp"
#include "Plater.hpp"
#include "format.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/DialogButtons.hpp"
#include "Widgets/Label.hpp"

namespace Slic3r { namespace GUI {

namespace {

bool is_plate_type(BedType type) { return type > btDefault && type < btCount; }

std::string color_key(BedType type) { return "plate_type_color_" + bed_type_to_gcode_string(type); }

// Read from the app config once; set_plate_type_color() keeps it in step. The bed reads it every frame.
std::array<ColorRGBA, btCount>& color_cache()
{
    static std::array<ColorRGBA, btCount> colors;
    static bool                           loaded = false;
    if (!loaded) {
        loaded = true;
        for (int i = btDefault + 1; i < btCount; ++i) {
            const BedType type = BedType(i);
            colors[i]          = plate_type_default_color(type);
            if (const AppConfig* config = wxGetApp().app_config; config != nullptr) {
                ColorRGBA saved;
                if (const std::string value = config->get(color_key(type)); !value.empty() && decode_color(value, saved))
                    colors[i] = saved;
            }
        }
    }
    return colors;
}

wxColour to_wx(const ColorRGBA& color)
{
    return wxColour((unsigned char) (color.r() * 255.f + .5f), (unsigned char) (color.g() * 255.f + .5f),
                    (unsigned char) (color.b() * 255.f + .5f));
}

// Dark text on a light color, white text on a dark one.
wxColour text_colour_on(const ColorRGBA& color)
{
    const float luminance = 0.299f * color.r() + 0.587f * color.g() + 0.114f * color.b();
    return luminance > 0.6f ? wxColour(0x26, 0x2E, 0x30) : *wxWHITE;
}

// A bitmap rather than a coloured panel, so the dark mode pass can't recolour it.
wxBitmap plate_type_band(wxWindow* window, BedType type, int width, int height)
{
    const ColorRGBA color = plate_type_color(type);
    wxBitmap        bmp(width, height);
    wxMemoryDC      dc(bmp);
    dc.SetBackground(wxBrush(window->GetBackgroundColour()));
    dc.Clear();
    dc.SetBrush(wxBrush(to_wx(color)));
    dc.SetPen(wxPen(to_wx(color)));
    dc.DrawRoundedRectangle(0, 0, width, height, window->FromDIP(6));
    dc.SetFont(Label::Head_20);
    dc.SetTextForeground(text_colour_on(color));
    dc.DrawLabel(plate_type_name(type), wxRect(0, 0, width, height), wxALIGN_CENTER);
    dc.SelectObject(wxNullBitmap);
    return bmp;
}

wxBitmap swatch_bitmap(wxWindow* window, const ColorRGBA& color)
{
    wxBitmap   bmp(window->FromDIP(36), window->FromDIP(20));
    wxMemoryDC dc(bmp);
    dc.SetBrush(wxBrush(to_wx(color)));
    dc.SetPen(wxPen(wxColour("#ACACAC")));
    dc.DrawRectangle(0, 0, bmp.GetWidth(), bmp.GetHeight());
    dc.SelectObject(wxNullBitmap);
    return bmp;
}

void redraw_canvases()
{
    Plater* plater = wxGetApp().plater();
    if (plater == nullptr)
        return;
    for (GLCanvas3D* canvas : {plater->get_view3D_canvas3D(), plater->get_preview_canvas3D()})
        if (canvas != nullptr) {
            canvas->set_as_dirty();
            canvas->request_extra_frame();
        }
}

// One plate type among the plates about to be printed.
struct PlateTypeUse
{
    BedType          type;
    std::vector<int> plates; // 1-based, as the plates are numbered on the bed
    int              temp_min = -1;
    int              temp_max = -1;
};

class PlateTypeConfirmDialog : public DPIDialog
{
public:
    PlateTypeConfirmDialog(wxWindow* parent, const std::vector<PlateTypeUse>& uses, bool several_plates)
        : DPIDialog(parent, wxID_ANY, _L("Check the build plate"), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
    {
        SetBackgroundColour(*wxWHITE);
        SetFont(Label::Body_14);
        auto* sizer = new wxBoxSizer(wxVERTICAL);

        auto* intro = new wxStaticText(this, wxID_ANY,
                                       uses.size() > 1 ? _L("These plates use different plate types. Make sure the right plate is on "
                                                            "the printer before each print.") :
                                                         _L("Make sure this plate is on the printer:"));
        intro->Wrap(FromDIP(420));
        sizer->Add(intro, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(16));

        for (const PlateTypeUse& use : uses) {
            auto* band = new wxStaticBitmap(this, wxID_ANY, plate_type_band(this, use.type, FromDIP(420), FromDIP(56)));
            sizer->Add(band, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(16));

            wxString detail;
            if (use.temp_min >= 0)
                detail = use.temp_min == use.temp_max ?
                             // TRN %1% is a temperature in degrees Celsius.
                             format_wxstr(_L("First layer bed temperature: %1%℃"), use.temp_min) :
                             // TRN %1% and %2% are the lowest and highest temperature in degrees Celsius.
                             format_wxstr(_L("First layer bed temperature: %1%℃ to %2%℃"), use.temp_min, use.temp_max);
            if (several_plates) {
                wxString plates;
                for (int plate : use.plates)
                    plates += (plates.empty() ? "" : ", ") + wxString::Format("%d", plate);
                // TRN %1% is a list of plate numbers, such as "1, 3".
                const wxString line = format_wxstr(_L_PLURAL("Plate %1%", "Plates %1%", use.plates.size()), plates);
                detail              = detail.empty() ? line : line + "\n" + detail;
            }
            if (!detail.empty()) {
                auto* text = new wxStaticText(this, wxID_ANY, detail);
                sizer->Add(text, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(8));
            }
        }

        m_dont_ask = new wxCheckBox(this, wxID_ANY, _L("Don't ask again"));
        m_dont_ask->SetToolTip(_L("You can turn this check back on in Preferences."));
        sizer->Add(m_dont_ask, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(16));

        auto* btns = new DialogButtons(this, {"OK", "Cancel"});
        btns->GetOK()->SetLabel(_L("Continue"));
        btns->GetOK()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_OK); });
        btns->GetCANCEL()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
        sizer->Add(btns, 0, wxEXPAND | wxTOP, FromDIP(8));

        SetSizerAndFit(sizer);
        CenterOnParent();
        wxGetApp().UpdateDlgDarkUI(this);
    }

    bool dont_ask_again() const { return m_dont_ask->GetValue(); }

protected:
    void on_dpi_changed(const wxRect& /*suggested_rect*/) override
    {
        Fit();
        Refresh();
    }

private:
    wxCheckBox* m_dont_ask{nullptr};
};

class PlateTypeColorsDialog : public DPIDialog
{
public:
    explicit PlateTypeColorsDialog(wxWindow* parent)
        : DPIDialog(parent, wxID_ANY, _L("Plate type colors"), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
    {
        SetBackgroundColour(*wxWHITE);
        SetFont(Label::Body_14);
        auto* sizer = new wxBoxSizer(wxVERTICAL);
        auto* grid  = new wxFlexGridSizer(4, FromDIP(8), FromDIP(10));

        for (int i = btDefault + 1; i < btCount; ++i) {
            const BedType type   = BedType(i);
            auto*         name   = new wxStaticText(this, wxID_ANY, plate_type_name(type));
            auto*         swatch = new wxStaticBitmap(this, wxID_ANY, swatch_bitmap(this, plate_type_color(type)));
            auto          apply  = [this, type, swatch](const std::string& value) {
                set_plate_type_color(type, value);
                swatch->SetBitmap(swatch_bitmap(this, plate_type_color(type)));
            };
            auto* change = new Button(this, _L("Change") + dots);
            change->SetStyle(ButtonStyle::Regular, ButtonType::Parameter);
            change->Bind(wxEVT_BUTTON, [this, type, apply](wxCommandEvent&) {
                wxColourData data;
                data.SetColour(to_wx(plate_type_color(type)));
                wxColourDialog dlg(this, &data);
                if (dlg.ShowModal() == wxID_OK)
                    apply(into_u8(dlg.GetColourData().GetColour().GetAsString(wxC2S_HTML_SYNTAX)));
            });
            auto* reset = new Button(this, _L("Reset"));
            reset->SetStyle(ButtonStyle::Regular, ButtonType::Parameter);
            reset->Bind(wxEVT_BUTTON, [apply](wxCommandEvent&) { apply(""); });

            grid->Add(name, 0, wxALIGN_CENTER_VERTICAL);
            grid->Add(swatch, 0, wxALIGN_CENTER_VERTICAL);
            grid->Add(change, 0, wxALIGN_CENTER_VERTICAL);
            grid->Add(reset, 0, wxALIGN_CENTER_VERTICAL);
        }
        sizer->Add(grid, 0, wxALL, FromDIP(16));

        auto* btns = new DialogButtons(this, {"OK"});
        btns->GetOK()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_OK); });
        sizer->Add(btns, 0, wxEXPAND);

        SetSizerAndFit(sizer);
        CenterOnParent();
        wxGetApp().UpdateDlgDarkUI(this);
    }

protected:
    void on_dpi_changed(const wxRect& /*suggested_rect*/) override
    {
        Fit();
        Refresh();
    }
};

} // namespace

bool plate_types_apply()
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return false;
    // The same test as the plate type box in the sidebar.
    const DynamicPrintConfig& config = bundle->printers.get_edited_preset().config;
    return bundle->is_bbl_vendor() || config.opt_bool("support_multi_bed_types");
}

bool plate_type_indicator_enabled()
{
    const AppConfig* config = wxGetApp().app_config;
    return config != nullptr && config->get_bool("plate_type_indicator") && plate_types_apply();
}

ColorRGBA plate_type_default_color(BedType type)
{
    // Textured PEI and Textured Cool, the pair most easily mixed up, are far apart: gold and blue.
    const char* html = "#95A5A6";
    switch (type) {
    case btPC: html = "#5DADE2"; break;
    case btEP: html = "#95A5A6"; break;
    case btPEI: html = "#E0533D"; break;
    case btPTE: html = "#D4A017"; break;
    case btPCT: html = "#2E6FD8"; break;
    case btSuperTack: html = "#8E44AD"; break;
    default: break;
    }
    ColorRGBA color;
    decode_color(html, color);
    return color;
}

ColorRGBA plate_type_color(BedType type)
{
    return is_plate_type(type) ? color_cache()[type] : plate_type_default_color(type);
}

void set_plate_type_color(BedType type, const std::string& html_color)
{
    if (!is_plate_type(type))
        return;
    wxGetApp().app_config->set(color_key(type), html_color);
    ColorRGBA color = plate_type_default_color(type);
    if (!html_color.empty())
        decode_color(html_color, color);
    color_cache()[type] = color;
    redraw_canvases();
}

wxString plate_type_name(BedType type)
{
    if (!is_plate_type(type))
        return wxEmptyString;
    const ConfigOptionDef* def = print_config_def.get("curr_bed_type");
    return _(def->enum_labels[size_t(type) - 1]);
}

bool confirm_plate_type_before_print(wxWindow* parent, int plate_idx)
{
    AppConfig* config = wxGetApp().app_config;
    Plater*    plater = wxGetApp().plater();
    if (config == nullptr || plater == nullptr || !config->get_bool("plate_type_confirm_print") || !plate_types_apply())
        return true;

    PartPlateList&   plate_list = plater->get_partplate_list();
    std::vector<int> indices;
    if (plate_idx == PLATE_ALL_IDX) {
        for (int i = 0; i < plate_list.get_plate_count(); ++i)
            if (PartPlate* plate = plate_list.get_plate(i); plate != nullptr && plate->has_printable_instances())
                indices.push_back(i);
    } else
        indices.push_back(plate_idx == PLATE_CURRENT_IDX ? plate_list.get_curr_plate_index() : plate_idx);

    const DynamicPrintConfig  full_config = wxGetApp().preset_bundle->full_config();
    std::vector<PlateTypeUse> uses;
    for (int idx : indices) {
        PartPlate* plate = plate_list.get_plate(idx);
        if (plate == nullptr)
            continue;
        const BedType type = plate->get_bed_type(true);
        if (!is_plate_type(type))
            continue;
        auto it = std::find_if(uses.begin(), uses.end(), [type](const PlateTypeUse& use) { return use.type == type; });
        if (it == uses.end()) {
            uses.push_back({type, {}});
            it = std::prev(uses.end());
        }
        it->plates.push_back(idx + 1);
        if (const auto* temps = full_config.option<ConfigOptionInts>(get_bed_temp_1st_layer_key(type)); temps != nullptr)
            for (int filament : plate->get_extruders()) {
                if (filament < 1 || filament > int(temps->size()))
                    continue;
                const int temp = temps->get_at(filament - 1);
                it->temp_min   = it->temp_min < 0 ? temp : std::min(it->temp_min, temp);
                it->temp_max   = std::max(it->temp_max, temp);
            }
    }
    if (uses.empty())
        return true;

    PlateTypeConfirmDialog dlg(parent, uses, plate_idx == PLATE_ALL_IDX);
    if (dlg.ShowModal() != wxID_OK)
        return false;
    if (dlg.dont_ask_again())
        config->set_bool("plate_type_confirm_print", false);
    return true;
}

void show_plate_type_colors_dialog(wxWindow* parent)
{
    PlateTypeColorsDialog dlg(parent);
    dlg.ShowModal();
}

}} // namespace Slic3r::GUI
