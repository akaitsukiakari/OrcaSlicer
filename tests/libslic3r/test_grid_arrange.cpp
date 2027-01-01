#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <cmath>
#include <set>
#include <string>
#include <vector>

#include "libslic3r/Arrange.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/GridArrange.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/libslic3r.h"

using namespace Slic3r;
using namespace Slic3r::arrangement;
using Catch::Matchers::WithinAbs;

namespace {

Polygon rectangle(double w_mm, double h_mm)
{
    return Polygon({Point(0, 0), Point(scaled(w_mm), 0), Point(scaled(w_mm), scaled(h_mm)), Point(0, scaled(h_mm))});
}

ArrangePolygon item(const Polygon &outline)
{
    ArrangePolygon ap;
    ap.poly        = ExPolygon(outline);
    ap.extrude_ids = {1};
    return ap;
}

// A U open toward +X: w_mm wide and tall, with walls wall_mm thick. Its convex hull is the
// whole w_mm square.
ArrangePolygon u_shape(double w_mm, double wall_mm)
{
    const coord_t w = scaled(w_mm), t = scaled(wall_mm);
    const Polygon outline({Point(0, 0), Point(w, 0), Point(w, t), Point(t, t), Point(t, w - t), Point(w, w - t), Point(w, w), Point(0, w)});
    ArrangePolygon ap = item(rectangle(w_mm, w_mm));
    ap.footprint      = {ExPolygon(outline)};
    return ap;
}

Points bed(double w_mm, double h_mm) { return rectangle(w_mm, h_mm).points; }

ArrangeParams grid_params()
{
    ArrangeParams p;
    p.grid_engine = true;
    p.progressind = nullptr;
    return p;
}

ExPolygons placed(const ArrangePolygon &ap)
{
    ExPolygons shape = ap.footprint.empty() ? ExPolygons{ap.poly} : ap.footprint;
    for (ExPolygon &e : shape) {
        e.rotate(ap.rotation);
        e.translate(Point(ap.translation));
    }
    return shape;
}

double overlap(const ArrangePolygon &a, const ArrangePolygon &b) { return area(intersection_ex(placed(a), placed(b))); }

// Overlap below a thousandth of a square millimetre is clipping noise.
constexpr double no_area = 1e9;

} // namespace

TEST_CASE("The grid arranger keeps items on the bed and apart", "[GridArrange]")
{
    ArrangePolygons items;
    for (int i = 0; i < 12; ++i) {
        items.push_back(item(rectangle(20. + 7. * (i % 4), 15. + 9. * (i % 3))));
        items.back().inflation = scaled(1.);
    }
    arrange(items, {}, bed(200, 200), grid_params());

    const BoundingBox bedbb(bed(200, 200));
    for (size_t i = 0; i < items.size(); ++i) {
        REQUIRE(items[i].bed_idx == 0);
        CHECK(bedbb.contains(get_extents(placed(items[i]))));
        for (size_t j = i + 1; j < items.size(); ++j)
            CHECK_THAT(overlap(items[i], items[j]), WithinAbs(0., no_area));
    }
}

TEST_CASE("The grid arranger keeps the inflation between items", "[GridArrange]")
{
    ArrangePolygons items;
    for (int i = 0; i < 2; ++i) {
        items.push_back(item(rectangle(40, 40)));
        items.back().inflation = scaled(2.);
    }
    arrange(items, {}, bed(200, 200), grid_params());

    REQUIRE(items[0].bed_idx == 0);
    REQUIRE(items[1].bed_idx == 0);
    // 2 mm of inflation each, so at least 4 mm apart.
    const ExPolygons a = offset_ex(placed(items[0]), float(scaled(2.) - 10)), b = offset_ex(placed(items[1]), float(scaled(2.) - 10));
    CHECK_THAT(area(intersection_ex(a, b)), WithinAbs(0., no_area));
}

TEST_CASE("The grid arranger lays identical items out in rows", "[GridArrange]")
{
    // Nine 80 mm squares fill a 256 mm bed three by three.
    ArrangePolygons items;
    for (int i = 0; i < 9; ++i) {
        items.push_back(item(rectangle(80, 80)));
        items.back().inflation = scaled(1.);
    }
    arrange(items, {}, bed(256, 256), grid_params());

    std::set<coord_t> xs, ys;
    for (const ArrangePolygon &ap : items) {
        REQUIRE(ap.bed_idx == 0);
        xs.insert(ap.translation.x());
        ys.insert(ap.translation.y());
    }
    CHECK(xs.size() == 3);
    CHECK(ys.size() == 3);
}

