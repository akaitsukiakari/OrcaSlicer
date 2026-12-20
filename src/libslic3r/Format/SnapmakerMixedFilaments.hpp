#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <vector>

namespace Slic3r {

class DynamicPrintConfig;

// Snapmaker Orca (based on the OrcaSlicer-FullSpectrum fork) keeps its color mixes in project keys this
// fork does not have: "mixed_filament_definitions" lists the mixes, one row each, and the paint of a 3MF
// names a mix by its virtual filament id, the number of physical filaments plus the mix's place among the
// enabled rows. This fork keeps a mix as a slot of its own after the physical ones (filament_is_mixed and
// the other filament_mixed_* arrays), so a mix that becomes slot n + k keeps the paint id it had.

// The Snapmaker keys read from a 3MF's project settings, by name, as their JSON strings.
using SnapmakerMixOptions = std::map<std::string, std::string>;

// The project keys of a Snapmaker Orca 3MF that import_snapmaker_mixed_filaments reads.
const std::vector<std::string> &snapmaker_mix_option_keys();

// One Snapmaker mix, as this fork's mixed slot prints it.
struct SnapmakerMix
{
    // 1-based physical filaments, 2 or more.
    std::vector<unsigned int> components;
    // Share of each component, summing to 1.
    std::vector<double> ratios;
    // A vertical gradient of the first component's share, from gradient_start at the bottom to gradient_end.
    bool   gradient       = false;
    double gradient_start = 0.;
    double gradient_end   = 0.;
};

// The mixes of a Snapmaker project with num_physical physical filaments in virtual filament id order.
// layer_height is the project's layer height, which the sub-layer limits are relative to.
std::vector<SnapmakerMix> parse_snapmaker_mixes(const SnapmakerMixOptions &options, size_t num_physical, double layer_height);

// Appends the mixes of a Snapmaker Orca project to config, loaded from the same 3MF, as mixed filament
// slots: every per-filament option grows by one value per mix, a copy of the mix's first component's, and
// the filament_mixed_* arrays describe the mixes. Turns on the mixed color sublayer when the project splits
// layers (Snapmaker's "Subdivide"). Does nothing for a config that already has mixed slots or no mixes.
// Returns the number of slots added.
size_t import_snapmaker_mixed_filaments(DynamicPrintConfig &config, const SnapmakerMixOptions &options);

} // namespace Slic3r
