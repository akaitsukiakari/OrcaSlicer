#include "GridArrange.hpp"

#include "BoundingBox.hpp"
#include "ClipperUtils.hpp"
#include "ExPolygon.hpp"
#include "MinAreaBoundingBox.hpp"
#include "Polygon.hpp"
#include "Print.hpp"
#include "libslic3r.h"

#include <libnest2d/common.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

namespace Slic3r { namespace arrangement {

namespace {

// Spans of taken cells, by row from the raster's origin cell, as inclusive column ranges
// from its origin column.
struct Raster
{
    int ox = 0, oy = 0; // origin cell where the shape was rasterized
    int w = 0, h = 0;
    std::vector<std::vector<std::pair<int, int>>> rows;

    bool empty() const { return rows.empty(); }
};

// The cells of a bed: cell (c, r) covers [anchor + c * size, anchor + (c + 1) * size) on each axis.
struct Grid
{
    Vec2d  anchor;
    double size;

    int col(double x) const { return int(std::floor((x - anchor.x()) / size)); }
    int row(double y) const { return int(std::floor((y - anchor.y()) / size)); }
    double row_y(int r) const { return anchor.y() + r * size; }
};

// The cells the shape touches. Every point of the shape inside a row's band is in the band's
// part of the shape, whose projection on X is that of its boundary: the parts of the edges in
// the band and the shape's runs along the band's two lines.
Raster rasterize(const ExPolygons &shape, const Grid &grid)
{
    Raster out;
    const BoundingBox bb = get_extents(shape);
    if (!bb.defined || shape.empty())
        return out;

    const int r0 = grid.row(double(bb.min.y())), r1 = grid.row(double(bb.max.y()));
    std::vector<std::vector<std::pair<double, double>>> ranges(r1 - r0 + 1);
    // Crossings of the row lines r0 + 1 .. r1, by line.
    std::vector<std::vector<double>> crossings(r1 - r0);

    const auto add_edge = [&](const Point &a, const Point &b) {
        const double ax = double(a.x()), ay = double(a.y()), bx = double(b.x()), by = double(b.y());
        const double ylo = std::min(ay, by), yhi = std::max(ay, by);
        for (int r = std::max(r0, grid.row(ylo)); r <= std::min(r1, grid.row(yhi)); ++r) {
            const double y0 = std::max(ylo, grid.row_y(r)), y1 = std::min(yhi, grid.row_y(r + 1));
            const auto   x_at = [&](double y) { return ay == by ? ax : ax + (bx - ax) * (y - ay) / (by - ay); };
            double       xa = x_at(y0), xb = x_at(y1);
            if (ay == by) {
                xa = std::min(ax, bx);
                xb = std::max(ax, bx);
            }
            ranges[r - r0].emplace_back(std::min(xa, xb), std::max(xa, xb));
        }
        // Half open, so a vertex on a line is counted once.
        for (int l = r0 + 1; l <= r1; ++l) {
            const double y = grid.row_y(l);
            if ((ay <= y && y < by) || (by <= y && y < ay))
                crossings[l - r0 - 1].push_back(ax + (bx - ax) * (y - ay) / (by - ay));
        }
    };
    for (const ExPolygon &expoly : shape) {
        const auto add_polygon = [&](const Polygon &poly) {
            for (size_t i = 0; i < poly.points.size(); ++i)
                add_edge(poly.points[i], poly.points[(i + 1) % poly.points.size()]);
        };
        add_polygon(expoly.contour);
        for (const Polygon &hole : expoly.holes)
            add_polygon(hole);
    }
    for (size_t l = 0; l < crossings.size(); ++l) {
        std::vector<double> &xs = crossings[l];
        std::sort(xs.begin(), xs.end());
        for (size_t i = 0; i + 1 < xs.size(); i += 2) {
            ranges[l].emplace_back(xs[i], xs[i + 1]);
            ranges[l + 1].emplace_back(xs[i], xs[i + 1]);
        }
    }

    out.oy = r0;
    out.h  = r1 - r0 + 1;
    out.rows.resize(out.h);
    int cmin = std::numeric_limits<int>::max(), cmax = std::numeric_limits<int>::min();
    for (int r = 0; r < out.h; ++r) {
        std::vector<std::pair<double, double>> &rr = ranges[r];
        std::sort(rr.begin(), rr.end());
        for (const auto &[x0, x1] : rr) {
            const int c0 = grid.col(x0), c1 = grid.col(x1);
            std::vector<std::pair<int, int>> &spans = out.rows[r];
            if (!spans.empty() && c0 <= spans.back().second + 1)
                spans.back().second = std::max(spans.back().second, c1);
            else
                spans.emplace_back(c0, c1);
            cmin = std::min(cmin, c0);
            cmax = std::max(cmax, c1);
        }
    }
    if (cmin > cmax)
        return {};
    out.ox = cmin;
    out.w  = cmax - cmin + 1;
    for (auto &spans : out.rows)
        for (auto &[c0, c1] : spans) {
            c0 -= cmin;
            c1 -= cmin;
        }
    return out;
}

// Which cells of a bed are taken, with each cell's run of free cells to its right, so a
// raster's fit at a spot costs one lookup per span.
class BedCells
{
public:
    BedCells(int w, int h) : m_w(w), m_h(h), m_taken(size_t(w) * h, 0), m_run(size_t(w) * h, 0)
    {
        for (int r = 0; r < h; ++r)
            update_row(r);
    }

    int width() const { return m_w; }
    int height() const { return m_h; }

    // Takes the cells of `raster` with its origin at (cx, cy); cells off the bed are ignored.
    void take(const Raster &raster, int cx, int cy)
    {
        for (int ry = 0; ry < raster.h; ++ry) {
            const int r = cy + ry;
            if (r < 0 || r >= m_h || raster.rows[ry].empty())
                continue;
            for (const auto &[a, b] : raster.rows[ry])
                for (int c = std::max(0, cx + a); c <= std::min(m_w - 1, cx + b); ++c)
                    m_taken[size_t(r) * m_w + c] = 1;
            update_row(r);
        }
    }

    // Whether `raster` fits with its origin at (cx, cy). If not, *next_cx is the first column
    // on that row where it may fit.
    bool fits(const Raster &raster, int cx, int cy, int *next_cx = nullptr) const
    {
        if (cx < 0 || cy < 0 || cx + raster.w > m_w || cy + raster.h > m_h) {
            if (next_cx)
                *next_cx = m_w;
            return false;
        }
        for (int ry = 0; ry < raster.h; ++ry)
            for (const auto &[a, b] : raster.rows[ry]) {
                const int run = m_run[size_t(cy + ry) * m_w + cx + a];
                if (run < b - a + 1) {
                    // The span covers the taken cell at cx + a + run until the origin passes it.
                    if (next_cx)
                        *next_cx = cx + run + 1;
                    return false;
                }
            }
        return true;
    }