TEST_CASE("The grid arranger fills the first bed before the next", "[GridArrange]")
{
    // Four 90 mm squares fit a 200 mm bed; the fifth goes to the next bed.
    ArrangePolygons items;
    for (int i = 0; i < 5; ++i)
        items.push_back(item(rectangle(90, 90)));
    arrange(items, {}, bed(200, 200), grid_params());

    CHECK(std::count_if(items.begin(), items.end(), [](const ArrangePolygon &ap) { return ap.bed_idx == 0; }) == 4);
    CHECK(std::count_if(items.begin(), items.end(), [](const ArrangePolygon &ap) { return ap.bed_idx == 1; }) == 1);
}

TEST_CASE("The grid arranger puts items in the concave part of a footprint", "[GridArrange]")
{
    // The U's hull fills nearly the whole bed, but the square fits in the U's opening.
    ArrangePolygons items{u_shape(120, 20), item(rectangle(60, 60))};
    arrange(items, {}, bed(125, 125), grid_params());

    REQUIRE(items[0].bed_idx == 0);
    CHECK(items[1].bed_idx == 0);
    CHECK_THAT(overlap(items[0], items[1]), WithinAbs(0., no_area));
}

TEST_CASE("The grid arranger uses the convex hull when there is no footprint", "[GridArrange]")
{
    ArrangePolygons items{u_shape(120, 20), item(rectangle(60, 60))};
    items[0].footprint.clear();
    arrange(items, {}, bed(125, 125), grid_params());

    CHECK(items[0].bed_idx != items[1].bed_idx);
}

TEST_CASE("The grid arranger places items in holes only when asked to", "[GridArrange]")
{
    // A 100 mm frame around a 70 mm hole, and a 40 mm square that fits only in the hole.
    ExPolygon frame(rectangle(100, 100));
    Polygon   hole = rectangle(70, 70);
    hole.translate(scaled(15.), scaled(15.));
    hole.reverse();
    frame.holes.push_back(hole);

    const auto arranged = [&](bool place_in_holes) {
        ArrangePolygons items{item(rectangle(100, 100)), item(rectangle(40, 40))};
        items[0].footprint = {frame};
        ArrangeParams params  = grid_params();
        params.place_in_holes = place_in_holes;
        arrange(items, {}, bed(105, 105), params);
        return items;
    };

    const ArrangePolygons inside = arranged(true);
    CHECK(inside[1].bed_idx == 0);
    CHECK_THAT(overlap(inside[0], inside[1]), WithinAbs(0., no_area));
    CHECK(arranged(false)[1].bed_idx == 1);
}

TEST_CASE("The grid arranger keeps items clear of fixed items", "[GridArrange]")
{
    ArrangePolygon tower = item(rectangle(60, 60));
    tower.translation    = Vec2crd(scaled(70.), scaled(70.));
    tower.bed_idx        = 0;
    tower.is_virt_object = true;
    tower.is_wipe_tower  = true;

    ArrangePolygons items;
    for (int i = 0; i < 6; ++i)
        items.push_back(item(rectangle(40, 40)));
    arrange(items, {tower}, bed(200, 200), grid_params());

    for (const ArrangePolygon &ap : items) {
        REQUIRE(ap.bed_idx == 0);
        CHECK_THAT(overlap(ap, tower), WithinAbs(0., no_area));
    }
}

TEST_CASE("The grid arranger keeps high and low temperature filaments on separate beds", "[GridArrange]")
{
    ArrangePolygons items;
    for (int i = 0; i < 4; ++i) {
        items.push_back(item(rectangle(30, 30)));
        items.back().filament_temp_type = i % 2 ? FilamentTempType::HighTemp : FilamentTempType::LowTemp;
    }
    arrange(items, {}, bed(200, 200), grid_params());

    for (const ArrangePolygon &a : items)
        for (const ArrangePolygon &b : items)
            if (a.filament_temp_type != b.filament_temp_type)
                CHECK(a.bed_idx != b.bed_idx);
}

TEST_CASE("The grid arranger leaves an item larger than the bed unarranged", "[GridArrange]")
{
    ArrangePolygons items{item(rectangle(250, 10))};
    arrange(items, {}, bed(200, 200), grid_params());

    CHECK(items[0].bed_idx == UNARRANGED);
}

