#include "SnapmakerMixedFilaments.hpp"

#include "../Config.hpp"
#include "../FilamentMixer.hpp"
#include "../LocalesUtils.hpp"
#include "../Preset.hpp"
#include "../PrintConfig.hpp"
#include "../TriangleSelector.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <boost/log/trivial.hpp>

namespace Slic3r {

const std::vector<std::string> &snapmaker_mix_option_keys()
{
    static const std::vector<std::string> keys{
        "mixed_filament_definitions",
        // 1 when layers are split into sub-layers per mix ("Subdivide", formerly "Local Z").
        "dithering_local_z_mode",
        // The thinnest and thickest sub-layer.
        "mixed_filament_height_lower_bound",
        "mixed_filament_height_upper_bound",
        // 1 when whole-layer mixes alternate by height rather than by layer count.
        "mixed_filament_gradient_mode",
    };
    return keys;
}

namespace {

std::vector<std::string> split(const std::string &s, char separator)
{
    std::vector<std::string> out;
    std::stringstream        ss(s);
    std::string              token;
    while (std::getline(ss, token, separator)) {
        const auto first = token.find_first_not_of(" \t");
        const auto last  = token.find_last_not_of(" \t");
        out.emplace_back(first == std::string::npos ? std::string() : token.substr(first, last - first + 1));
    }
    return out;
}

bool parse_int(const std::string &s, int &out)
{
    if (s.empty())
        return false;
    char *end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (end != s.c_str() + s.size())
        return false;
    out = int(v);
    return true;
}

bool parse_double(const std::string &s, double &out)
{
    if (s.empty())
        return false;
    CNumericLocalesSetter locales_setter;
    char *end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (end != s.c_str() + s.size() || !std::isfinite(v))
        return false;
    out = v;
    return true;
}

double option_double(const SnapmakerMixOptions &options, const std::string &key, double fallback)
{
    double value = fallback;
    if (auto it = options.find(key); it != options.end() && parse_double(it->second, value))
        return value;
    return fallback;
}

// A row of mixed_filament_definitions, as Snapmaker Orca's MixedFilamentManager reads it.
struct Row
{
    int         a = 0, b = 0;
    bool        enabled = true;
    int         mix_b_percent = 50;
    std::string gradient_ids, gradient_weights;
    // A manual pattern, one string of steps per wall group: '1' is a, '2' is b, '3' to '9' a filament id.
    std::vector<std::string> pattern;
    // 0 alternates layers, 2 ("Simple") mixes component a and b only. 1 (same-layer) is retired: Snapmaker
    // Orca reads it as 0 for 3+ component ids and as 2 otherwise.
    int    distribution_mode = 2;
    bool   deleted   = false;
    bool   gradient  = false;
    double gradient_start = 0.8, gradient_end = 0.2;
};

// "a,b,enabled,mix" (legacy) or "a,b,enabled,custom,mix[,0|1|pattern][,tokens...]", tokens tagged by a prefix:
// g (component ids), w (their weights), m (distribution mode), z, xa, xb, d (deleted), o, u, cm and
// r (gradient flag/start/end). Untagged tokens are the groups of a manual pattern. Returns false for a row
// Snapmaker Orca drops too.
bool parse_row(const std::string &text, Row &row)
{
    const std::vector<std::string> tokens = split(text, ',');
    if (tokens.size() < 4)
        return false;
    int values[5] = {0, 0, 1, 1, 50};
    const size_t n_values = tokens.size() == 4 ? 4 : 5;
    for (size_t i = 0; i < n_values; ++i)
        if (!parse_int(tokens[i], values[i]))
            return false;
    if (n_values == 4)
        values[4] = values[3];
    if (values[0] <= 0 || values[1] <= 0)
        return false;
    row.a             = values[0];
    row.b             = values[1];
    row.enabled       = values[2] != 0;
    row.mix_b_percent = std::clamp(values[4], 0, 100);

    for (size_t i = 5; i < tokens.size(); ++i) {
        const std::string &tok = tokens[i];
        if (tok.empty())
            continue;
        const char tag = char(std::tolower(static_cast<unsigned char>(tok[0])));
        int        v   = 0;
        if (std::isdigit(static_cast<unsigned char>(tok[0]))) {
            // Token 5 is a retired flag when it is 0 or 1.
            if (i > 5 || (tok != "0" && tok != "1"))
                row.pattern.push_back(tok);
        } else if (tag == 'g')
            row.gradient_ids = tok.substr(1);
        else if (tag == 'w')
            row.gradient_weights = tok.substr(1);
        else if (tag == 'm' && parse_int(tok.substr(1), v))
            row.distribution_mode = std::clamp(v, 0, 2);
        else if (tag == 'd' && parse_int(tok.substr(1), v))
            row.deleted = v != 0;
        else if (tag == 'r') {
            const std::vector<std::string> parts = split(tok.substr(1), '/');
            double start = 0., end = 0.;
            if (parts.size() == 3 && parse_int(parts[0], v) && parse_double(parts[1], start) && parse_double(parts[2], end) &&
                start > 0. && start < 1. && end > 0. && end < 1.) {
                row.gradient       = v != 0;
                row.gradient_start = start;
                row.gradient_end   = end;
            }
        }
        // z, x, o, u, p, v and cm only matter to Snapmaker Orca's editor and to features this slicer lacks.
    }
    if (row.gradient && std::abs(row.gradient_start - row.gradient_end) < 0.05)
        row.gradient = false;
    return true;
}

// Compact ids ("124") or, past 9, ids separated by any non-digit.
std::vector<unsigned int> decode_ids(const std::string &ids, size_t num_physical)
{
    std::vector<unsigned int> out;
    const bool separated = std::any_of(ids.begin(), ids.end(), [](char c) { return !std::isdigit(static_cast<unsigned char>(c)); });
    std::vector<int> raw;
    if (separated) {
        std::string digits;
        for (const char c : ids + ' ') {
            if (std::isdigit(static_cast<unsigned char>(c)))
                digits += c;
            else if (!digits.empty()) {
                raw.push_back(std::atoi(digits.c_str()));
                digits.clear();
            }
        }
    } else
        for (const char c : ids)
            raw.push_back(c - '0');
    for (const int id : raw)
        if (id >= 1 && size_t(id) <= num_physical && std::find(out.begin(), out.end(), unsigned(id)) == out.end())
            out.push_back(unsigned(id));
    return out;
}

// Each filament's share of a manual pattern: the share of its steps in each group, averaged over the groups,
// as Snapmaker Orca computes the pattern's blend. The exact step order and the per-wall groups are not kept.
void pattern_shares(const Row &row, size_t num_physical, std::vector<unsigned int> &components, std::vector<double> &ratios)
{
    size_t groups = 0;
    for (const std::string &group : row.pattern) {
        std::vector<unsigned int> steps;
        for (const char c : group) {
            const unsigned int id = c == '1' ? unsigned(row.a) : c == '2' ? unsigned(row.b) : (c >= '3' && c <= '9') ? unsigned(c - '0') : 0u;
            if (id >= 1 && id <= num_physical)
                steps.push_back(id);
        }
        if (steps.empty())
            continue;
        ++groups;
        for (const unsigned int id : steps) {
            const size_t k = std::find(components.begin(), components.end(), id) - components.begin();
            if (k == components.size()) {
                components.push_back(id);
                ratios.push_back(0.);
            }
            ratios[k] += 1. / double(steps.size());
        }
    }
    for (double &r : ratios)
        r /= double(std::max<size_t>(groups, 1));
}

// The share of component b in a whole-layer mix. Snapmaker Orca prints the minority component for one layer
// and the majority for round(majority / minority) layers, so 30, 35 and 40 % all print 1 layer in 3.
double layer_cycle_share_b(int percent_b, int gradient_mode, double lower_bound, double upper_bound)
{
    const double pct_b = percent_b / 100.;
    const double pct_a = 1. - pct_b;
    if (gradient_mode == 1) {
        // Height-weighted: each component's height spans the sub-layer limits, in multiples of the smaller one.
        const double lo   = std::max(0.01, lower_bound);
        const double hi   = std::max(lo, upper_bound);
        const double h_a  = lo + pct_a * (hi - lo);
        const double h_b  = lo + pct_b * (hi - lo);
        const double unit = std::max(0.01, std::min(h_a, h_b));
        const double ra   = std::max(1., std::round(h_a / unit));
        const double rb   = std::max(1., std::round(h_b / unit));
        return rb / (ra + rb);
    }
    const int major = std::max(percent_b, 100 - percent_b);
    const int minor = std::max(1, std::min(percent_b, 100 - percent_b));
    const double layers = std::max(1., std::round(double(major) / double(minor)));
    return percent_b >= 50 ? layers / (layers + 1.) : 1. / (layers + 1.);
}

// Gives every share at least min_share, taking it from the others in proportion. A sub-layer thinner than
// Snapmaker's lower bound is never printed there, and it would be a pass of a few microns here.
void raise_to_min_share(std::vector<double> &ratios, double min_share)
{
    if (min_share <= 0. || min_share * ratios.size() >= 1.)
        return;
    double raised = 0., rest = 0.;
    for (double &r : ratios)
        if (r < min_share) {
            raised += min_share - r;
            r = min_share;
        } else
            rest += r - min_share;
    if (raised <= 0. || rest <= 0.)
        return;
    for (double &r : ratios)
        if (r > min_share)
            r -= (r - min_share) * raised / rest;
}

std::vector<int> ratio_weights(const std::vector<double> &ratios)
{
    std::vector<int> weights;
    for (const double r : ratios)
        weights.push_back(std::max(1, int(std::lround(r * 10000.))));
    return weights;
}

} // namespace

std::vector<SnapmakerMix> parse_snapmaker_mixes(const SnapmakerMixOptions &options, size_t num_physical, double layer_height)
{
    std::vector<SnapmakerMix> mixes;
    const auto definitions = options.find("mixed_filament_definitions");
    if (definitions == options.end() || definitions->second.empty() || num_physical < 2)
        return mixes;

    const bool   local_z       = option_double(options, "dithering_local_z_mode", 0.) != 0.;
    const int    gradient_mode = int(option_double(options, "mixed_filament_gradient_mode", 0.));
    const double lower_bound   = option_double(options, "mixed_filament_height_lower_bound", 0.04);
    const double upper_bound   = std::max(lower_bound, option_double(options, "mixed_filament_height_upper_bound", 0.16));
    // With sub-layers, each pass is between the bounds, so each share of a layer is too.
    double min_share = 0., max_share = 1.;
    if (local_z && layer_height > 0.) {
        min_share = std::max(lower_bound / layer_height, 1. - upper_bound / layer_height);
        max_share = std::min(upper_bound / layer_height, 1. - lower_bound / layer_height);
        if (min_share > max_share)
            min_share = 0., max_share = 1.;
    }

    for (const std::string &text : split(definitions->second, ';')) {
        Row row;
        if (!parse_row(text, row)) {
            BOOST_LOG_TRIVIAL(warning) << "Snapmaker mixed filament: skipping unreadable row \"" << text << "\"";
            continue;
        }
        // Disabled and deleted rows have no virtual filament id.
        if (!row.enabled || row.deleted)
            continue;

        SnapmakerMix mix;
        const std::vector<unsigned int> ids = decode_ids(row.gradient_ids, num_physical);
        if (!row.pattern.empty()) {
            pattern_shares(row, num_physical, mix.components, mix.ratios);
            if (local_z)
                raise_to_min_share(mix.ratios, min_share);
        } else if (ids.size() >= 3 && row.distribution_mode != 2) {
            // Several components cycle by weight.
            std::vector<double> weights;
            for (const std::string &w : split(row.gradient_weights, '/')) {
                double v = 0.;
                weights.push_back(parse_double(w, v) && v > 0. ? v : 0.);
            }
            if (weights.size() != ids.size() || std::accumulate(weights.begin(), weights.end(), 0.) <= 0.)
                weights.assign(ids.size(), 1.);
            const double sum = std::accumulate(weights.begin(), weights.end(), 0.);
            for (size_t i = 0; i < ids.size(); ++i)
                if (weights[i] > 0.) {
                    mix.components.push_back(ids[i]);
                    mix.ratios.push_back(weights[i] / sum);
                }
            if (local_z)
                raise_to_min_share(mix.ratios, min_share);
        }
        if (mix.components.size() < 2) {
            mix.components.clear();
            mix.ratios.clear();
            unsigned int a = unsigned(row.a), b = unsigned(row.b);
            if (a > num_physical || b > num_physical || a == b) {
                // Still takes its virtual id; paint on it prints as an even mix of the first two filaments.
                BOOST_LOG_TRIVIAL(warning) << "Snapmaker mixed filament: row \"" << text << "\" names filaments this project lacks";
                a = 1;
                b = 2;
                row.mix_b_percent = 50;
            }
            // 1 to 99: a share of 0 is no component at all to the slicer.
            const int percent_b = std::clamp(row.mix_b_percent, 1, 99);
            double share_b = local_z ? std::clamp(percent_b / 100., min_share, max_share) :
                                       layer_cycle_share_b(percent_b, gradient_mode, lower_bound, upper_bound);
            mix.components = {a, b};
            mix.ratios     = {1. - share_b, share_b};
            if (row.gradient) {
                mix.gradient       = true;
                mix.gradient_start = row.gradient_start;
                mix.gradient_end   = row.gradient_end;
            }
        }
        mixes.push_back(std::move(mix));
    }
    return mixes;
}

size_t import_snapmaker_mixed_filaments(DynamicPrintConfig &config, const SnapmakerMixOptions &options)
{
    auto *colours = config.option<ConfigOptionStrings>("filament_colour");
    if (colours == nullptr || colours->values.empty())
        return 0;
    if (const auto *is_mixed = config.option<ConfigOptionBools>("filament_is_mixed");
        is_mixed != nullptr && std::any_of(is_mixed->values.begin(), is_mixed->values.end(), [](unsigned char v) { return v != 0; }))
        return 0;

    const size_t num_physical = colours->values.size();
    const double layer_height = config.has("layer_height") ? config.opt_float("layer_height") : 0.2;
    std::vector<SnapmakerMix> mixes = parse_snapmaker_mixes(options, num_physical, layer_height);
    if (mixes.empty())
        return 0;
    const size_t max_mixes = size_t(EnforcerBlockerType::ExtruderMax) > num_physical ? size_t(EnforcerBlockerType::ExtruderMax) - num_physical : 0;
    if (mixes.size() > max_mixes) {
        BOOST_LOG_TRIVIAL(warning) << "Snapmaker mixed filament: " << mixes.size() << " mixes, keeping the first " << max_mixes;
        mixes.resize(max_mixes);
    }
    const size_t num_total = num_physical + mixes.size();

    // Per-filament options get one value per filament, copied from the mix's first component. Options of
    // another length (several values per filament) are left as they are and read their first value.
    std::set<std::string> per_filament_keys(Preset::filament_options().begin(), Preset::filament_options().end());
    per_filament_keys.insert({"filament_colour", "filament_colour_type", "filament_multi_colour", "filament_settings_id", "filament_ids",
                              "filament_map", "filament_nozzle_map", "filament_volume_map", "compatible_process_expression_group"});
    per_filament_keys.erase("compatible_printers");
    per_filament_keys.erase("compatible_prints");
    for (const std::string &key : per_filament_keys) {
        ConfigOption *opt = config.option(key);
        if (opt == nullptr || opt->is_scalar())
            continue;
        auto *vec = static_cast<ConfigOptionVectorBase *>(opt);
        if (vec->size() != num_physical)
            continue;
        for (const SnapmakerMix &mix : mixes)
            vec->set_at(vec, vec->size(), mix.components.front() - 1);
    }
    // The purge matrix holds one num_filaments x num_filaments block per nozzle. A mixed slot purges like
    // its first component.
    if (auto *flush = config.option<ConfigOptionFloats>("flush_volumes_matrix");
        flush != nullptr && !flush->values.empty() && flush->values.size() % (num_physical * num_physical) == 0) {
        std::vector<size_t> physical(num_total);
        for (size_t i = 0; i < num_total; ++i)
            physical[i] = i < num_physical ? i : mixes[i - num_physical].components.front() - 1;
        const size_t        blocks = flush->values.size() / (num_physical * num_physical);
        std::vector<double> grown;
        grown.reserve(blocks * num_total * num_total);
        for (size_t b = 0; b < blocks; ++b)
            for (size_t i = 0; i < num_total; ++i)
                for (size_t j = 0; j < num_total; ++j)
                    grown.push_back(flush->values[(b * num_physical + physical[i]) * num_physical + physical[j]]);
        flush->values = std::move(grown);
    }
    // These hold the print preset first and the printer preset last, the filaments between them.
    for (const char *key : {"inherits_group", "compatible_machine_expression_group", "different_settings_to_system"}) {
        auto *opt = config.option<ConfigOptionStrings>(key);
        if (opt == nullptr || opt->values.size() != num_physical + 2)
            continue;
        std::vector<std::string> &values = opt->values;
        std::vector<std::string>  added;
        for (const SnapmakerMix &mix : mixes)
            added.push_back(values[mix.components.front()]);
        values.insert(values.end() - 1, added.begin(), added.end());
    }

    // The mixed slots themselves.
    auto set_strings = [&config, num_total](const char *key) -> std::vector<std::string> & {
        auto &values = config.option<ConfigOptionStrings>(key, true)->values;
        values.assign(num_total, std::string());
        return values;
    };
    auto set_bools = [&config, num_total](const char *key) -> std::vector<unsigned char> & {
        auto &values = config.option<ConfigOptionBools>(key, true)->values;
        values.assign(num_total, 0);
        return values;
    };
    std::vector<unsigned char> &is_mixed  = set_bools("filament_is_mixed");
    std::vector<std::string>   &components = set_strings("filament_mixed_components");
    std::vector<std::string>   &ratios     = set_strings("filament_mixed_sublayer_ratios");
    std::vector<unsigned char> &gradient   = set_bools("filament_mixed_gradient");
    std::vector<std::string>   &range      = set_strings("filament_mixed_gradient_range");
    set_strings("filament_mixed_gradient_curve");
    set_bools("filament_mixed_gradient_per_part");
    std::vector<std::string> physical_colours(colours->values.begin(), colours->values.begin() + num_physical);
    auto *multi_colours = config.option<ConfigOptionStrings>("filament_multi_colour");
    for (size_t k = 0; k < mixes.size(); ++k) {
        const SnapmakerMix &mix  = mixes[k];
        const size_t        slot = num_physical + k;
        const std::vector<int> weights = ratio_weights(mix.ratios);
        is_mixed[slot]   = 1;
        components[slot] = format_mixed_components(mix.components);
        ratios[slot]     = format_mixed_ratios(weights);
        if (mix.gradient) {
            gradient[slot] = 1;
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.4f,%.4f", mix.gradient_start, mix.gradient_end);
            range[slot] = buf;
        }
        std::vector<std::string> hexes;
        for (const unsigned int id : mix.components)
            hexes.push_back(physical_colours[id - 1]);
        colours->values[slot] = blend_color_multi(hexes, weights);
        if (multi_colours != nullptr && multi_colours->values.size() == num_total)
            multi_colours->values[slot] = colours->values[slot];
    }

    // Snapmaker's "Subdivide" splits every layer into one pass per component, which is what the mixed
    // color sublayer does here; a gradient prints only that way too.
    const bool local_z = option_double(options, "dithering_local_z_mode", 0.) != 0.;
    if (local_z)
        config.set_key_value("enable_mixed_color_sublayer", new ConfigOptionBool(true));

    BOOST_LOG_TRIVIAL(info) << "Snapmaker mixed filament: imported " << mixes.size() << " mixes after " << num_physical
                            << " filaments" << (local_z ? ", with sub-layers" : "");
    return mixes.size();
}

} // namespace Slic3r