    // The lowest, then leftmost, origin where `raster` fits.
    bool find(const Raster &raster, int &cx, int &cy, const std::function<bool(int, int)> &also_fits = nullptr) const
    {
        for (int y = 0; y + raster.h <= m_h; ++y)
            for (int x = 0; x + raster.w <= m_w;) {
                int next = x + 1;
                if (fits(raster, x, y, &next) && (!also_fits || also_fits(x, y))) {
                    cx = x;
                    cy = y;
                    return true;
                }
                x = std::max(next, x + 1);
            }
        return false;
    }

private:
    void update_row(int r)
    {
        int run = 0;
        for (int c = m_w - 1; c >= 0; --c) {
            const size_t i = size_t(r) * m_w + c;
            run      = m_taken[i] ? 0 : std::min(run + 1, int(UINT16_MAX));
            m_run[i] = uint16_t(run);
        }
    }

    int                   m_w, m_h;
    std::vector<uint8_t>  m_taken;
    std::vector<uint16_t> m_run;
};

bool rasters_overlap(const Raster &a, int ax, int ay, const Raster &b, int bx, int by)
{
    const int y0 = std::max(ay, by), y1 = std::min(ay + a.h, by + b.h);
    for (int y = y0; y < y1; ++y)
        for (const auto &[a0, a1] : a.rows[y - ay])
            for (const auto &[b0, b1] : b.rows[y - by])
                if (ax + a0 <= bx + b1 && bx + b0 <= ax + a1)
                    return true;
    return false;
}

int cell_count(const Raster &raster)
{
    int count = 0;
    for (const auto &spans : raster.rows)
        for (const auto &[a, b] : spans)
            count += b - a + 1;
    return count;
}

// Adds `raster`'s spans to `block` with its origin at (x, y) of the block; normalize() after.
void add_raster(Raster &block, const Raster &raster, int x, int y)
{
    for (int ry = 0; ry < raster.h; ++ry)
        for (const auto &[a, b] : raster.rows[ry])
            block.rows[y + ry].emplace_back(x + a, x + b);
}

// Sorts and merges each row's spans.
void normalize(Raster &raster)
{
    for (auto &spans : raster.rows) {
        std::sort(spans.begin(), spans.end());
        std::vector<std::pair<int, int>> merged;
        for (const auto &span : spans)
            if (!merged.empty() && span.first <= merged.back().second + 1)
                merged.back().second = std::max(merged.back().second, span.second);
            else
                merged.push_back(span);
        spans = std::move(merged);
    }
}

// The shape an item takes, inflated, at its rotation and with no translation.
ExPolygons item_shape(const ArrangePolygon &ap, double rotation, const ArrangeParams &params, coord_t extra_inflation = 0)
{
    // A footprint's holes are offered to other items only when asked for: a part placed
    // inside a frame is not always wanted.
    ExPolygons shape;
    if (ap.footprint.empty())
        shape.emplace_back(ap.poly.contour);
    else if (params.place_in_holes)
        shape = ap.footprint;
    else
        for (const ExPolygon &expoly : ap.footprint)
            shape.emplace_back(expoly.contour);
    for (ExPolygon &expoly : shape)
        expoly.rotate(rotation);
    const coord_t delta = ap.inflation + extra_inflation;
    return delta == 0 ? union_ex(shape) : offset_ex(shape, float(delta));
}

// A fixed item's shape where it is. Touching it is fine, as with the classic arranger.
ExPolygons fixed_shape(const ArrangePolygon &ap, const ArrangeParams &params)
{
    ExPolygons shape = item_shape(ap, ap.rotation, params, -scaled<coord_t>(2. * EPSILON));
    for (ExPolygon &expoly : shape)
        expoly.translate(Point(ap.translation));
    return shape;
}

// A fixed item, rasterized where it is.
struct Obstacle
{
    const ArrangePolygon *ap;
    Raster                raster;
};

struct Bed
{
    explicit Bed(int w, int h) : cells(w, h) {}

    BedCells              cells;
    std::vector<Raster>   fixed;       // the fixed items every item keeps out of, at their places
    std::vector<Obstacle> conditional; // bed exclusions that only some items keep out of
    // For the material rules, what the bed's real objects print with.
    std::set<int> temp_types;
    std::set<int> extruders;
    bool          has_objects = false;
    // With a prime tower compacted by "No sparse layers", the Y span of the tower's own zone,
    // scaled: the rod sweeps it across the bed, so nothing taller than the rod clearance may
    // come within clearance_dist_to_rod of it. Empty without such a tower.
    std::optional<std::pair<coord_t, coord_t>> rod_span;
    // The items arranged onto this bed, with their rasters and origins.
    struct Placed
    {
        size_t item;
        Raster raster;
        int    cx, cy;
    };
    std::vector<Placed> placed;
    // The boxes of the bed's objects, fixed and placed, which new items go next to, and the
    // box around them all.
    std::vector<std::tuple<int, int, int, int>> boxes;
    int cluster_x0 = 0, cluster_y0 = 0, cluster_x1 = 0, cluster_y1 = 0;