TEST_CASE("The grid arranger centers a bed's items on the alignment point", "[GridArrange]")
{
    ArrangePolygons items{item(rectangle(40, 20))};
    arrange(items, {}, bed(200, 200), grid_params());

    REQUIRE(items[0].bed_idx == 0);
    const Vec2d center = unscaled(get_extents(placed(items[0])).center());
    // Within a cell or two of the bed's center.
    CHECK_THAT(center.x(), WithinAbs(100., 1.));
    CHECK_THAT(center.y(), WithinAbs(100., 1.));
}

TEST_CASE("The grid arranger moves a bed's items as near the alignment point as they can go", "[GridArrange]")
{
    // A wide obstacle in the middle stops every straight move from the corner to the center.
    ArrangePolygon obstacle = item(rectangle(120, 120));
    obstacle.translation    = Vec2crd(scaled(40.), scaled(40.));
    obstacle.bed_idx        = 0;
    obstacle.is_virt_object = true;
    obstacle.is_wipe_tower  = true;

    ArrangePolygons items{item(rectangle(40, 20))};
    arrange(items, {obstacle}, bed(200, 200), grid_params());

    REQUIRE(items[0].bed_idx == 0);
    CHECK_THAT(overlap(items[0], obstacle), WithinAbs(0., no_area));
    // Centered along one side of the obstacle rather than left in the corner.
    const Vec2d center = unscaled(get_extents(placed(items[0])).center());
    CHECK(std::min(std::abs(center.x() - 100.), std::abs(center.y() - 100.)) < 1.);
}

TEST_CASE("The grid arranger keeps tall items out of the rod's span of a compacted prime tower", "[GridArrange]")
{
    // The tower's zone spans Y 120..150; its polygon was grown 10 mm past it.
    ArrangePolygon tower = item(rectangle(50, 50));
    tower.translation    = Vec2crd(scaled(10.), scaled(110.));
    tower.bed_idx        = 0;
    tower.is_virt_object = true;
    tower.is_wipe_tower  = true;

    ArrangeParams params           = grid_params();
    params.compacted_tower_growth  = scaled(10.);
    params.clearance_height_to_rod = 26.f;
    params.clearance_dist_to_rod   = 41.f;

    ArrangePolygons items;
    for (int i = 0; i < 8; ++i) {
        items.push_back(item(rectangle(20, 20)));
        items.back().height = i % 2 ? 50. : 10.;
    }
    arrange(items, {tower}, bed(270, 270), params);

    for (const ArrangePolygon &ap : items) {
        REQUIRE(ap.bed_idx == 0);
        CHECK_THAT(overlap(ap, tower), WithinAbs(0., no_area));
        if (ap.height > params.clearance_height_to_rod) {
            const BoundingBox bb = get_extents(placed(ap));
            const double      y0 = unscaled<double>(bb.min.y()), y1 = unscaled<double>(bb.max.y());
            CHECK((y1 <= 120. - 41. + EPSILON || y0 >= 150. + 41. - EPSILON));
        }
    }
}

TEST_CASE("The grid arranger leaves sequential printing and belt printers to the classic arranger", "[GridArrange]")
{
    ArrangeParams params = grid_params();
    CHECK(grid_arrange_supports(params, bed(200, 200)));
    params.is_seq_print = true;
    CHECK_FALSE(grid_arrange_supports(params, bed(200, 200)));
    params.is_seq_print = false;
    params.is_belt      = true;
    CHECK_FALSE(grid_arrange_supports(params, bed(200, 200)));
}

TEST_CASE("The grid arranger keeps an item's rotation when told to, even with rotations allowed", "[GridArrange]")
{
    // A long bar along Y on a bed that is wide but short: it fits only turned a quarter.
    const auto arranged = [](bool keep_rotation) {
        ArrangePolygons items{item(rectangle(10, 150))};
        items[0].keep_rotation = keep_rotation;
        ArrangeParams params   = grid_params();
        params.allow_rotations = true;
        arrange(items, {}, bed(200, 100), params);
        return items[0];
    };

    const ArrangePolygon turned = arranged(false);
    REQUIRE(turned.bed_idx == 0);
    CHECK_THAT(std::abs(std::sin(turned.rotation)), WithinAbs(1., 1e-6));

    const ArrangePolygon kept = arranged(true);
    CHECK(kept.bed_idx == UNARRANGED);
    CHECK_THAT(kept.rotation, WithinAbs(0., 1e-9));
}

