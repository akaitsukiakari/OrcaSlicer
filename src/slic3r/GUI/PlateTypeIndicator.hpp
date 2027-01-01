#pragma once

#include <string>

#include <wx/string.h>

#include "libslic3r/Color.hpp"
#include "libslic3r/PrintConfig.hpp"

class wxWindow;

namespace Slic3r { namespace GUI {

// Orca fork: makes the plate type of each plate hard to miss, so a print doesn't start with the bed
// temperature of another plate. The bed of each plate is tinted in its type's color with the type's
// name under its front edge (PartPlate), and Print and Send ask to confirm the plate first. Both can be
// turned off in Preferences, and the colors changed there.

// Whether the selected printer lets the plate type be chosen, which is when Orca shows the plate type box.
bool plate_types_apply();
// Tint and label switched on, for a printer with plate types.
bool plate_type_indicator_enabled();

ColorRGBA plate_type_default_color(BedType type);
ColorRGBA plate_type_color(BedType type);
// An empty value resets the color to its default.
void set_plate_type_color(BedType type, const std::string& html_color);

// The name the plate type box shows.
wxString plate_type_name(BedType type);

// Shows the plate type of the plate, or of each plate with objects for PLATE_ALL_IDX, and asks to confirm
// it when the preference is on. Returns false when the user cancels.
bool confirm_plate_type_before_print(wxWindow* parent, int plate_idx);

void show_plate_type_colors_dialog(wxWindow* parent);

}} // namespace Slic3r::GUI