    void add_box(int x0, int y0, int x1, int y1)
    {
        boxes.emplace_back(x0, y0, x1, y1);
        if (cluster_x0 >= cluster_x1) {
            cluster_x0 = x0;
            cluster_y0 = y0;
            cluster_x1 = x1;
            cluster_y1 = y1;
        } else {
            cluster_x0 = std::min(cluster_x0, x0);
            cluster_y0 = std::min(cluster_y0, y0);
            cluster_x1 = std::max(cluster_x1, x1);
            cluster_y1 = std::max(cluster_y1, y1);
        }
    }
};

bool materials_fit(const Bed &bed, const ArrangePolygon &ap, const ArrangeParams &params)
{
    if (!bed.has_objects)
        return true;
    std::vector<int> types(bed.temp_types.begin(), bed.temp_types.end());
    types.push_back(ap.filament_temp_type);
    if (!Print::is_filaments_compatible(types))
        return false;
    if (!params.allow_multi_materials_on_same_plate) {
        const std::set<int> item(ap.extrude_ids.begin(), ap.extrude_ids.end());
        return std::includes(item.begin(), item.end(), bed.extruders.begin(), bed.extruders.end()) ||
               std::includes(bed.extruders.begin(), bed.extruders.end(), item.begin(), item.end());
    }
    return true;
}

void add_materials(Bed &bed, const ArrangePolygon &ap)
{
    if (ap.is_virt_object)
        return;
    bed.has_objects = true;
    bed.temp_types.insert(ap.filament_temp_type);
    bed.extruders.insert(ap.extrude_ids.begin(), ap.extrude_ids.end());
}

} // namespace

ExPolygons mesh_footprint(const std::vector<std::pair<const indexed_triangle_set *, Transform3d>> &parts)
{
    // The vertices from above, in millimetres.
    std::vector<std::vector<Vec2d>> vertices;
    Vec2d                           lo(std::numeric_limits<double>::max(), std::numeric_limits<double>::max()), hi = -lo;
    for (const auto &[its, trafo] : parts) {
        std::vector<Vec2d> &out = vertices.emplace_back();
        out.reserve(its->vertices.size());
        for (const stl_vertex &v : its->vertices) {
            const Vec2d p = (trafo * v.cast<double>()).head<2>();
            lo            = lo.cwiseMin(p);
            hi            = hi.cwiseMax(p);
            out.push_back(p);
        }
    }
    if (lo.x() > hi.x())
        return {};

    constexpr int max_cells = 4000;
    const double  cell = std::max(0.1, std::max(hi.x() - lo.x(), hi.y() - lo.y()) / max_cells);
    const int     w = int((hi.x() - lo.x()) / cell) + 1, h = int((hi.y() - lo.y()) / cell) + 1;
    std::vector<uint8_t> taken(size_t(w) * h, 0);
    for (size_t part = 0; part < parts.size(); ++part)
        for (const stl_triangle_vertex_indices &face : parts[part].first->indices) {
            Vec2d p[3];
            for (int i = 0; i < 3; ++i)
                p[i] = (vertices[part][face[i]] - lo) / cell;
            const double ylo = std::min({p[0].y(), p[1].y(), p[2].y()}), yhi = std::max({p[0].y(), p[1].y(), p[2].y()});
            for (int r = std::max(0, int(ylo)); r <= std::min(h - 1, int(yhi)); ++r) {
                // The triangle's reach in X within the row: that of its edges' parts in the row.
                double xlo = std::numeric_limits<double>::max(), xhi = std::numeric_limits<double>::lowest();
                for (int i = 0; i < 3; ++i) {
                    const Vec2d &a = p[i], &b = p[(i + 1) % 3];
                    const double y0 = std::max(std::min(a.y(), b.y()), double(r)), y1 = std::min(std::max(a.y(), b.y()), double(r + 1));
                    if (y0 > y1)
                        continue;
                    for (double y : {y0, y1}) {
                        const double x = a.y() == b.y() ? a.x() : a.x() + (b.x() - a.x()) * (y - a.y()) / (b.y() - a.y());
                        xlo = std::min(xlo, x);
                        xhi = std::max(xhi, x);
                    }
                    if (a.y() == b.y()) {
                        xlo = std::min(xlo, b.x());
                        xhi = std::max(xhi, b.x());
                    }
                }
                if (xlo > xhi)
                    continue;
                const int c0 = std::clamp(int(xlo), 0, w - 1), c1 = std::clamp(int(xhi), 0, w - 1);
                std::fill(taken.begin() + size_t(r) * w + c0, taken.begin() + size_t(r) * w + c1 + 1, uint8_t(1));
            }
        }

    // The taken cells as rectangles: each run of a row, carried up through the rows that repeat it.
    Polygons                         rectangles;
    std::vector<std::pair<int, int>> runs, last;
    int                              last_row = 0;
    const auto x_at = [&](int c) { return scaled<coord_t>(lo.x() + c * cell); };
    const auto y_at = [&](int r) { return scaled<coord_t>(lo.y() + r * cell); };
    for (int r = 0; r <= h; ++r) {
        runs.clear();
        if (r < h)
            for (int c = 0; c < w; ++c)
                if (taken[size_t(r) * w + c]) {
                    const int c0 = c;
                    while (c + 1 < w && taken[size_t(r) * w + c + 1])
                        ++c;
                    runs.emplace_back(c0, c + 1);
                }
        if (runs != last) {
            for (const auto &[c0, c1] : last)
                rectangles.emplace_back(Points{Point(x_at(c0), y_at(last_row)), Point(x_at(c1), y_at(last_row)), Point(x_at(c1), y_at(r)), Point(x_at(c0), y_at(r))});
            last     = runs;
            last_row = r;
        }
    }
    // Grown by the simplification's tolerance first, so the simplified outline still covers the cells.
    const double tolerance = scaled<double>(cell);
    return expolygons_simplify(offset_ex(union_ex(rectangles), float(tolerance)), tolerance);
}

bool grid_arrange_supports(const ArrangeParams &params, const Points &bed)
{
    return !params.is_seq_print && !params.is_belt && bed.size() >= 3;
}

void grid_arrange(ArrangePolygons &items, const ArrangePolygons &fixed, const Points &bedpts, const ArrangeParams &params)
{
    const BoundingBox bedbb(bedpts);
    // About a thousand cells across the bed, at most 1 mm and at least 0.1 mm each.
    // Whole units, so moving a shape by whole cells moves its raster exactly.
    const double cell = std::round(std::clamp(double(std::max(bedbb.size().x(), bedbb.size().y())) / 1000., double(scaled(0.1)), double(scaled(1.))));
    const Grid   grid{bedbb.min.cast<double>(), cell};
    const int    cols = int(std::floor(bedbb.size().x() / cell)), rows = int(std::floor(bedbb.size().y() / cell));
    if (cols <= 0 || rows <= 0)
        return;

    // What a bed starts with: the bed outline's outside, and the regions no item may use.
    ExPolygons blocked = diff_ex(Polygons{bedbb.polygon()}, Polygons{Polygon(bedpts)});
    for (const ArrangePolygons *regions : {&params.excluded_regions, &params.nonprefered_regions})
        for (const ArrangePolygon &region : *regions)
            append(blocked, offset_ex(region.transformed_poly(), float(region.inflation)));
    const Raster blocked_raster = rasterize(union_ex(blocked), grid);

    std::vector<std::unique_ptr<Bed>> beds;
    const auto bed_at = [&](int idx) -> Bed & {
        while (int(beds.size()) <= idx) {
            beds.emplace_back(std::make_unique<Bed>(cols, rows));
            Bed &bed = *beds.back();
            bed.cells.take(blocked_raster, blocked_raster.ox, blocked_raster.oy);
            for (const ArrangePolygon &ap : fixed)
                if (ap.bed_idx == int(beds.size()) - 1) {
                    Raster raster = rasterize(fixed_shape(ap, params), grid);
                    if (raster.empty())
                        continue;
                    if (ap.is_wipe_tower && params.compacted_tower_growth >= 0) {
                        // The tower's polygon was grown compacted_tower_growth past its zone.
                        const BoundingBox bb = get_extents(ap.transformed_poly());
                        bed.rod_span         = std::make_pair(bb.min.y() + params.compacted_tower_growth, bb.max.y() - params.compacted_tower_growth);
                    }
                    if (ap.is_bed_exclusion)
                        bed.conditional.push_back({&ap, std::move(raster)});
                    else {
                        bed.cells.take(raster, raster.ox, raster.oy);
                        // Real objects, as packed before by an arrange mode, are what new items gather by.
                        if (!ap.is_virt_object)
                            bed.add_box(raster.ox, raster.oy, raster.ox + raster.w, raster.oy + raster.h);
                        bed.fixed.push_back(std::move(raster));
                        add_materials(bed, ap);
                    }
                }
        }
        return *beds[idx];
    };

    // Items are placed in units: a single item, or with group_similar, a block of rows and
    // columns of items with about the same footprint and the same materials.
    struct ItemShapes
    {
        std::vector<double> rotations;
        std::vector<Raster> rasters;
    };
    std::vector<ItemShapes> shapes(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        const ArrangePolygon &ap = items[i];
        // The item's own rotation, or with rotations allowed, the four that square its
        // narrowest bounding box with the bed.
        ItemShapes &sh = shapes[i];
        sh.rotations   = {ap.rotation};
        if (params.allow_rotations && !ap.keep_rotation) {
            const double base = MinAreaBoundigBox(ap.poly.contour, MinAreaBoundigBox::pcConvex).angle_to_X();
            sh.rotations      = {base, base + PI / 2, base + PI, base + 3 * PI / 2};
        }
        for (double rotation : sh.rotations)
            sh.rasters.push_back(rasterize(item_shape(ap, rotation, params), grid));
    }

    // An item that matches a unit's first item: with its rotations reordered so they line up.
    const auto similar = [&](size_t a, size_t b) -> std::optional<size_t> {
        const ArrangePolygon &ia = items[a], &ib = items[b];
        if (ia.priority != ib.priority || ia.bed_temp != ib.bed_temp || ia.filament_temp_type != ib.filament_temp_type ||
            (ia.extrude_ids != ib.extrude_ids && !(params.row_layout && params.allow_multi_materials_on_same_plate)) ||
            shapes[a].rotations.size() != shapes[b].rotations.size())
            return std::nullopt;
        const Raster &ra = shapes[a].rasters.front();
        if (ra.empty())
            return std::nullopt;
        const int count_a = cell_count(ra);
        for (size_t k = 0; k < shapes[b].rasters.size(); ++k) {
            const Raster &rb = shapes[b].rasters[k];
            if (!rb.empty() && std::abs(ra.w - rb.w) <= 1 && std::abs(ra.h - rb.h) <= 1 &&
                std::abs(count_a - cell_count(rb)) <= std::max(2, count_a * 3 / 100))
                return k;
        }
        return std::nullopt;
    };

    struct Unit
    {
        std::vector<size_t> items;
        double              area = 0.;
    };
    std::vector<Unit> units;
    {
        std::vector<bool> grouped(items.size(), false);
        for (size_t i = 0; i < items.size(); ++i) {
            if (grouped[i])
                continue;
            Unit unit;
            unit.items.push_back(i);
            if (params.group_similar)
                for (size_t j = i + 1; j < items.size(); ++j)
                    if (!grouped[j])
                        if (const std::optional<size_t> k = similar(i, j)) {
                            grouped[j] = true;
                            std::rotate(shapes[j].rotations.begin(), shapes[j].rotations.begin() + *k, shapes[j].rotations.end());
                            std::rotate(shapes[j].rasters.begin(), shapes[j].rasters.begin() + *k, shapes[j].rasters.end());
                            unit.items.push_back(j);
                        }
            for (size_t j : unit.items)
                unit.area += std::abs(items[j].poly.area());
            units.push_back(std::move(unit));
        }
    }

    // The packing order: priority first, as the arrange modes set it; then bed temperature, so
    // a bed's objects share it; then the largest units, which need room most.
    std::stable_sort(units.begin(), units.end(), [&](const Unit &ua, const Unit &ub) {
        const ArrangePolygon &ia = items[ua.items.front()], &ib = items[ub.items.front()];
        if (ia.priority != ib.priority)
            return ia.priority > ib.priority;
        if (ia.bed_temp != ib.bed_temp)
            return ia.bed_temp > ib.bed_temp;
        return ua.area > ub.area;
    });

    // The best spot on a bed for a raster: where the box around the bed's cluster of objects
    // grows the least, after sliding toward the bed's corner. The cluster
    // starts in the corner, which leaves the most room in one piece, and is moved to the
    // alignment point at the end.
    struct Spot
    {
        int       x = 0, y = 0;
        long long area = 0, dist = 0;
        bool operator<(const Spot &o) const { return std::tie(area, dist) < std::tie(o.area, o.dist); }
    };
    const auto best_spot = [&](const Bed &bed, const Raster &raster, const std::function<bool(int, int)> &clear) -> std::optional<Spot> {
        const auto ok = [&](int x, int y) { return bed.cells.fits(raster, x, y) && (!clear || clear(x, y)); };
        // A slide goes toward the corner.
        const int tx = 0, ty = 0;
        const auto slide = [&](int &x, int &y) {
            for (bool moved = true; moved;) {
                moved = false;
                if (x != tx && ok(x + (tx > x ? 1 : -1), y)) {
                    x += tx > x ? 1 : -1;
                    moved = true;
                }
                if (y != ty && ok(x, y + (ty > y ? 1 : -1))) {
                    y += ty > y ? 1 : -1;
                    moved = true;
                }
            }
        };
        const auto score = [&](int x, int y) {
            Spot s{x, y};
            int x0 = x, y0 = y, x1 = x + raster.w, y1 = y + raster.h;
            if (bed.cluster_x0 < bed.cluster_x1) {
                x0 = std::min(x0, bed.cluster_x0);
                y0 = std::min(y0, bed.cluster_y0);
                x1 = std::max(x1, bed.cluster_x1);
                y1 = std::max(y1, bed.cluster_y1);
            }
            s.area = (long long)(x1 - x0) * (y1 - y0);
            // Then reaching least high, then least far right, which packs a nearly full bed densest.
            s.dist = (long long)(y + raster.h) * (cols + 1) + x + raster.w;
            return s;
        };

        std::vector<std::pair<int, int>> candidates;
        if (bed.cluster_x0 < bed.cluster_x1) {
            for (const auto &[x0, y0, x1, y1] : bed.boxes) {
                const int w = raster.w, h = raster.h;
                for (const auto &c : {std::make_pair(x1, y0), std::make_pair(x1, y1 - h), std::make_pair(x0 - w, y0), std::make_pair(x0 - w, y1 - h),
                                      std::make_pair(x0, y1), std::make_pair(x1 - w, y1), std::make_pair(x0, y0 - h), std::make_pair(x1 - w, y0 - h)})
                    candidates.push_back(c);
            }
        } else
            candidates.emplace_back(tx, ty);

        // And the lowest, leftmost free spot, which finds the gaps away from the boxes' sides.
        {
            int x, y;
            if (!bed.cells.find(raster, x, y, clear))
                return std::nullopt;
            candidates.emplace_back(x, y);
        }

        std::optional<Spot> best;
        for (auto [x, y] : candidates) {
            if (!ok(x, y))
                continue;
            slide(x, y);
            const Spot s = score(x, y);
            if (!best || s < *best)
                best = s;
        }
        return best;
    };

    // Whether a unit's items are taller than the rod clearance, so they keep out of the rod's
    // span of a compacted prime tower, and the smallest gap they keep around them anyway.
    const auto rod_bound = [&](const std::vector<size_t> &unit_items) -> std::optional<coord_t> {
        if (params.compacted_tower_growth < 0)
            return std::nullopt;
        std::optional<coord_t> inflation;
        for (size_t i : unit_items)
            if (items[i].height > params.clearance_height_to_rod)
                inflation = std::min(inflation.value_or(items[i].inflation), items[i].inflation);
        return inflation;
    };
    // The rows a raster of such items, inflated by `inflation`, may not use on a bed, as the
    // check of the classic arranger and the slicer put it: the items themselves keep
    // clearance_dist_to_rod from the tower's zone in Y.
    const auto rod_rows = [&](const Bed &bed, coord_t inflation) -> std::optional<std::pair<int, int>> {
        if (!bed.rod_span)
            return std::nullopt;
        const double reach = std::max(0., scaled<double>(params.clearance_dist_to_rod) - double(inflation));
        // Open at both ends, so an item may touch the band's edges.
        return std::make_pair(grid.row(double(bed.rod_span->first) - reach + 1.), grid.row(double(bed.rod_span->second) + reach - 1.));
    };
    const auto in_rows = [](const Raster &raster, int cy, const std::pair<int, int> &rows_used) {
        for (int ry = std::max(0, rows_used.first - cy); ry < raster.h && cy + ry <= rows_used.second; ++ry)
            if (!raster.rows[ry].empty())
                return true;
        return false;
    };

    int packed = 0;
    if (params.row_layout) {
        // Blocks in rows. Each unit's items form a block of rows and columns, and the blocks go
        // into rows from the bed's corner: a row is as deep as its first block, and a later
        // block takes the shape that best fills what the row has left, beside the last block or
        // on top of it. Several row lengths are tried on each bed, and the one that places the
        // most items in the smallest bed-shaped box wins.
        struct Group
        {
            std::vector<size_t> items;
        };
        struct Layout
        {
            size_t k;
            int    count, c, w, h, pw, ph;
            // Whether each of its rows holds items of one set of filaments only.
            bool   one_colour_rows = true;
            // Filled column by column, which then makes each column one colour instead.
            bool   by_column = false;
            bool   complete() const { return count % c == 0; }
            // Complete rows first, then rows of one colour.
            int    untidy() const { return (complete() ? 0 : 2) + (one_colour_rows ? 0 : 1); }
        };
        struct Placement
        {
            size_t item, k;
            int    x, y;
            // The row and the column of the row its block is in.
            int    row = 0, col = 0;
        };
        struct Trial
        {
            std::vector<Placement> placed;
            std::vector<Group>     left;
            size_t                 unplaced = 0;
            long long              side = 0, area = 0, untidy = 0;
        };
        const auto pitch = [&](const Group &g, size_t k) {
            int pw = 0, ph = 0;
            for (size_t i : g.items) {
                pw = std::max(pw, shapes[i].rasters[k].w);
                ph = std::max(ph, shapes[i].rasters[k].h);
            }
            return std::make_pair(pw, ph);
        };
        // The shapes a group's block may take within max_w by max_h, with all of its items.
        const auto layouts = [&](const Group &g, int max_w, int max_h) {
            std::vector<Layout> out;
            const int           n = int(g.items.size());
            for (size_t k = 0; k < shapes[g.items.front()].rasters.size(); ++k) {
                const auto [pw, ph] = pitch(g, k);
                if (pw == 0 || ph == 0)
                    continue;
                for (int c = 1; c <= std::min(n, max_w / pw); ++c) {
                    const int r = (n + c - 1) / c;
                    if (r * ph <= max_h)
                        out.push_back({k, n, c, c * pw, r * ph, pw, ph});
                }
            }
            for (Layout &l : out) {
                const auto one_colour = [&](int run) {
                    for (int j = 1; j < n; ++j)
                        if (j % run != 0 && items[g.items[j]].extrude_ids != items[g.items[j - 1]].extrude_ids)
                            return false;
                    return true;
                };
                l.one_colour_rows = one_colour(l.c);
                if (!l.one_colour_rows && l.complete() && one_colour(n / l.c))
                    l.one_colour_rows = l.by_column = true;
            }
            return out;
        };

        std::vector<Group> queue;
        for (const Unit &unit : units) {
            Group g{unit.items};
            std::stable_sort(g.items.begin(), g.items.end(), [&](size_t a, size_t b) { return items[a].extrude_ids < items[b].extrude_ids; });
            queue.push_back(std::move(g));
        }
        // The deepest first, taking a group's block as square, so a row's blocks are about as deep
        // as one another.
        const auto depth = [&](const Group &g) {
            const auto [pw, ph] = pitch(g, 0);
            return g.items.size() == 1 ? double(ph) : std::sqrt(double(g.items.size()) * pw * ph);
        };
        std::stable_sort(queue.begin(), queue.end(), [&](const Group &a, const Group &b) {
            const ArrangePolygon &ia = items[a.items.front()], &ib = items[b.items.front()];
            return std::make_tuple(-ia.priority, -ia.bed_temp, -depth(a)) < std::make_tuple(-ib.priority, -ib.bed_temp, -depth(b));
        });

        for (int bed_idx = 0; bed_idx < MAX_NUM_PLATES && !queue.empty(); ++bed_idx) {
            if (params.stopcondition && params.stopcondition())
                break;
            Bed &bed = bed_at(bed_idx);
            int  min_w = 1;
            for (const Group &g : queue) {
                int w = cols;
                for (size_t k = 0; k < shapes[g.items.front()].rasters.size(); ++k)
                    if (const int pw = pitch(g, k).first; pw > 0)
                        w = std::min(w, pw);
                min_w = std::max(min_w, w);
            }
            const auto pack = [&](int width, int variant) {
                Trial              t;
                Bed                state = bed;
                int                x0 = cols, y0 = rows, x1 = 0, y1 = 0;
                std::vector<Group> remaining = queue;
                int row_idx = 0;
                for (int y = 0; y < rows && !remaining.empty(); ++row_idx) {
                    int row_h = 0, first_h = 0, x = 0, col_w = 0, col_top = 0, col_idx = -1;
                    for (size_t gi = 0; gi < remaining.size();) {
                        Group                &g     = remaining[gi];
                        const ArrangePolygon &first = items[g.items.front()];
                        if (!materials_fit(state, first, params)) {
                            ++gi;
                            continue;
                        }
                        const std::optional<coord_t>             rod_inflation = rod_bound(g.items);
                        const std::optional<std::pair<int, int>> rod           = rod_inflation ? rod_rows(state, *rod_inflation) : std::nullopt;
                        // The block of a layout, and whether it may lie at a spot.
                        Raster            block;
                        std::vector<Placement> slots;
                        const auto build = [&](const Layout &l) {
                            block   = Raster();
                            block.w = l.w;
                            block.h = l.h;
                            block.rows.resize(block.h);
                            slots.clear();
                            for (int j = 0; j < l.count; ++j) {
                                const Raster &r  = shapes[g.items[j]].rasters[l.k];
                                const int     per_col = l.count / l.c;
                                const int     col = l.by_column ? j / per_col : j % l.c, row = l.by_column ? j % per_col : j / l.c;
                                const int     bx = col * l.pw + (l.pw - r.w) / 2, by = row * l.ph + (l.ph - r.h) / 2;
                                slots.push_back({g.items[j], l.k, bx, by});
                                add_raster(block, r, bx, by);
                            }
                            normalize(block);
                        };
                        const auto ok = [&](int cx, int cy, int *next) {
                            if (!state.cells.fits(block, cx, cy, next))
                                return false;
                            if (rod && in_rows(block, cy, *rod))
                                return false;
                            return std::none_of(state.conditional.begin(), state.conditional.end(), [&](const Obstacle &o) {
                                return bed_exclusion_applies(first, *o.ap) && rasters_overlap(block, cx, cy, o.raster, o.raster.ox, o.raster.oy);
                            });
                        };
                        // The first spot at or after from_x on the row where the block fits within the limit.
                        const auto scan = [&](int from_x, int cy, int limit) {
                            for (int cx = from_x; cx + block.w <= std::min(cols, limit);) {
                                int next = cx + 1;
                                if (ok(cx, cy, &next))
                                    return cx;
                                cx = std::max(next, cx + 1);
                            }
                            return -1;
                        };

                        int    px = -1, py = y;
                        Layout chosen{};
                        if (row_h == 0) {
                            const int           n    = int(g.items.size());
                            std::vector<Layout> ls   = layouts(g, std::max(width, 1), rows - y);
                            int                 cmax = 0;
                            for (const Layout &l : ls)
                                cmax = std::max(cmax, l.c);
                            const auto key = [&](const Layout &l) {
                                if (variant == 0)
                                    // As long as the row, in complete rows when that is not much shorter.
                                    return std::make_tuple(l.c * 5 >= cmax * 3 ? l.untidy() : 3, -l.w, l.h);
                                // About as wide as deep.
                                return std::make_tuple(0, std::abs(l.w - l.h) + l.untidy() * l.pw, l.h);
                            };
                            std::stable_sort(ls.begin(), ls.end(), [&](const Layout &a, const Layout &b) { return key(a) < key(b); });
                            if (ls.size() > 3)
                                ls.resize(3);
                            // No shape holds them all: as many as the row length and the bed's depth take.
                            for (size_t k = 0; k < shapes[g.items.front()].rasters.size(); ++k) {
                                const auto [pw, ph] = pitch(g, k);
                                if (pw == 0 || ph == 0 || pw > cols)
                                    continue;
                                const int c = std::clamp(width / pw, 1, n), r = std::min((rows - y) / ph, (n + c - 1) / c);
                                if (r >= 1 && std::min(n, c * r) < n)
                                    ls.push_back({k, std::min(n, c * r), c, c * pw, r * ph, pw, ph});
                                else if (r >= 1 && ls.empty())
                                    ls.push_back({k, n, c, c * pw, r * ph, pw, ph});
                            }
                            for (const Layout &l : ls) {
                                build(l);
                                if (px = scan(0, y, std::max(width, l.w)); px >= 0) {
                                    chosen = l;
                                    break;
                                }
                            }
                            if (px >= 0) {
                                x       = px;
                                col_w   = chosen.w;
                                col_top = chosen.h;
                                ++col_idx;
                                row_h = first_h = chosen.h;
                            }
                        } else {
                            // On top of the last block, as wide as it allows.
                            std::vector<Layout> ls = layouts(g, col_w, row_h - col_top);
                            std::stable_sort(ls.begin(), ls.end(), [](const Layout &a, const Layout &b) {
                                return std::make_tuple(a.untidy(), -a.w) < std::make_tuple(b.untidy(), -b.w);
                            });
                            for (size_t li = 0; li < std::min<size_t>(ls.size(), 2) && px < 0; ++li) {
                                build(ls[li]);
                                int next;
                                if (ok(x, y + col_top, &next)) {
                                    px     = x;
                                    py     = y + col_top;
                                    chosen = ls[li];
                                }
                            }
                            if (px >= 0)
                                col_top += chosen.h;
                            else {
                                // Beside it, as deep as the row allows.
                                ls = layouts(g, width - (x + col_w), first_h * 5 / 4);
                                std::stable_sort(ls.begin(), ls.end(), [](const Layout &a, const Layout &b) {
                                    return std::make_tuple(a.untidy(), -a.h, a.w) < std::make_tuple(b.untidy(), -b.h, b.w);
                                });
                                for (size_t li = 0; li < std::min<size_t>(ls.size(), 2) && px < 0; ++li) {
                                    build(ls[li]);
                                    if (px = scan(x + col_w, y, width); px >= 0)
                                        chosen = ls[li];
                                }
                                if (px >= 0) {
                                    x       = px;
                                    col_w   = chosen.w;
                                    col_top = chosen.h;
                                    ++col_idx;
                                    row_h   = std::max(row_h, chosen.h);
                                }
                            }
                        }
                        if (px < 0) {
                            ++gi;
                            continue;
                        }
                        state.cells.take(block, px, py);
                        t.untidy += (long long)(chosen.untidy()) * chosen.count;
                        for (const Placement &slot : slots) {
                            add_materials(state, items[slot.item]);
                            t.placed.push_back({slot.item, slot.k, px + slot.x, py + slot.y, row_idx, col_idx});
                        }
                        x0 = std::min(x0, px);
                        y0 = std::min(y0, py);
                        x1 = std::max(x1, px + block.w);
                        y1 = std::max(y1, py + block.h);
                        g.items.erase(g.items.begin(), g.items.begin() + chosen.count);
                        if (g.items.empty())
                            remaining.erase(remaining.begin() + gi);
                        else
                            ++gi;
                    }
                    y += row_h > 0 ? row_h : 1;
                }
                for (const Group &g : remaining)
                    t.unplaced += g.items.size();
                t.left = std::move(remaining);
                if (!t.placed.empty()) {
                    // A block with a part row or mixed colours in a row costs up to a third of the box's side.
                    t.side = std::max((long long)(x1 - x0) * rows, (long long)(y1 - y0) * cols);
                    t.side += t.side * 12 * t.untidy / (100 * (long long)(t.placed.size()));
                    t.area = (long long)(x1 - x0) * (y1 - y0);
                }
                return t;
            };
            std::optional<Trial> best;
            constexpr int        widths = 24;
            for (int k = widths; k >= 1; --k) {
                const int width = min_w + int(std::lround(double(cols - min_w) * k / widths));
                for (int variant = 0; variant < 2; ++variant) {
                    Trial t = pack(width, variant);
                    if (!best || std::make_tuple(t.unplaced, t.side, t.area) < std::make_tuple(best->unplaced, best->side, best->area))
                        best = std::move(t);
                }
                if (min_w >= cols)
                    break;
            }
            if (!best || best->placed.empty()) {
                // Nothing more fits a bed that has no objects yet, so none will fit the next either.
                if (!bed.has_objects)
                    break;
                continue;
            }
            // Spread each row's columns to the group's right edge when that takes little, so the
            // rows end together. Rows do not overlap in Y, so only the bed can be in the way.
            {
                int right = 0, n_rows = 0;
                for (const Placement &pl : best->placed) {
                    right  = std::max(right, pl.x + shapes[pl.item].rasters[pl.k].w);
                    n_rows = std::max(n_rows, pl.row + 1);
                }
                const int max_gap = int(std::lround(scaled(8.) / cell));
                for (int row = 0; row < n_rows; ++row) {
                    int row_right = 0, n_cols = 0;
                    for (const Placement &pl : best->placed)
                        if (pl.row == row) {
                            row_right = std::max(row_right, pl.x + shapes[pl.item].rasters[pl.k].w);
                            n_cols    = std::max(n_cols, pl.col + 1);
                        }
                    const int extra = right - row_right;
                    if (n_cols < 2 || extra <= 0 || extra > max_gap * (n_cols - 1))
                        continue;
                    const auto shift = [&](const Placement &pl) { return int(std::lround(double(extra) * pl.col / (n_cols - 1))); };
                    const bool free  = std::all_of(best->placed.begin(), best->placed.end(), [&](const Placement &pl) {
                        if (pl.row != row)
                            return true;
                        const Raster &r = shapes[pl.item].rasters[pl.k];
                        return bed.cells.fits(r, pl.x + shift(pl), pl.y) && std::none_of(bed.conditional.begin(), bed.conditional.end(), [&](const Obstacle &o) {
                            return bed_exclusion_applies(items[pl.item], *o.ap) && rasters_overlap(r, pl.x + shift(pl), pl.y, o.raster, o.raster.ox, o.raster.oy);
                        });
                    });
                    if (free)
                        for (Placement &pl : best->placed)
                            if (pl.row == row)
                                pl.x += shift(pl);
                }
            }
            for (const Placement &pl : best->placed) {
                ArrangePolygon &ap     = items[pl.item];
                const Raster   &raster = shapes[pl.item].rasters[pl.k];
                bed.cells.take(raster, pl.x, pl.y);
                add_materials(bed, ap);
                bed.placed.push_back({pl.item, raster, pl.x, pl.y});
                ap.rotation    = shapes[pl.item].rotations[pl.k];
                ap.translation = Vec2crd(coord_t(std::llround((pl.x - raster.ox) * cell)), coord_t(std::llround((pl.y - raster.oy) * cell)));
                ap.bed_idx     = bed_idx;
                ap.itemid      = packed++;
                if (params.progressind)
                    params.progressind(unsigned(packed), ap.name);
                if (params.on_packed)
                    params.on_packed(ap);
            }
            queue = std::move(best->left);
        }
        for (const Group &g : queue)
            for (size_t i : g.items)
                items[i].bed_idx = UNARRANGED;
    } else
    for (const Unit &unit : units) {
        if (params.stopcondition && params.stopcondition())
            break;
        const ArrangePolygon &first = items[unit.items.front()];
        std::vector<size_t>   left  = unit.items;
        for (int bed_idx = 0; bed_idx < MAX_NUM_PLATES && !left.empty(); ++bed_idx) {
            Bed &bed = bed_at(bed_idx);
            if (!materials_fit(bed, first, params))
                continue;
            std::vector<const Obstacle *> conditional;
            for (const Obstacle &o : bed.conditional)
                if (bed_exclusion_applies(first, *o.ap))
                    conditional.push_back(&o);
            const std::optional<coord_t>             rod_inflation = rod_bound(unit.items);
            const std::optional<std::pair<int, int>> rod           = rod_inflation ? rod_rows(bed, *rod_inflation) : std::nullopt;

            // As many of the unit's items as fit on this bed, in one block, for each rotation;
            // a bed may take more than one block.
            while (!left.empty()) {
                const size_t n = left.size();
                struct Layout
                {
                    size_t k, count;
                    int    cols, pw, ph;
                };
                std::vector<Layout> layouts;
                for (size_t k = 0; k < shapes[left.front()].rasters.size(); ++k) {
                    int pw = 0, ph = 0;
                    for (size_t i : left) {
                        pw = std::max(pw, shapes[i].rasters[k].w);
                        ph = std::max(ph, shapes[i].rasters[k].h);
                    }
                    if (pw == 0 || ph == 0 || pw > cols || ph > rows)
                        continue;
                    // About as many items across as up, by length.
                    const int c = std::clamp(int(std::lround(std::sqrt(double(n) * ph / pw))), 1, std::min(int(n), cols / pw));
                    for (int r = int((n + c - 1) / c); r >= 1; --r)
                        layouts.push_back({k, std::min(n, size_t(c) * r), c, pw, ph});
                    for (int c2 = std::min(c, int(n)) - 1; c2 >= 1; --c2)
                        layouts.push_back({k, size_t(c2), c2, pw, ph});
                }
                std::stable_sort(layouts.begin(), layouts.end(), [](const Layout &a, const Layout &b) { return a.count > b.count; });

                // Each item's raster and its origin in the block.
                struct Slot
                {
                    size_t item;
                    int    x, y;
                };
                std::optional<Spot> best;
                std::vector<Slot>   best_slots;
                Raster              best_block;
                size_t              best_k = 0, best_count = 0;
                for (const Layout &l : layouts) {
                    if (best && l.count < best_count)
                        break;
                    std::vector<Slot> slots;
                    Raster            block;
                    block.w = std::min(int(l.count), l.cols) * l.pw;
                    block.h = int((l.count + l.cols - 1) / l.cols) * l.ph;
                    block.rows.resize(block.h);
                    for (size_t j = 0; j < l.count; ++j) {
                        const Raster &r = shapes[left[j]].rasters[l.k];
                        const int     x = int(j % l.cols) * l.pw + (l.pw - r.w) / 2, y = int(j / l.cols) * l.ph + (l.ph - r.h) / 2;
                        slots.push_back({left[j], x, y});
                        add_raster(block, r, x, y);
                    }
                    normalize(block);
                    const auto clear = conditional.empty() && !rod ? std::function<bool(int, int)>() : [&](int cx, int cy) {
                        return !(rod && in_rows(block, cy, *rod)) && std::none_of(conditional.begin(), conditional.end(), [&](const Obstacle *o) {
                            return rasters_overlap(block, cx, cy, o->raster, o->raster.ox, o->raster.oy);
                        });
                    };
                    if (const std::optional<Spot> s = best_spot(bed, block, clear); s && (!best || *s < *best)) {
                        best       = s;
                        best_slots = std::move(slots);
                        best_block = std::move(block);
                        best_k     = l.k;
                        best_count = l.count;
                    }
                }
                if (!best)
                    break;

                bed.cells.take(best_block, best->x, best->y);
                bed.add_box(best->x, best->y, best->x + best_block.w, best->y + best_block.h);
                for (const Slot &slot : best_slots) {
                    ArrangePolygon &ap     = items[slot.item];
                    const Raster   &raster = shapes[slot.item].rasters[best_k];
                    const int       cx = best->x + slot.x, cy = best->y + slot.y;
                    add_materials(bed, ap);
                    bed.placed.push_back({slot.item, raster, cx, cy});
                    ap.rotation    = shapes[slot.item].rotations[best_k];
                    ap.translation = Vec2crd(coord_t(std::llround((cx - raster.ox) * cell)), coord_t(std::llround((cy - raster.oy) * cell)));
                    ap.bed_idx     = bed_idx;
                    ap.itemid      = packed++;
                    if (params.progressind)
                        params.progressind(unsigned(packed), ap.name);
                    if (params.on_packed)
                        params.on_packed(ap);
                }
                left.erase(left.begin(), left.begin() + best_count);
            }
        }
        for (size_t i : left)
            items[i].bed_idx = UNARRANGED;
    }

    if (!params.do_final_align)
        return;

    // Move each bed's new items as a group toward the alignment point, as far as they can go.
    for (std::unique_ptr<Bed> &bed_ptr : beds) {
        Bed &bed = *bed_ptr;
        if (bed.placed.empty())
            continue;
        int x0 = cols, y0 = rows, x1 = 0, y1 = 0;
        for (const Bed::Placed &p : bed.placed) {
            x0 = std::min(x0, p.cx);
            y0 = std::min(y0, p.cy);
            x1 = std::max(x1, p.cx + p.raster.w);
            y1 = std::max(y1, p.cy + p.raster.h);
        }
        const int dx = int(std::lround(cols * params.align_center.x() - (x0 + x1) / 2.));
        const int dy = int(std::lround(rows * params.align_center.y() - (y0 + y1) / 2.));
        if (dx == 0 && dy == 0)
            continue;

        // The bed without the group, to try the group's moves on.
        BedCells without(cols, rows);
        without.take(blocked_raster, blocked_raster.ox, blocked_raster.oy);
        for (const Raster &raster : bed.fixed)
            without.take(raster, raster.ox, raster.oy);

        // Each item's rows to keep out of for a compacted tower's rod, if any.
        std::vector<std::optional<std::pair<int, int>>> rod(bed.placed.size());
        for (size_t i = 0; i < bed.placed.size(); ++i)
            if (const std::optional<coord_t> inflation = rod_bound({bed.placed[i].item}))
                rod[i] = rod_rows(bed, *inflation);

        const auto moves = [&](int sx, int sy) {
            for (size_t i = 0; i < bed.placed.size(); ++i) {
                const Bed::Placed &p = bed.placed[i];
                if (!without.fits(p.raster, p.cx + sx, p.cy + sy) || (rod[i] && in_rows(p.raster, p.cy + sy, *rod[i])))
                    return false;
                const ArrangePolygon &ap = items[p.item];
                if (std::any_of(bed.conditional.begin(), bed.conditional.end(), [&](const Obstacle &o) {
                        return bed_exclusion_applies(ap, *o.ap) && rasters_overlap(p.raster, p.cx + sx, p.cy + sy, o.raster, o.raster.ox, o.raster.oy);
                    }))
                    return false;
            }
            return true;
        };

        // The move that takes the group nearest the alignment point. Something in the way, such
        // as a prime tower and the clearance around it, may stop the whole move, so shorter ones
        // and ones along one axis further than the other are tried too.
        constexpr int steps = 16;
        std::optional<std::pair<int, int>> best;
        long long                          best_dist = 0;
        for (int i = steps; i >= 0; --i)
            for (int j = steps; j >= 0; --j) {
                const int       sx = int(std::lround(double(dx) * i / steps)), sy = int(std::lround(double(dy) * j / steps));
                const long long ex = dx - sx, ey = dy - sy, dist = ex * ex + ey * ey;
                if ((!best || dist < best_dist) && (sx != 0 || sy != 0) && moves(sx, sy)) {
                    best      = std::make_pair(sx, sy);
                    best_dist = dist;
                }
            }
        if (best)
            for (const Bed::Placed &p : bed.placed)
                items[p.item].translation += Vec2crd(coord_t(std::llround(best->first * cell)), coord_t(std::llround(best->second * cell)));
    }
}

}} // namespace Slic3r::arrangement