TEST_CASE("The grid arranger groups similar items into one block of rows and columns", "[GridArrange]")
{
    // Twenty items of 25 x 12 mm, half of them a few tenths larger, and five larger ones.
    ArrangePolygons items;
    for (int i = 0; i < 20; ++i)
        items.push_back(item(rectangle(i % 2 ? 25.3 : 25., i % 2 ? 12.2 : 12.)));
    for (int i = 0; i < 5; ++i)
        items.push_back(item(rectangle(60, 40)));
    for (ArrangePolygon &ap : items)
        ap.inflation = scaled(1.);
    ArrangeParams params = grid_params();
    params.group_similar = true;
    arrange(items, {}, bed(270, 270), params);

    // The small items sit on a grid: few distinct columns and rows, all filled but the last row.
    // Centers within a millimetre of each other are in the same column or row.
    const auto distinct = [](std::vector<coord_t> v) {
        std::sort(v.begin(), v.end());
        size_t n = 0;
        for (size_t i = 0; i < v.size(); ++i)
            if (i == 0 || v[i] - v[i - 1] > scaled(1.))
                ++n;
        return n;
    };
    std::vector<coord_t> cx, cy;
    for (int i = 0; i < 20; ++i) {
        REQUIRE(items[i].bed_idx == 0);
        const BoundingBox bb = get_extents(placed(items[i]));
        cx.push_back(bb.center().x());
        cy.push_back(bb.center().y());
    }
    const size_t columns = distinct(cx), rows = distinct(cy);
    CHECK(columns * rows >= 20);
    CHECK(columns * rows < 20 + columns);
    for (size_t i = 0; i < items.size(); ++i)
        for (size_t j = i + 1; j < items.size(); ++j)
            CHECK_THAT(overlap(items[i], items[j]), WithinAbs(0., no_area));
}

namespace {

ArrangeParams block_params()
{
    ArrangeParams p = grid_params();
    p.row_layout    = true;
    p.group_similar = true;
    return p;
}

BoundingBox extents_on_bed(const ArrangePolygons &items, int bed_idx)
{
    BoundingBox bb;
    for (const ArrangePolygon &ap : items)
        if (ap.bed_idx == bed_idx)
            bb.merge(get_extents(placed(ap)));
    return bb;
}

} // namespace

TEST_CASE("The block layout keeps items on the bed and apart", "[GridArrange]")
{
    ArrangePolygons items;
    for (int i = 0; i < 12; ++i) {
        items.push_back(item(rectangle(20. + 7. * (i % 4), 15. + 9. * (i % 3))));
        items.back().inflation = scaled(1.);
    }
    arrange(items, {}, bed(200, 200), block_params());

    const BoundingBox bedbb(bed(200, 200));
    for (size_t i = 0; i < items.size(); ++i) {
        REQUIRE(items[i].bed_idx == 0);
        CHECK(bedbb.contains(get_extents(placed(items[i]))));
        for (size_t j = i + 1; j < items.size(); ++j)
            CHECK(overlap(items[i], items[j]) < no_area);
    }
}

TEST_CASE("The block layout puts same-shape items of several filaments in one block, a filament to each line", "[GridArrange]")
{
    // Three filaments, four 20 mm squares of each, 2 mm apart: one block of twelve.
    ArrangePolygons items;
    for (int extruder = 1; extruder <= 3; ++extruder)
        for (int i = 0; i < 4; ++i) {
            items.push_back(item(rectangle(20, 20)));
            items.back().extrude_ids = {extruder};
            items.back().inflation   = scaled(1.);
        }
    arrange(items, {}, bed(200, 200), block_params());

    // Twelve 22 mm pitches, and a cell or so of slack on each.
    const BoundingBox bb = extents_on_bed(items, 0);
    CHECK(unscale<double>(bb.size().x()) * unscale<double>(bb.size().y()) < 12 * 23. * 23.);
    for (int extruder = 1; extruder <= 3; ++extruder) {
        std::set<int> xs, ys;
        for (const ArrangePolygon &ap : items)
            if (ap.extrude_ids.front() == extruder) {
                REQUIRE(ap.bed_idx == 0);
                xs.insert(int(std::lround(unscale<double>(ap.translation.x()))));
                ys.insert(int(std::lround(unscale<double>(ap.translation.y()))));
            }
        // The filament's four squares share a row or a column.
        CHECK(std::min(xs.size(), ys.size()) == 1);
    }
}

TEST_CASE("The block layout packs unlike items into a group shaped like the bed, not a strip", "[GridArrange]")
{
    ArrangePolygons items;
    for (int i = 0; i < 20; ++i) {
        items.push_back(item(rectangle(14. + (i * 37) % 45, 12. + (i * 23) % 41)));
        items.back().inflation = scaled(1.);
    }
    arrange(items, {}, bed(270, 270), block_params());

    for (const ArrangePolygon &ap : items)
        REQUIRE(ap.bed_idx == 0);
    const BoundingBox bb   = extents_on_bed(items, 0);
    const double      w    = unscale<double>(bb.size().x()), h = unscale<double>(bb.size().y());
    CHECK(std::max(w, h) / std::min(w, h) < 1.4);
}

TEST_CASE("The block layout keeps items clear of fixed items and fills the next bed with what is left", "[GridArrange]")
{
    ArrangePolygon tower = item(rectangle(35, 35));
    tower.is_virt_object = true;
    tower.translation    = Vec2crd(scaled(230.), scaled(230.));
    tower.bed_idx        = 0;

    ArrangePolygons items;
    for (int i = 0; i < 30; ++i) {
        items.push_back(item(rectangle(60, 45)));
        items.back().inflation = scaled(1.);
    }
    arrange(items, {tower}, bed(270, 270), block_params());

    int on_first = 0, on_second = 0;
    for (const ArrangePolygon &ap : items) {
        on_first += ap.bed_idx == 0;
        on_second += ap.bed_idx == 1;
        if (ap.bed_idx == 0)
            CHECK(overlap(ap, tower) < no_area);
    }
    CHECK(on_first >= 16);
    CHECK(on_first + on_second == 30);
    CHECK(on_second > 0);
}

TEST_CASE("Objects of filaments that may not share a plate share it once any materials are allowed together", "[GridArrange]")
{
    // Three long bars and four small hooks of another filament, beside a prime tower.
    ArrangePolygons items;
    for (int i = 0; i < 7; ++i) {
        items.push_back(item(i < 3 ? rectangle(235, 17) : rectangle(11, 27)));
        items.back().inflation          = scaled(1.);
        items.back().extrude_ids        = {i < 3 ? 1 : 2};
        items.back().filament_temp_type = FilamentTempType::LowTemp;
    }
    ArrangePolygon tower = item(rectangle(35, 35));
    tower.is_virt_object = true;
    tower.is_wipe_tower  = true;
    tower.translation    = Vec2crd(scaled(220.), scaled(220.));
    tower.bed_idx        = 0;
    ArrangePolygons fixed{tower};

    ArrangeParams params = block_params();
    SECTION("high and low temperatures")
    {
        for (int i = 0; i < 3; ++i)
            items[i].filament_temp_type = FilamentTempType::HighTemp;
    }
    SECTION("one material per plate") { params.allow_multi_materials_on_same_plate = false; }

    const auto on_first = [](const ArrangePolygons &arranged) {
        return std::count_if(arranged.begin(), arranged.end(), [](const ArrangePolygon &ap) { return ap.bed_idx == 0; });
    };
    ArrangePolygons kept_apart = items;
    arrange(kept_apart, fixed, bed(270, 270), params);
    CHECK(on_first(kept_apart) < 7);

    allow_any_materials_together(items, fixed, params);
    arrange(items, fixed, bed(270, 270), params);
    CHECK(on_first(items) == 7);
    for (const ArrangePolygon &ap : items)
        CHECK(overlap(ap, tower) < no_area);
}

TEST_CASE("The mesh footprint covers a mesh's projection closely", "[GridArrange]")
{
    const indexed_triangle_set cube = its_make_cube(30., 20., 10.);
    Transform3d                trafo = Transform3d::Identity();
    trafo.translate(Vec3d(5., 7., 0.));
    const ExPolygons footprint = mesh_footprint({{&cube, trafo}});

    Polygon projection = rectangle(30, 20);
    projection.translate(scaled<coord_t>(5.), scaled<coord_t>(7.));
    CHECK(area(diff_ex(Polygons{projection}, to_polygons(footprint))) < no_area);
    // At most about three 0.1 mm cells past the 100 mm of outline.
    CHECK(area(footprint) < std::abs(projection.area()) + scaled<double>(100.) * scaled<double>(0.35));
}
