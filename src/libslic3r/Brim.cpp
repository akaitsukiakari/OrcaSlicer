#include "BoundingBox.hpp"
#include "BrimEarsPoint.hpp"
#include "ClipperUtils.hpp"
#include "EdgeGrid.hpp"
#include "ExclusionVolumeGeometry.hpp"
#include "ExPolygon.hpp"
#include "Flow.hpp"
#include "Geometry.hpp"
#include "ExtrusionEntity.hpp"
#include "Layer.hpp"
#include "Point.hpp"
#include "ObjectID.hpp"
#include "Polygon.hpp"
#include "Line.hpp"
#include "MultiPoint.hpp"
#include "Polyline.hpp"
#include "Print.hpp"
#include "PrintBase.hpp"
#include "ShortestPath.hpp"
#include "libslic3r.h"
#include "PrintConfig.hpp"
#include "MaterialType.hpp"
#include "Model.hpp"
#include "Support/SupportCommon.hpp"
#include <algorithm>
#include <cstddef>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <numeric>
#include <optional>
#include <map>
#include <string>
#include <tbb/parallel_for.h>

#include <boost/log/trivial.hpp>
#include <utility>
#include <vector>
#include "Config.hpp"
#include "ExtrusionEntityCollection.hpp"
#include "MultiMaterialSegmentation.hpp"
#include "Surface.hpp"
#include "SurfaceCollection.hpp"
#include "TriangleMesh.hpp"
#include "TriangleSelector.hpp"
#include "Utils.hpp"

#ifndef NDEBUG
    // #define BRIM_DEBUG_TO_SVG
#endif

#if defined(BRIM_DEBUG_TO_SVG)
    #include "SVG.hpp"
#endif

namespace Slic3r {

static coord_t brim_exclusion_clearance(const Flow &flow)
{
    const coord_t width_spacing_delta = std::max<coord_t>(0, flow.scaled_width() - flow.scaled_spacing());
    return (width_spacing_delta + 1) / 2 + coord_t(SCALED_EPSILON);
}

static bool combine_object_brims(const Print &print)
{
    const bool has_per_object_skirt_or_shield = print.config().skirt_type == stPerObject &&
                                                 (print.has_skirt() || print.has_infinite_skirt());
    return print.config().combine_brims.value && !has_per_object_skirt_or_shield &&
           print.config().print_sequence != PrintSequence::ByObject;
}

static void append_and_translate(ExPolygons &dst, const ExPolygons &src, const PrintInstance &instance) {
    size_t dst_idx = dst.size();
    expolygons_append(dst, src);

    Point instance_shift = instance.shift_without_plate_offset();
    for (; dst_idx < dst.size(); ++dst_idx)
        dst[dst_idx].translate(instance_shift);
}
// Orca: Translate the brim area into print coordinates and store it per instance.
static void append_and_translate(const ExPolygons& src, const PrintInstance& instance,
    size_t instance_idx, std::map<ObjectInstanceID, ExPolygons>& brimAreaMap) {
    ExPolygons srcShifted = src;
    Point instance_shift = instance.shift_without_plate_offset();
    for (ExPolygon& expoly : srcShifted)
        expoly.translate(instance_shift);
    expolygons_append(brimAreaMap[{ instance.print_object->id(), instance_idx }], std::move(srcShifted));
}

static void append_and_translate(Polygons &dst, const Polygons &src, const PrintInstance &instance) {
    size_t dst_idx = dst.size();
    polygons_append(dst, src);
    Point instance_shift = instance.shift_without_plate_offset();
    for (; dst_idx < dst.size(); ++dst_idx)
        dst[dst_idx].translate(instance_shift);
}

//ORCA: Brim can follow the post-EFC outline when enabled.
static bool use_brim_efc_outline(const PrintObject &object)
{
    return object.config().brim_use_efc_outline.value
        && object.config().elefant_foot_compensation.value > 0.
        && object.config().elefant_foot_compensation_layers.value > 0
        && object.config().raft_layers.value == 0;
}

//ORCA: Helper for projecting painted ears to the EFC outline.
static bool closest_point_on_expolygons(const ExPolygons &polygons, const Point &from, Point &closest_out)
{
    double min_dist2 = std::numeric_limits<double>::max();
    bool found = false;

    for (const ExPolygon &poly : polygons) {
        for (int i = 0; i < poly.num_contours(); ++i) {
            const Lines lines = poly.contour_or_hole(i).lines();
            for (const Line &line : lines) {
                Point candidate;
                const double dist2 = line.distance_to_squared(from, &candidate);
                if (dist2 < min_dist2) {
                    min_dist2 = dist2;
                    closest_out = candidate;
                    found = true;
                }
            }
        }
    }
    return found;
}

//ORCA: Helper for matching painted ears to their original island before EFC projection.
static int find_containing_expolygon_index(const ExPolygons &polygons, const Point &from)
{
    for (size_t idx = 0; idx < polygons.size(); ++idx) {
        if (polygons[idx].contains(from))
            return int(idx);
    }
    return -1;
}

//ORCA: Keep painted ear projection on the matching island when using EFC outline.
static bool closest_point_on_matching_island(const ExPolygons &raw_outline, const ExPolygons &efc_outline, const Point &from, Point &closest_out)
{
    const int island_idx = find_containing_expolygon_index(raw_outline, from);
    if (island_idx >= 0) {
        ExPolygons island_outline = intersection_ex(efc_outline, raw_outline[island_idx]);
        if (!island_outline.empty())
            return closest_point_on_expolygons(island_outline, from, closest_out);
    }
    return closest_point_on_expolygons(efc_outline, from, closest_out);
}

//ORCA: Use post-processed first-layer slices (including EFC) for brim outline.
// Returns ExPolygons of the bottom layer after all first-layer modifiers
// (including elephant foot compensation, if enabled) have been applied.
static ExPolygons get_print_object_bottom_layer_expolygons(const PrintObject &print_object)
{
    ExPolygons ex_polygons;
    for (LayerRegion *region : print_object.layers().front()->regions())
        Slic3r::append(ex_polygons, closing_ex(region->slices.surfaces, float(SCALED_EPSILON)));
    return ex_polygons;
}
//BBS adhesion coefficients from print object class
double getadhesionCoeff(const PrintObject* printObject)
{
    auto& insts = printObject->instances();
    auto objectVolumes = insts[0].model_instance->get_object()->volumes;

    auto print = printObject->print();
    std::vector<size_t> extrudersFirstLayer;
    auto firstLayerRegions = printObject->layers().front()->regions();
    if (!firstLayerRegions.empty()) {
        for (const LayerRegion* regionPtr : firstLayerRegions) {
            if (regionPtr->has_extrusions())
                extrudersFirstLayer.push_back(regionPtr->region().extruder(frExternalPerimeter));
        }
    }
    double adhesionCoeff = 1;
    for (const ModelVolume* modelVolume : objectVolumes) {
        if (modelVolume->is_precise_seam()) continue; // non-printing helper geometry
        for (auto iter = extrudersFirstLayer.begin(); iter != extrudersFirstLayer.end(); iter++) {
            if (modelVolume->extruder_id() == *iter) {
                if (Model::extruderParamsMap.find(modelVolume->extruder_id()) != Model::extruderParamsMap.end()) {
                    std::string filament_type = Model::extruderParamsMap.at(modelVolume->extruder_id()).materialName;
                    double adhesion_coefficient = 1.0; // Default value
                    MaterialType::get_adhesion_coefficient(filament_type, adhesion_coefficient);
                    adhesionCoeff = adhesion_coefficient;
                }
            }
        }
    }

    return adhesionCoeff;
   /*
   def->enum_values.push_back("PLA");
   def->enum_values.push_back("PET");
   def->enum_values.push_back("ABS");
   def->enum_values.push_back("ASA");
   def->enum_values.push_back("TPU");//BBS
   def->enum_values.push_back("FLEX");
   def->enum_values.push_back("HIPS");
   def->enum_values.push_back("EDGE");
   def->enum_values.push_back("NGEN");
   def->enum_values.push_back("NYLON");
   def->enum_values.push_back("PVA");
   def->enum_values.push_back("PC");
   def->enum_values.push_back("PP");
   def->enum_values.push_back("PEI");
   def->enum_values.push_back("PEEK");
   def->enum_values.push_back("PEKK");
   def->enum_values.push_back("POM");
   def->enum_values.push_back("PSU");
   def->enum_values.push_back("PVDF");
   def->enum_values.push_back("SCAFF");
   */
}

// BBS: second moment of area of a polygon
bool compSecondMoment(Polygon poly, Vec2d& sm)
{
    if (poly.is_clockwise())
        poly.make_counter_clockwise();

    sm = Vec2d(0., 0.);
    if (poly.points.size() >= 3) {
        Vec2d p1 = poly.points.back().cast<double>();
        for (const Point& p : poly.points) {
            Vec2d p2 = p.cast<double>();
            double a = cross2(p1, p2);

            sm += Vec2d((p1.y() * p1.y() + p1.y() * p2.y() + p2.y() * p2.y()), (p1.x() * p1.x() + p1.x() * p2.x() + p2.x() * p2.x())) * a / 12;
            p1 = p2;
        }
        return true;
    }
    return false;
}
// BBS: properties of an expolygon
struct ExPolyProp
{
    double aera = 0;
    Vec2d  centroid;
    Vec2d  secondMomentOfAreaRespectToCentroid;

};
// BBS: second moment of area of an expolyon
bool compSecondMoment(const ExPolygon& expoly, ExPolyProp& expolyProp)
{
    double aera = expoly.contour.area();
    Vec2d cent = expoly.contour.centroid().cast<double>() * aera;
    Vec2d sm;
    if (!compSecondMoment(expoly.contour, sm))
        return false;

    for (auto& hole : expoly.holes) {
        double a = hole.area();
        aera += hole.area();
        cent += hole.centroid().cast<double>() * a;
        Vec2d smh;
        if (compSecondMoment(hole, smh))
            sm += -smh;
    }

    cent = cent / aera;
    sm = sm - Vec2d(cent.y() * cent.y(), cent.x() * cent.x()) * aera;
    expolyProp.aera = aera;
    expolyProp.centroid = cent;
    expolyProp.secondMomentOfAreaRespectToCentroid = sm;
    return true;
}

// BBS: second moment of area of expolygons
bool compSecondMoment(const ExPolygons& expolys, double& smExpolysX, double& smExpolysY)
{
    if (expolys.empty()) return false;
    std::vector<ExPolyProp> props;
    for (const ExPolygon& expoly : expolys) {
        ExPolyProp prop;
        if (compSecondMoment(expoly, prop))
            props.push_back(prop);
    }
    if (props.empty())
        return false;
    double totalArea = 0.;
    Vec2d staticMoment(0., 0.);
    for (const ExPolyProp& prop : props) {
        totalArea += prop.aera;
        staticMoment += prop.centroid * prop.aera;
    }
    double totalCentroidX = staticMoment.x() / totalArea;
    double totalCentroidY = staticMoment.y() / totalArea;

    smExpolysX = 0;
    smExpolysY = 0;
    for (const ExPolyProp& prop : props) {
        double deltaX = prop.centroid.x() - totalCentroidX;
        double deltaY = prop.centroid.y() - totalCentroidY;
        smExpolysX += prop.secondMomentOfAreaRespectToCentroid.x() + prop.aera * deltaY * deltaY;
        smExpolysY += prop.secondMomentOfAreaRespectToCentroid.y() + prop.aera * deltaX * deltaX;
    }

    return true;
}
//BBS: config brimwidth by group of volumes
double configBrimWidthByVolumeGroups(double adhesion, double maxSpeed, const std::vector<ModelVolume*> modelVolumePtrs, const ExPolygons& expolys, double &groupHeight)
{
    // height of a group of volumes
    double height = 0;
    BoundingBoxf3 mergedBbx;
    for (const auto& modelVolumePtr : modelVolumePtrs) {
        if (modelVolumePtr->is_model_part()) {
            Slic3r::Transform3d t;
            if (modelVolumePtr->get_object()->instances.size() > 0)
                t = modelVolumePtr->get_object()->instances.front()->get_matrix() * modelVolumePtr->get_matrix();
            else
                t = modelVolumePtr->get_matrix();
            auto bbox = modelVolumePtr->mesh().transformed_bounding_box(t);
            mergedBbx.merge(bbox);
        }
    }
    auto bbox_size = mergedBbx.size();
    height = bbox_size(2);
    groupHeight = height;
    // second moment of the expolygons of the first layer of the volume group
    double Ixx = -1.e30, Iyy = -1.e30;
    if (!expolys.empty()) {
        if (!compSecondMoment(expolys, Ixx, Iyy))
            Ixx = Iyy = -1.e30;
    }
    Ixx = Ixx * SCALING_FACTOR * SCALING_FACTOR * SCALING_FACTOR * SCALING_FACTOR;
    Iyy = Iyy * SCALING_FACTOR * SCALING_FACTOR * SCALING_FACTOR * SCALING_FACTOR;

    // bounding box of the expolygons of the first layer of the volume
    BoundingBox bbox2;
    for (const auto& expoly : expolys)
        bbox2.merge(get_extents(expoly.contour));
    const double& bboxX = bbox2.size()(0);
    const double& bboxY = bbox2.size()(1);
    double thermalLength = sqrt(bboxX * bboxX + bboxY * bboxY) * SCALING_FACTOR;
    double thermalLengthRef = Model::getThermalLength(modelVolumePtrs);

    double height_to_area = std::max(height / Ixx * (bbox2.size()(1) * SCALING_FACTOR), height / Iyy * (bbox2.size()(0) * SCALING_FACTOR)) * height / 1920;
    double brim_width = adhesion * std::min(std::min(std::max(height_to_area * maxSpeed, thermalLength * 8. / thermalLengthRef * std::min(height, 30.) / 30.), 18.), 1.5 * thermalLength);
    // small brims are omitted
    if (brim_width < 5 && brim_width < 1.5 * thermalLength)
        brim_width = 0;
    // large brims are omitted
    if (brim_width > 18) brim_width = 18.;

    return brim_width;
}

namespace {

// ORCA: position at arc length a along the closed contour, interpolated inside one segment.
Vec2d point_at_arc(const Points &pts, const std::vector<double> &cum, double perimeter, double a)
{
    const size_t n = pts.size();
    a = std::fmod(a, perimeter);
    if (a < 0.)
        a += perimeter;
    // cum[k] <= a < cum[k + 1]. Segment lengths are positive, duplicates were dropped.
    size_t k = size_t(std::upper_bound(cum.begin(), cum.end(), a) - cum.begin()) - 1;
    if (k >= n)
        k = n - 1;
    const double t = (a - cum[k]) / (cum[k + 1] - cum[k]);
    return pts[k].cast<double>() * (1. - t) + pts[(k + 1) % n].cast<double>() * t;
}

} // namespace

// ORCA: Detect mouse ear positions on one closed contour. Coordinates and ear_detection_length are scaled.
// The turn at a vertex is measured over a window of ear_detection_length of arc length per side, doubled
// while the outline keeps curving, so a corner is accepted once its turn saturates. Outer contours take
// convex corners, inner contours concave ones; candidates on the same corner collapse to the sharpest.
Points make_brim_ear_points(const Polygon &contour, coord_t ear_detection_length,
                            coordf_t brim_ears_max_angle, bool is_outer_brim)
{
    Points ears;
    if (contour.points.size() < 3 || contour.length() <= 0 || brim_ears_max_angle <= 0)
        return ears;

    const coordf_t angle_threshold = (180 - brim_ears_max_angle) * PI / 180.0;
    const double   cos_threshold   = cos(std::nextafter(angle_threshold, +INFINITY));
    const double   L               = double(ear_detection_length);

    // ORCA: drop points closer than 1 um to the previous kept one, so no segment has zero length.
    const double        min_dist2 = 1000. * 1000.;
    Points              pts;
    std::vector<size_t> index_map;
    pts.reserve(contour.points.size());
    index_map.reserve(contour.points.size());
    for (size_t i = 0; i < contour.points.size(); ++i) {
        if (!pts.empty() && (contour.points[i] - pts.back()).cast<double>().squaredNorm() < min_dist2)
            continue;
        pts.push_back(contour.points[i]);
        index_map.push_back(i);
    }
    const size_t n = pts.size();
    if (n < 3)
        return ears;

    // Cumulative arc length of every vertex, used as the position of a candidate along the closed contour.
    std::vector<double> cum(n + 1, 0.0);
    for (size_t i = 0; i < n; ++i)
        cum[i + 1] = cum[i] + (pts[(i + 1) % n] - pts[i]).cast<double>().norm();
    const double perimeter = cum[n];
    if (perimeter <= 0.)
        return ears;

    struct Candidate {
        size_t idx;
        double dot;
        double arc;
        double scale;
    };
    std::vector<Candidate> candidates;

    // ORCA: window ladder L, 2L, 4L..., capped at 16L and at perimeter/8 so a window cannot reach the far side.
    std::vector<double> scales;
    if (L > 0.) {
        const double s_max = std::min(16.0 * L, perimeter / 8.0);
        for (double s = L;; s *= 2.) {
            scales.push_back(std::min(s, s_max));
            if (s >= s_max)
                break;
        }
    }

    for (size_t i = 0; i < n; ++i) {
        const Vec2d pi = pts[i].cast<double>();
        if (L == 0.) {
            // ORCA: zero window, measure the turn at the vertex itself.
            const Vec2d a = pi - pts[(i + n - 1) % n].cast<double>();
            const Vec2d b = pts[(i + 1) % n].cast<double>() - pi;
            if (a.squaredNorm() == 0. || b.squaredNorm() == 0.)
                continue;
            if (is_outer_brim ? cross2(a, b) <= 0. : cross2(a, b) >= 0.)
                continue;
            const double dot = a.normalized().dot(b.normalized());
            if (dot < cos_threshold)
                candidates.push_back({i, dot, cum[i], 0.});
            continue;
        }
        for (size_t m = 0; m < scales.size(); ++m) {
            const double s      = scales[m];
            const double s_next = std::min(2.0 * s, perimeter / 4.0); // lookahead window, kept off the far side
            const Vec2d  a      = pi - point_at_arc(pts, cum, perimeter, cum[i] - s);
            const Vec2d  b      = point_at_arc(pts, cum, perimeter, cum[i] + s) - pi;
            if (a.squaredNorm() == 0. || b.squaredNorm() == 0.)
                continue;
            const Vec2d  ua    = a.normalized();
            const Vec2d  ub    = b.normalized();
            const double cross = cross2(ua, ub);
            if (is_outer_brim ? cross <= 0. : cross >= 0.)
                continue;
            const double dot = ua.dot(ub);
            if (dot >= cos_threshold)
                continue;
            const double turn = std::abs(std::atan2(cross, dot));
            if (turn == 0.)
                continue;
            // ORCA: a corner is saturated once twice the window sees no more turning; a straight leg or an
            // arc keeps turning, so the 1.5 ratio rejects it. The last rung of the ladder cannot grow any
            // further, so its turn is final: the lookahead from there reaches the neighbouring corner on a
            // small part and would otherwise reject every corner on it.
            if (m + 1 < scales.size()) {
                double      next_turn = turn;
                const Vec2d a_next    = pi - point_at_arc(pts, cum, perimeter, cum[i] - s_next);
                const Vec2d b_next    = point_at_arc(pts, cum, perimeter, cum[i] + s_next) - pi;
                if (a_next.squaredNorm() > 0. && b_next.squaredNorm() > 0.) {
                    const Vec2d ua_next = a_next.normalized();
                    const Vec2d ub_next = b_next.normalized();
                    next_turn = std::abs(std::atan2(cross2(ua_next, ub_next), ua_next.dot(ub_next)));
                }
                if (next_turn > 1.5 * turn)
                    continue;
            }
            candidates.push_back({i, dot, cum[i], s});
            break;
        }
    }

    // ORCA: take the most local candidate first (smallest window, i.e. the corner centre), then the sharpest,
    // drop everything on the same corner, repeat. Chaining neighbours would swallow a curved contour.
    const double fallback_suppress = double(std::max<coord_t>(1, scale_(0.01))); // 0.01 mm when there is no window
    while (!candidates.empty()) {
        size_t best = 0;
        for (size_t c = 1; c < candidates.size(); ++c) {
            const Candidate &cc = candidates[c];
            const Candidate &cb = candidates[best];
            if (cc.scale < cb.scale ||
                (cc.scale == cb.scale && (cc.dot < cb.dot ||
                 (cc.dot == cb.dot && cc.idx < cb.idx))))
                best = c;
        }
        const Candidate picked = candidates[best];
        ears.emplace_back(contour.points[index_map[picked.idx]]);
        // ORCA: suppress within twice the window that detected the ear, taking the wider of the two windows: a
        // candidate whose window already reaches the picked ear measured the same corner, which otherwise leaves
        // a duplicate beside a corner that meets a curve. Capped at perimeter/8 so a small part keeps every ear.
        std::vector<Candidate> remaining;
        remaining.reserve(candidates.size() - 1);
        for (size_t c = 0; c < candidates.size(); ++c) {
            if (c == best)
                continue;
            const double ds = std::abs(candidates[c].arc - picked.arc);
            const double suppress_distance =
                L > 0. ? std::min(2.0 * std::max(picked.scale, candidates[c].scale), perimeter / 8.0)
                       : fallback_suppress;
            if (std::min(ds, perimeter - ds) > suppress_distance)
                remaining.push_back(candidates[c]);
        }
        candidates = std::move(remaining);
    }
    return ears;
}

// Generate ears
// Ported from SuperSlicer: https://github.com/supermerill/SuperSlicer/blob/45d0532845b63cd5cefe7de7dc4ef0e0ed7e030a/src/libslic3r/Brim.cpp#L1116
static ExPolygons make_brim_ears_auto(const ExPolygons& obj_expoly, coord_t size_ear, coord_t ear_detection_length,
                                      coordf_t brim_ears_max_angle, bool is_outer_brim) {
    ExPolygons mouse_ears_ex;
    if (size_ear <= 0) {
        return mouse_ears_ex;
    }
    // Detect places to put ears
    Points pt_ears;
    for (const ExPolygon &poly : obj_expoly)
        append(pt_ears, make_brim_ear_points(poly.contour, ear_detection_length, brim_ears_max_angle, is_outer_brim));

    // Then add ears
    // create ear pattern
    Polygon point_round;
    for (size_t i = 0; i < POLY_SIDE_COUNT; i++) {
        double angle = (2.0 * PI * i) / POLY_SIDE_COUNT;
        point_round.points.emplace_back(size_ear * cos(angle), size_ear * sin(angle));
    }

    // create ears
    for (Point &pt : pt_ears) {
        mouse_ears_ex.emplace_back();
        mouse_ears_ex.back().contour = point_round;
        mouse_ears_ex.back().contour.translate(pt);
    }

    return mouse_ears_ex;
}

static ExPolygons make_brim_ears(const PrintObject* object)
{
    ExPolygons mouse_ears_ex;
    BrimPoints brim_ear_points = object->model_object()->brim_points;
    if (brim_ear_points.size() <= 0) {
        return mouse_ears_ex;
    }
    //ORCA: Painted ears follow the EFC-adjusted outline when enabled, while
    // preserving their position along the selected outline segment.
    const bool use_efc_outline = use_brim_efc_outline(*object);
    const ExPolygons &raw_outline = object->layers().front()->lslices;
    //ORCA: Lazily computed EFC-adjusted bottom outline.
    //Stored separately so we can avoid recomputation unless EFC projection is used.
    ExPolygons efc_outline_storage;
    const ExPolygons* efc_outline = nullptr;

    const Geometry::Transformation& trsf = object->model_object()->instances[0]->get_transformation();
    Transform3d model_trsf = trsf.get_matrix_no_offset();
    const Point &center_offset = object->center_offset();
    model_trsf = model_trsf.pretranslate(Vec3d(- unscale<double>(center_offset.x()), - unscale<double>(center_offset.y()), 0));
    for (auto &pt : brim_ear_points) {
        Vec3f world_pos = pt.transform(trsf.get_matrix());
        if ( world_pos.z() > 0) continue;
        Polygon point_round;
        const coord_t size_ear = scale_(pt.head_front_radius);
        for (size_t i = 0; i < POLY_SIDE_COUNT; i++) {
            double angle = (2.0 * PI * i) / POLY_SIDE_COUNT;
            point_round.points.emplace_back(size_ear * cos(angle), size_ear * sin(angle));
        }
        mouse_ears_ex.emplace_back();
        mouse_ears_ex.back().contour = point_round;
        Vec3f pos = pt.transform(model_trsf);
        int32_t pt_x = scale_(pos.x());
        int32_t pt_y = scale_(pos.y());

        //ORCA: Project painted ears to the EFC-adjusted outline when enabled.
        if (use_efc_outline) {
            if (efc_outline == nullptr) {
                //ORCA: Compute the EFC-adjusted outline lazily for painted ear projection.
                efc_outline_storage = get_print_object_bottom_layer_expolygons(*object);
                efc_outline = &efc_outline_storage;
            }

            if (!efc_outline->empty()) {
                Point closest_point;
                //ORCA: Project within the matching island to avoid drifting to another island.
                if (closest_point_on_matching_island(
                        raw_outline,
                        *efc_outline,
                        Point(pt_x, pt_y),
                        closest_point)) {
                    pt_x = closest_point.x();
                    pt_y = closest_point.y();
                }
            }
        }

        mouse_ears_ex.back().contour.translate(Point(pt_x, pt_y));
    }
    return mouse_ears_ex;
}

// Which brim a brim type prints.
struct BrimKind
{
    BrimKind(BrimType type, bool ears_outer_only) :
        is_auto(type == btAutoBrim), auto_ears(type == btEar), painted_ears(type == btPainted),
        inner(type == btInnerOnly || type == btOuterAndInner || ((auto_ears || painted_ears) && !ears_outer_only)),
        // btLeadingEdgeOnly is a belt-printer mode; on a flat bed there is no leading
        // edge, so it degrades to an ordinary outer brim rather than silently to none.
        outer(type == btOuterOnly || type == btOuterAndInner || type == btAutoBrim || type == btLeadingEdgeOnly || auto_ears || painted_ears)
    {}
    bool is_auto;
    bool auto_ears;
    bool painted_ears;
    bool inner;
    bool outer;
};

// ORCA: the brim settings of a part: the object's, overridden by the part's own (part_brim_options()).
struct PartBrimSettings
{
    BrimType type;
    double   width;
    double   gap;
};

static PartBrimSettings part_brim_settings(const PrintObjectConfig &object_config, const ModelVolume &volume)
{
    PartBrimSettings settings { object_config.brim_type.value, object_config.brim_width.value, object_config.brim_object_gap.value };
    const DynamicPrintConfig &config = volume.config.get();
    if (const ConfigOption *opt = config.option("brim_type"))
        settings.type = BrimType(opt->getInt());
    if (const ConfigOption *opt = config.option("brim_width"))
        settings.width = opt->getFloat();
    if (const ConfigOption *opt = config.option("brim_object_gap"))
        settings.gap = opt->getFloat();
    return settings;
}

// Whether these settings print a brim, as PrintObject::has_brim() decides it for an object.
static bool part_brim_enabled(const PartBrimSettings &settings, const ModelObject &model_object)
{
    return settings.type == btAutoBrim
        || (settings.type == btPainted ? ! model_object.brim_points.empty() : settings.type != btNoBrim && settings.width > 0.);
}

static bool has_own_brim_settings(const ModelVolume &volume)
{
    const std::vector<std::string> &keys = part_brim_options();
    return volume.is_model_part() &&
        std::any_of(keys.begin(), keys.end(), [&volume](const std::string &key) { return volume.config.has(key); });
}

static bool has_part_brim_settings(const ModelObject &model_object)
{
    return std::any_of(model_object.volumes.begin(), model_object.volumes.end(),
        [](const ModelVolume *volume) { return has_own_brim_settings(*volume); });
}

// ORCA: the parts of a group touch on the first layer and share one outline, so one of them decides its brim:
// a part that prints a brim over one that does not, then the wider brim.
static PartBrimSettings group_brim_settings(const PrintObject &object, const std::vector<ModelVolume*> &group_volumes)
{
    const ModelObject &model_object = *object.model_object();
    std::optional<PartBrimSettings> best;
    for (const ModelVolume *volume : group_volumes) {
        const PartBrimSettings settings = part_brim_settings(object.config(), *volume);
        if (! best)
            best = settings;
        else if (const bool enabled = part_brim_enabled(settings, model_object), best_enabled = part_brim_enabled(*best, model_object);
                 enabled != best_enabled ? enabled : enabled && settings.width > best->width)
            best = settings;
    }
    return *best;
}

// ORCA: whether any facet of a part is painted to get a brim (ENFORCER) or none (BLOCKER).
static bool paints_brim(const ModelVolume &volume, EnforcerBlockerType type)
{
    // Clearing the paint leaves used_states as it was, so check for paint first.
    return volume.is_model_part() && volume.is_brim_painted() &&
        volume.brim_facets.get_data().used_states[static_cast<size_t>(type)];
}

// ORCA: the painted facets where they pass through the first layer, seen from above, in the frame of the layer
// slices. A wall comes out flat, as points on a line.
static std::vector<Points> painted_first_layer_facets(const PrintObject &object, const std::vector<ModelVolume*> &volumes, EnforcerBlockerType type)
{
    const Layer &layer = *object.layers().front();
    const double z_max = layer.slice_z + 0.5 * layer.height;
    std::vector<Points> out;
    for (const ModelVolume *volume : volumes) {
        if (! paints_brim(*volume, type))
            continue;
        const indexed_triangle_set painted = volume->brim_facets.get_facets_strict(*volume, type);
        const Transform3d          trafo   = object.trafo_sliced() * volume->get_matrix();
        for (const stl_triangle_vertex_indices &face : painted.indices) {
            std::vector<Vec3d> facet;
            for (int i = 0; i < 3; ++ i)
                facet.emplace_back(trafo * painted.vertices[face[i]].cast<double>());
            // Cut away what is above the first layer, and below the bed on a sunken object.
            for (const auto &[sign, limit] : { std::pair<double, double>(1., z_max), std::pair<double, double>(-1., EPSILON) }) {
                std::vector<Vec3d> kept;
                for (size_t i = 0; i < facet.size(); ++ i) {
                    const Vec3d &a  = facet[i];
                    const Vec3d &b  = facet[(i + 1) % facet.size()];
                    const double da = sign * a.z() - limit;
                    const double db = sign * b.z() - limit;
                    if (da <= 0.)
                        kept.emplace_back(a);
                    if ((da < 0. && db > 0.) || (da > 0. && db < 0.))
                        kept.emplace_back(a + (b - a) * (da / (da - db)));
                }
                facet = std::move(kept);
            }
            if (facet.empty())
                continue;
            Points &points = out.emplace_back();
            for (const Vec3d &p : facet)
                points.emplace_back(Point::new_scale(p.x(), p.y()));
        }
    }
    return out;
}

// ORCA: spans of an outline edge, as distances from its start.
using EdgeSpans = std::vector<std::pair<double, double>>;

// ORCA: the span of the line through an edge that lies within tolerance of a convex facet.
static std::optional<std::pair<double, double>> span_near_facet(const Vec2d &start, const Vec2d &direction, const Points &facet, double tolerance)
{
    double     from  = std::numeric_limits<double>::max();
    double     to    = std::numeric_limits<double>::lowest();
    const auto reach = [&from, &to](double u) { from = std::min(from, u); to = std::max(to, u); };
    // The facet grown by tolerance is bounded by circles around its corners and by its edges moved outwards. Find
    // where these cross the line, in coordinates along it (x) and off it (y).
    const auto on_line = [&start, &direction](const Point &p) {
        const Vec2d v = p.cast<double>() - start;
        return Vec2d(v.dot(direction), cross2(direction, v));
    };
    Vec2d prev = on_line(facet.back());
    for (const Point &point : facet) {
        const Vec2d p = on_line(point);
        if (std::abs(p.y()) <= tolerance) {
            const double half = std::sqrt(tolerance * tolerance - p.y() * p.y());
            reach(p.x() - half);
            reach(p.x() + half);
        }
        if (const Vec2d edge = p - prev; std::abs(edge.y()) > 0.)
            for (const double side : { -tolerance, tolerance }) {
                const Vec2d  moved = prev + Vec2d(- edge.y(), edge.x()) * (side / edge.norm());
                const double t     = - moved.y() / edge.y();
                if (t >= 0. && t <= 1.)
                    reach(moved.x() + t * edge.x());
            }
        prev = p;
    }
    return from <= to ? std::make_optional(std::make_pair(from, to)) : std::nullopt;
}

// ORCA: for each edge of an outline, the spans within tolerance of any of the facets, sorted and merged. A brush
// leaves a great many small facets, too many to grow and unite as polygons.
static std::vector<EdgeSpans> outline_spans_near_facets(const Polygon &outline, const std::vector<Points> &facets, float tolerance)
{
    std::vector<EdgeSpans> spans(outline.size());
    if (facets.empty() || outline.size() < 3)
        return spans;
    EdgeGrid::Grid grid;
    grid.create({ &outline }, scaled<coord_t>(1.));
    const Point       margin(coord_t(tolerance) + 1, coord_t(tolerance) + 1);
    const BoundingBox outline_box = get_extents(outline).inflated(margin.x());
    for (const Points &facet : facets) {
        const BoundingBox box = BoundingBox(facet).inflated(margin.x());
        if (! box.overlap(outline_box))
            continue;
        auto visitor = [&](coord_t row, coord_t col) {
            const auto cell = grid.cell_data_range(row, col);
            for (auto it = cell.first; it != cell.second; ++ it) {
                const Vec2d  start  = outline[it->second].cast<double>();
                const Vec2d  vector = outline[next_idx_modulo(it->second, outline.points)].cast<double>() - start;
                const double length = vector.norm();
                if (length <= 0.)
                    continue;
                if (const auto span = span_near_facet(start, vector / length, facet, tolerance); span && span->first < length && span->second > 0.)
                    spans[it->second].emplace_back(std::max(span->first, 0.), std::min(span->second, length));
            }
            return true;
        };
        grid.visit_cells_intersecting_box(box, visitor);
    }
    for (EdgeSpans &edge : spans) {
        std::sort(edge.begin(), edge.end());
        size_t merged = 0;
        for (size_t i = 1; i < edge.size(); ++ i)
            if (edge[i].first <= edge[merged].second + SCALED_EPSILON)
                edge[merged].second = std::max(edge[merged].second, edge[i].second);
            else
                edge[++ merged] = edge[i];
        if (! edge.empty())
            edge.resize(merged + 1);
    }
    return spans;
}

static EdgeSpans subtract_spans(const EdgeSpans &spans, const EdgeSpans &cut)
{
    EdgeSpans out;
    for (auto [from, to] : spans) {
        for (const auto &[cut_from, cut_to] : cut) {
            if (cut_to <= from || cut_from >= to)
                continue;
            if (cut_from > from)
                out.emplace_back(from, cut_from);
            from = cut_to;
        }
        if (from < to)
            out.emplace_back(from, to);
    }
    return out;
}

// ORCA: the stretches of an outline its spans make up. An outline covered all around comes back closed.
static Polylines outline_stretches(const Polygon &outline, const std::vector<EdgeSpans> &spans)
{
    Polylines stretches;
    // Whether the last stretch, and the one the outline starts in, reach over the corner to the next edge.
    bool      continues       = false;
    bool      starts_at_first = false;
    for (size_t i = 0; i < outline.size(); ++ i) {
        const Point &a      = outline[i];
        const Point &b      = outline[next_idx_modulo(i, outline.points)];
        const Vec2d  vector = (b - a).cast<double>();
        const double length = vector.norm();
        if (length <= 0.)
            continue;
        bool reaches_end = false;
        for (const auto &[from, to] : spans[i]) {
            if (to - from < SCALED_EPSILON)
                continue;
            const bool at_start = from < SCALED_EPSILON;
            reaches_end = to > length - SCALED_EPSILON;
            if (! (at_start && continues)) {
                stretches.emplace_back();
                stretches.back().points.emplace_back(at_start ? a : Point(a + (vector * (from / length)).cast<coord_t>()));
                starts_at_first |= at_start && i == 0;
            }
            stretches.back().points.emplace_back(reaches_end ? b : Point(a + (vector * (to / length)).cast<coord_t>()));
            continues = false;
        }
        continues = reaches_end;
    }
    // Join the stretch that runs over the start of the outline.
    if (continues && starts_at_first && stretches.size() > 1) {
        append(stretches.back().points, Points(stretches.front().points.begin() + 1, stretches.front().points.end()));
        stretches.erase(stretches.begin());
    }
    return stretches;
}

// ORCA: the band of a given width along stretches of an outline, starting gap away from it: outside a contour,
// inside a hole (given counter-clockwise).
static ExPolygons band_along_outline(const Polygon &outline, bool is_hole, const Polylines &stretches, float gap, float width)
{
    if (stretches.empty() || width <= 0.f)
        return {};
    const ExPolygons edge = offset_ex(outline, is_hole ? -gap : gap, jtRound, SCALED_RESOLUTION);
    if (stretches.size() == 1 && stretches.front().is_closed())
        return is_hole ? diff_ex(edge, offset_ex(outline, -gap - width)) :
                         diff_ex(offset_ex(edge, width, jtRound, SCALED_RESOLUTION), edge);
    const Polygons reach = offset(stretches, gap + width, jtRound, SCALED_RESOLUTION, etOpenButt);
    ExPolygons     band  = is_hole ? intersection_ex(edge, reach) : diff_ex(reach, edge);
    // The reach crosses a thin wall to its other side. Keep only what lies along the stretches.
    const Polygons along = offset(stretches, gap + scaled<float>(0.1), jtRound, SCALED_RESOLUTION, etOpenButt);
    band.erase(std::remove_if(band.begin(), band.end(), [&along](const ExPolygon &piece) {
        return intersection_ex(ExPolygons{ piece }, along).empty();
    }), band.end());
    return band;
}

bool PrintObject::has_part_brim() const
{
    const ModelObject &model_object = *this->model_object();
    return std::any_of(model_object.volumes.begin(), model_object.volumes.end(), [this, &model_object](const ModelVolume *volume) {
        return volume->is_brim_enforcer() || paints_brim(*volume, EnforcerBlockerType::ENFORCER) ||
            (has_own_brim_settings(*volume) && part_brim_enabled(part_brim_settings(this->config(), *volume), model_object));
    });
}

//BBS: create all brims
// ORCA: the brim one group of touching parts generated, before clipping, and the group's first-layer outline.
// brim_match_part_filament gives a ring to the parts of its own group only.
struct GroupBrimRing {
    ExPolygons ring;
    ExPolygons slices;
};

static ExPolygons outer_inner_brim_area(const Print& print,
    const float no_brim_offset, std::map<ObjectInstanceID, ExPolygons>& brimAreaMap,
    std::vector<std::pair<ObjectID, unsigned int>>& objPrintVec,
    std::vector<unsigned int>& printExtruders,
    std::map<ObjectID, std::vector<GroupBrimRing>>& groupRings)
{
    unsigned int support_material_extruder = printExtruders.front() + 1;
    Flow flow = print.brim_flow();
    std::vector<std::vector<BedExcludeRegion>> exclusion_regions_by_extruder;
    if (has_bed_exclude_volumes(print.config())) {
        exclusion_regions_by_extruder = get_bed_excluded_regions_by_extruder(print.config());
        // The established bed polygon below still clips the bed edge and
        // legacy areas. Only explicit volumes use the new Z-aware trimming.
        for (std::vector<BedExcludeRegion> &regions : exclusion_regions_by_extruder)
            regions.erase(std::remove_if(regions.begin(), regions.end(),
                [](const BedExcludeRegion &region) { return !region.is_collision_volume(); }), regions.end());
    }
    const double first_layer_top_z = std::max(0.0, print.skirt_first_layer_height());
    const coord_t exclusion_clearance = brim_exclusion_clearance(flow);

    ExPolygons brim_area;
    ExPolygons no_brim_area;
    Polygons   holes;

    struct brimWritten {
        bool obj;
        bool sup;
    };
    std::map<ObjectID, brimWritten> brimToWrite;
    for (const auto& objectWithExtruder : objPrintVec)
        brimToWrite.insert({ objectWithExtruder.first, {true,true} });

    ExPolygons objectIslands;
    for (unsigned int extruderNo : printExtruders) {
        ++extruderNo;
        for (const auto& objectWithExtruder : objPrintVec) {
            const PrintObject* object = print.get_object(objectWithExtruder.first);
            const BrimType     brim_type = object->config().brim_type.value;
            float              brim_offset = scale_(object->config().brim_object_gap.value);
            double             flowWidth = print.brim_flow().scaled_spacing() * SCALING_FACTOR;
            const float        scaled_flow_width = print.brim_flow().scaled_spacing();
            const float        scaled_additional_brim_width = scale_(floor(5 / flowWidth / 2) * flowWidth * 2);
            const float        scaled_half_min_adh_length = scale_(1.1);
            const BrimKind     object_kind(brim_type, object->config().brim_ears_outer_only.value);
            coord_t            ear_detection_length = scale_(object->config().brim_ears_detection_length.value);
            coordf_t           brim_ears_max_angle = object->config().brim_ears_max_angle.value;
            //ORCA: Select brim base slices from EFC-compensated outline when enabled.
            const bool         use_efc_outline = use_brim_efc_outline(*object);
            ExPolygons         brim_slices_storage;
            const ExPolygons*  brim_slices = nullptr;
            //ORCA: Select EFC-adjusted bottom outline when enabled.
            if (use_efc_outline)
                brim_slices_storage = get_print_object_bottom_layer_expolygons(*object);
            brim_slices = use_efc_outline ? &brim_slices_storage : &object->layers().front()->lslices;

            ExPolygons         brim_area_object;
            ExPolygons         no_brim_area_object;
            ExPolygons         no_brim_area_support;
            Polygons           holes_object;
            Polygons           holes_support;
            if (objectWithExtruder.second == extruderNo && brimToWrite.at(object->id()).obj) {
                double             adhesion = getadhesionCoeff(object);
                double             maxSpeed = Model::findMaxSpeed(object->model_object());
                // ORCA: when a part has its own brim settings, each group of parts uses the settings of its parts.
                const bool         per_part = has_part_brim_settings(*object->model_object());
                ExPolygons         objectIsland;
                // BBS: brims are generated by volume groups
                for (const auto& volumeGroup : object->firstLayerObjGroups()) {
                    // find volumePtrs included in this group
                    std::vector<ModelVolume*> groupVolumePtrs;
                    for (auto& volumeID : volumeGroup.volume_ids) {
                        ModelVolume* currentModelVolumePtr = nullptr;
                        //BBS: support shared object logic
                        const PrintObject* shared_object = object->get_shared_object();
                        if (!shared_object)
                            shared_object = object;
                        for (auto volumePtr : shared_object->model_object()->volumes) {
                            if (volumePtr->id() == volumeID) {
                                currentModelVolumePtr = volumePtr;
                                break;
                            }
                        }
                        if (currentModelVolumePtr != nullptr) groupVolumePtrs.push_back(currentModelVolumePtr);
                    }
                    if (groupVolumePtrs.empty()) continue;
                    const PartBrimSettings group_brim = per_part ? group_brim_settings(*object, groupVolumePtrs) :
                        PartBrimSettings{ brim_type, object->config().brim_width.value, object->config().brim_object_gap.value };
                    const BrimKind     group_kind(group_brim.type, object->config().brim_ears_outer_only.value);
                    const float        group_offset = scale_(group_brim.gap);
                    float              group_width = scale_(floor(group_brim.width / flowWidth / 2) * flowWidth * 2);
                    double groupHeight = 0.;
                    // config brim width in auto-brim mode
                    if (group_kind.is_auto) {
                        double brimWidthRaw = configBrimWidthByVolumeGroups(adhesion, maxSpeed, groupVolumePtrs, volumeGroup.slices, groupHeight);
                        group_width = scale_(floor(brimWidthRaw / flowWidth / 2) * flowWidth * 2);
                    }
                    ExPolygons volume_group_slices_efc;
                    const ExPolygons* volume_group_slices = &volumeGroup.slices;
                    if (use_efc_outline) {
                        //ORCA: When using EFC outline, restrict per-volume-group slices to the
                        // EFC-adjusted bottom footprint to keep brim width heuristics consistent.
                        volume_group_slices_efc = intersection_ex(*brim_slices, volumeGroup.slices);
                        volume_group_slices = &volume_group_slices_efc;
                    }
                    if (per_part)
                        append(objectIsland, offset_ex(*volume_group_slices, group_offset, jtRound, SCALED_RESOLUTION));
                    const size_t group_brim_begin = brim_area_object.size();
                    // ORCA: edges painted to get a brim or none. The outline may sit off the walls by the compensations.
                    const float    paint_tolerance = scaled<float>(0.1 + std::abs(object->config().elefant_foot_compensation.value) +
                        std::max(std::abs(object->config().xy_hole_compensation.value), std::abs(object->config().xy_contour_compensation.value)));
                    const std::vector<Points> paint_blocked  = painted_first_layer_facets(*object, groupVolumePtrs, EnforcerBlockerType::BLOCKER);
                    const std::vector<Points> paint_enforced = painted_first_layer_facets(*object, groupVolumePtrs, EnforcerBlockerType::ENFORCER);
                    for (const ExPolygon& ex_poly : *volume_group_slices) {
                            const size_t poly_brim_begin    = brim_area_object.size();
                            const size_t poly_no_brim_begin = no_brim_area_object.size();
                            // BBS: additional brim width will be added if part's adhesion area is too small and brim is not generated
                            float brim_width_mod;
                            if (group_width < scale_(5.) && group_kind.is_auto && groupHeight > 10.) {
                                brim_width_mod = ex_poly.area() / ex_poly.contour.length() < scaled_half_min_adh_length
                                    && group_width < scaled_flow_width ? group_width + scaled_additional_brim_width : group_width;
                            }
                            else {
                                brim_width_mod = group_width;
                            }
                            //BBS: brim width should be limited to the 1.5*boundingboxSize of a single polygon.
                            if (group_kind.is_auto) {
                                BoundingBox bbox2 = ex_poly.contour.bounding_box();
                                brim_width_mod = std::min(brim_width_mod, float(std::max(bbox2.size()(0), bbox2.size()(1))));
                            }
                            brim_width_mod = floor(brim_width_mod / scaled_flow_width / 2) * scaled_flow_width * 2;

                            Polygons ex_poly_holes_reversed = ex_poly.holes;
                            polygons_reverse(ex_poly_holes_reversed);

                            // ORCA: with per-part settings, keep only the painted ears on this part's outline.
                            auto painted_ears = [&]() {
                                ExPolygons ears = make_brim_ears(object);
                                if (per_part) {
                                    const ExPolygons near_part = offset_ex(ex_poly, group_offset + flow.scaled_spacing());
                                    ears.erase(std::remove_if(ears.begin(), ears.end(), [&near_part](const ExPolygon &ear) {
                                        return intersection_ex(ExPolygons{ ear }, near_part).empty();
                                    }), ears.end());
                                }
                                return ears;
                            };
                            if (group_kind.outer) {
                                // BBS: inner and outer boundary are offset from the same polygon incase of round off error.
                                auto innerExpoly = offset_ex(ex_poly.contour, group_offset, jtRound, SCALED_RESOLUTION);
                                ExPolygons outerExpoly;
                                if (group_kind.painted_ears) {
                                    outerExpoly = painted_ears();
                                    //outerExpoly = offset_ex(outerExpoly, brim_width_mod, jtRound, SCALED_RESOLUTION);
                                } else if (group_kind.auto_ears) {
                                    coord_t size_ear = (brim_width_mod - group_offset - flow.scaled_spacing());
                                    outerExpoly = make_brim_ears_auto(innerExpoly, size_ear, ear_detection_length, brim_ears_max_angle, true);
                                }else {
                                    outerExpoly = offset_ex(innerExpoly, brim_width_mod, jtRound, SCALED_RESOLUTION);
                                }
                                append(brim_area_object, diff_ex(outerExpoly, innerExpoly));
                            }
                            if (group_kind.inner) {
                                ExPolygons outerExpoly;
                                auto innerExpoly = offset_ex(ex_poly_holes_reversed, -group_width - group_offset);
                                if (group_kind.painted_ears) {
                                    outerExpoly = painted_ears();
                                } else if (group_kind.auto_ears) {
                                    coord_t size_ear = (group_width - group_offset - flow.scaled_spacing());
                                    outerExpoly = make_brim_ears_auto(offset_ex(ex_poly_holes_reversed, -group_offset), size_ear, ear_detection_length, brim_ears_max_angle, false);
                                }else {
                                    outerExpoly = offset_ex(ex_poly_holes_reversed, -group_offset);
                                }
                                append(brim_area_object, intersection_ex(diff_ex(outerExpoly, innerExpoly), ex_poly_holes_reversed));
                            }
                            if (!group_kind.inner) {
                                // BBS: brim should be apart from holes
                                append(no_brim_area_object, diff_ex(ex_poly_holes_reversed, offset_ex(ex_poly_holes_reversed, -no_brim_offset)));
                            }
                            if (!group_kind.outer)
                                append(no_brim_area_object, diff_ex(offset(ex_poly.contour, no_brim_offset), ex_poly_holes_reversed));
                            append(holes_object, ex_poly_holes_reversed);
                            // ORCA: painted edges override the brim type.
                            if (! paint_blocked.empty() || ! paint_enforced.empty()) {
                                // An automatic brim may work out to no width.
                                const float enforced_width = brim_width_mod > 0.f ? brim_width_mod :
                                    float(scale_(floor(object->config().brim_width.value / flowWidth / 2) * flowWidth * 2));
                                const float blocked_width  = std::max(brim_width_mod, group_width) + 2 * scaled_flow_width;
                                ExPolygons  enforced, blocked, kept_clear;
                                auto paint_outline = [&](const Polygon &outline, bool is_hole) {
                                    const std::vector<EdgeSpans> blocked_spans  = outline_spans_near_facets(outline, paint_blocked, paint_tolerance);
                                    std::vector<EdgeSpans>       enforced_spans = outline_spans_near_facets(outline, paint_enforced, paint_tolerance);
                                    for (size_t i = 0; i < enforced_spans.size(); ++ i)
                                        enforced_spans[i] = subtract_spans(enforced_spans[i], blocked_spans[i]);
                                    append(enforced, band_along_outline(outline, is_hole, outline_stretches(outline, enforced_spans), group_offset, enforced_width));
                                    const Polylines stretches = outline_stretches(outline, blocked_spans);
                                    append(blocked, band_along_outline(outline, is_hole, stretches, 0.f, group_offset + blocked_width));
                                    append(kept_clear, band_along_outline(outline, is_hole, stretches, 0.f, no_brim_offset));
                                };
                                paint_outline(ex_poly.contour, false);
                                for (const Polygon &hole : ex_poly_holes_reversed)
                                    paint_outline(hole, true);
                                auto replace_tail = [](ExPolygons &areas, size_t begin, const ExPolygons &cut, const ExPolygons &added) {
                                    ExPolygons tail(std::make_move_iterator(areas.begin() + begin), std::make_move_iterator(areas.end()));
                                    areas.erase(areas.begin() + begin, areas.end());
                                    tail = diff_ex(tail, cut);
                                    append(tail, added);
                                    append(areas, union_ex(tail));
                                };
                                replace_tail(brim_area_object, poly_brim_begin, blocked, enforced);
                                replace_tail(no_brim_area_object, poly_no_brim_begin, enforced, kept_clear);
                            }
                        }
                    if (object->config().brim_match_part_filament.value && brim_area_object.size() > group_brim_begin) {
                        // Painted ears are made for the whole object, so keep only those within this group's reach.
                        const float reach = group_offset + std::max(group_width, float(scale_(object->config().brim_width.value))) +
                                            2 * flow.scaled_spacing();
                        groupRings[object->id()].push_back({ intersection_ex(ExPolygons(brim_area_object.begin() + group_brim_begin,
                                                                                        brim_area_object.end()),
                                                                             offset_ex(*volume_group_slices, reach)),
                                                            *volume_group_slices });
                    }
                    }
                // ORCA: each part keeps its own gap; the bare footprint covers any part no group holds.
                objectIsland = per_part ? union_ex(objectIsland, *brim_slices) :
                                          offset_ex(*brim_slices, brim_offset, jtRound, SCALED_RESOLUTION);
                append(no_brim_area_object, objectIsland);
                // ORCA: a brim enforcer's footprint is brim too. The islands above are cut out of it with the no-brim area.
                append(brim_area_object, object->brim_enforcers_footprint());

                brimToWrite.at(object->id()).obj = false;
                for (size_t instance_idx = 0; instance_idx < object->instances().size(); ++instance_idx) {
                    const PrintInstance& instance = object->instances()[instance_idx];
                    if (!brim_area_object.empty())
                        append_and_translate(brim_area_object, instance, instance_idx, brimAreaMap);
                    append_and_translate(no_brim_area, no_brim_area_object, instance);
                    append_and_translate(holes, holes_object, instance);
                    append_and_translate(objectIslands, objectIsland, instance);

                }
                for (const auto& [key, areas] : brimAreaMap)
                    if (key.object_id == object->id())
                        expolygons_append(brim_area, areas);
            }
            support_material_extruder = object->config().support_filament;
            if (support_material_extruder == 0 && object->has_support_material()) {
                if (print.config().print_sequence == PrintSequence::ByObject)
                    support_material_extruder = objectWithExtruder.second;
                else
                    support_material_extruder = printExtruders.front() + 1;
            }
            if (support_material_extruder == extruderNo && brimToWrite.at(object->id()).sup) {
                if (!object->support_layers().empty() && object->support_layers().front()->support_type==stInnerNormal) {
                    for (const Polygon& support_contour : object->support_layers().front()->support_fills.polygons_covered_by_spacing()) {
                        no_brim_area_support.emplace_back(support_contour);
                    }
                }
                // BBS
                if (!object->support_layers().empty() && object->support_layers().front()->support_type == stInnerTree) {
                    for (const ExPolygon &ex_poly : object->support_layers().front()->lslices) {
                        if (!object_kind.outer)
                            append(no_brim_area_support, diff_ex(offset(ex_poly.contour, no_brim_offset), ex_poly.holes));
                        if (!object_kind.inner && !object_kind.outer)
                            append(no_brim_area_support, offset_ex(ex_poly.holes, -no_brim_offset));
                        append(holes_support, ex_poly.holes);
                        if (object_kind.inner || object_kind.outer)
                            append(no_brim_area_support, offset_ex(ex_poly.contour, 0));
                        no_brim_area_support.emplace_back(ex_poly.contour);
                    }
                }
                brimToWrite.at(object->id()).sup = false;
                for (const PrintInstance& instance : object->instances()) {
                    append_and_translate(no_brim_area, no_brim_area_support, instance);
                    append_and_translate(holes, holes_support, instance);
                }
            }
        }
    }

    std::vector<Polygons> extruder_unprintable_area = print.get_extruder_printable_polygons();
    const size_t extruder_count = print.config().nozzle_diameter.size();
    // Orca: if per-extruder print area is not specified, use the whole bed as printable area for all extruders
    if (extruder_unprintable_area.empty())
        extruder_unprintable_area.resize(extruder_count, Polygons{Model::getBedPolygon()});
    const size_t physical_extruder_count = std::max<size_t>(
        extruder_count, extruder_unprintable_area.size());
    if (print.has_wipe_tower() && !print.get_fake_wipe_tower().outer_wall.empty()) {
        ExPolygons expolyFromLines{};
        for (auto polyline : print.get_fake_wipe_tower().outer_wall.begin()->second) {
            polyline.remove_duplicate_points();
            expolyFromLines.emplace_back(polyline.points);
            expolyFromLines.back().translate(Point(scale_(print.get_fake_wipe_tower().pos[0]), scale_(print.get_fake_wipe_tower().pos[1])));
        }
        expolygons_append(no_brim_area, expolyFromLines);
    }

    for (const PrintObject* object : print.objects()) {
        ExPolygons extruder_no_brim_area = no_brim_area;
        auto iter = std::find_if(objPrintVec.begin(), objPrintVec.end(), [object](const std::pair<ObjectID, unsigned int>& item) {
            return item.first == object->id();
        });
        std::vector<size_t> object_physical_extruders;

        if (iter != objPrintVec.end() && iter->second > 0) {
            object_physical_extruders = bed_exclusion_physical_extruders(
                print, { iter->second - 1 }, physical_extruder_count, 0);
            for (const size_t extruder_id : object_physical_extruders) {
                if (extruder_id >= extruder_unprintable_area.size())
                    continue;
                const Polygons &bed_poly = extruder_unprintable_area[extruder_id];
                ExPolygons bed_exterior = diff_ex(
                    offset(bed_poly, scale_(30.), jtRound, SCALED_RESOLUTION), bed_poly);
                expolygons_append(extruder_no_brim_area, std::move(bed_exterior));
            }
            //extruder_no_brim_area = offset2_ex(extruder_no_brim_area, scaled_flow_width, -scaled_flow_width); // connect scattered small areas to prevent generating very small brims
        }

        if (object_physical_extruders.empty()) {
            object_physical_extruders.resize(physical_extruder_count);
            std::iota(object_physical_extruders.begin(), object_physical_extruders.end(), size_t(0));
        }
        const ExPolygons exclusions = active_bed_exclusion_footprints(
            exclusion_regions_by_extruder, object_physical_extruders,
            0.0, first_layer_top_z, Point(0, 0), exclusion_clearance);
        for (auto& [key, areas] : brimAreaMap) {
            if (key.object_id != object->id())
                continue;
            areas = diff_ex(areas, extruder_no_brim_area);
            if (!exclusions.empty())
                areas = diff_ex(areas, exclusions);
        }
    }

    brim_area.clear();
    for (const PrintObject* object : print.objects()) {
        // BBS: brim should be contacted to at least one object's island or brim area
        for (auto map_it = brimAreaMap.begin(); map_it != brimAreaMap.end(); ++map_it) {
            if (map_it->first.object_id != object->id())
                continue;

            // find other objects' brim area
            ExPolygons otherExPolys;
            for (const auto& [other_key, other_areas] : brimAreaMap)
                if (other_key != map_it->first)
                    expolygons_append(otherExPolys, other_areas);

            auto tempArea = map_it->second;
            map_it->second.clear();

            for (int ia = 0; ia != tempArea.size(); ++ia) {
                // find this object's other brim area
                ExPolygons otherExPoly;
                for (int iao = 0; iao != tempArea.size(); ++iao)
                    if (iao != ia) otherExPoly.push_back(tempArea[iao]);

                auto offsetedTa = offset_ex(tempArea[ia], print.brim_flow().scaled_spacing() * 2, jtRound, SCALED_RESOLUTION);
                if (!intersection_ex(offsetedTa, objectIslands).empty() ||
                    !intersection_ex(offsetedTa, otherExPoly).empty() ||
                    !intersection_ex(offsetedTa, otherExPolys).empty())
                    map_it->second.push_back(tempArea[ia]);
            }
            expolygons_append(brim_area, map_it->second);
        }
    }
    return brim_area;
}
// Flip orientation of open polylines to minimize travel distance.
static void optimize_polylines_by_reversing(Polylines *polylines)
{
    for (size_t poly_idx = 1; poly_idx < polylines->size(); ++poly_idx) {
        const Polyline &prev = (*polylines)[poly_idx - 1];
        Polyline &      next = (*polylines)[poly_idx];

        if (!next.is_closed()) {
            double dist_to_start = (next.first_point() - prev.last_point()).cast<double>().norm();
            double dist_to_end   = (next.last_point() - prev.last_point()).cast<double>().norm();

            if (dist_to_end < dist_to_start)
                next.reverse();
        }
    }
}

static Polylines connect_brim_lines(Polylines &&polylines, const Polygons &brim_area, float max_connection_length)
{
    if (polylines.empty())
        return {};

    BoundingBox bbox = get_extents(polylines);
    bbox.merge(get_extents(brim_area));

    EdgeGrid::Grid grid(bbox.inflated(SCALED_EPSILON));
    grid.create(brim_area, polylines, coord_t(scale_(10.)));

    struct Visitor
    {
        explicit Visitor(const EdgeGrid::Grid &grid) : grid(grid) {}

        bool operator()(coord_t iy, coord_t ix)
        {
            // Called with a row and colum of the grid cell, which is intersected by a line.
            auto cell_data_range = grid.cell_data_range(iy, ix);
            this->intersect      = false;
            for (auto it_contour_and_segment = cell_data_range.first; it_contour_and_segment != cell_data_range.second; ++it_contour_and_segment) {
                // End points of the line segment and their vector.
                auto segment = grid.segment(*it_contour_and_segment);
                if (Geometry::segments_intersect(segment.first, segment.second, brim_line.a, brim_line.b)) {
                    this->intersect = true;
                    return false;
                }
            }
            // Continue traversing the grid along the edge.
            return true;
        }

        const EdgeGrid::Grid &grid;
        Line                  brim_line;
        bool                  intersect = false;

    } visitor(grid);

    // Connect successive polylines if they are open, their ends are closer than max_connection_length.
    // Remove empty polylines.
    {
        // Skip initial empty lines.
        size_t poly_idx = 0;
        for (; poly_idx < polylines.size() && polylines[poly_idx].empty(); ++ poly_idx) ;
        size_t end = ++ poly_idx;
        double max_connection_length2 = Slic3r::sqr(max_connection_length);
        for (; poly_idx < polylines.size(); ++poly_idx) {
            Polyline &next = polylines[poly_idx];
            if (! next.empty()) {
                Polyline &prev = polylines[end - 1];
                bool   connect = false;
                if (! prev.is_closed() && ! next.is_closed()) {
                    double dist2 = (prev.last_point() - next.first_point()).cast<double>().squaredNorm();
                    if (dist2 <= max_connection_length2) {
                        visitor.brim_line.a = prev.last_point();
                        visitor.brim_line.b = next.first_point();
                        // Shrink the connection line to avoid collisions with the brim centerlines.
                        visitor.brim_line.extend(-SCALED_EPSILON);
                        grid.visit_cells_intersecting_line(visitor.brim_line.a, visitor.brim_line.b, visitor);
                        connect = ! visitor.intersect;
                    }
                }
                if (connect) {
                    append(prev.points, std::move(next.points));
                } else {
                    if (end < poly_idx)
                        polylines[end] = std::move(next);
                    ++ end;
                }
            }
        }
        if (end < polylines.size())
            polylines.erase(polylines.begin() + int(end), polylines.end());
    }

    return std::move(polylines);
}
//BBS: generate out brim by offseting ExPolygons 'islands_area_ex'
Polygons tryExPolygonOffset(const ExPolygons& islandAreaEx, const Print& print)
{
    const auto scaled_resolution = scaled<double>(print.config().resolution.value);
    Polygons   loops;
    ExPolygons islands_ex;
    Flow       flow = print.brim_flow();

    double resolution = 0.0125 / SCALING_FACTOR;
    islands_ex = islandAreaEx;
    for (ExPolygon& poly_ex : islands_ex)
        poly_ex.douglas_peucker(resolution);
    islands_ex = offset_ex(std::move(islands_ex), -0.5f * float(flow.scaled_spacing()), jtRound, resolution);
    for (size_t i = 0; !islands_ex.empty(); ++i) {
        for (ExPolygon& poly_ex : islands_ex)
            poly_ex.douglas_peucker(resolution);
        polygons_append(loops, to_polygons(islands_ex));
        islands_ex = offset_ex(std::move(islands_ex), -1.3f*float(flow.scaled_spacing()), jtRound, resolution);
        for (ExPolygon& poly_ex : islands_ex)
            poly_ex.douglas_peucker(resolution);
        islands_ex = offset_ex(std::move(islands_ex), 0.3f*float(flow.scaled_spacing()), jtRound, resolution);
    }
    return loops;
}
static ExtrusionEntityCollection makeBrimInfillImpl(const ExPolygons& singleBrimArea, const Print& print, const Polygons& islands_area, bool apply_plate_offset) {
    Polygons        loops = tryExPolygonOffset(singleBrimArea, print);
    Flow  flow = print.brim_flow();
    loops = union_pt_chained_outside_in(loops);

    std::vector<Polylines> loops_pl_by_levels;
    {
        Polylines              loops_pl = to_polylines(loops);
        loops_pl_by_levels.assign(loops_pl.size(), Polylines());
        tbb::parallel_for(tbb::blocked_range<size_t>(0, loops_pl.size()),
            [&loops_pl_by_levels, &loops_pl /*, &islands_area*/](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i < range.end(); ++i) {
                    loops_pl_by_levels[i] = chain_polylines({ std::move(loops_pl[i]) });
                    //loops_pl_by_levels[i] = chain_polylines(intersection_pl({ std::move(loops_pl[i]) }, islands_area));
                }
            });
    }

    // output
    ExtrusionEntityCollection brim;
    // Reduce down to the ordered list of polylines.
    Polylines all_loops;
    for (Polylines& polylines : loops_pl_by_levels)
        append(all_loops, std::move(polylines));
    loops_pl_by_levels.clear();

    // Flip orientation of open polylines to minimize travel distance.
    optimize_polylines_by_reversing(&all_loops);
    all_loops = connect_brim_lines(std::move(all_loops), offset(singleBrimArea, float(SCALED_EPSILON)), float(flow.scaled_spacing()) * 2.f);

    if (apply_plate_offset) {
        //BBS: finally apply the plate offset which may very large
        auto plate_offset = print.get_plate_origin();
        Point scaled_plate_offset = Point(scaled(plate_offset.x()), scaled(plate_offset.y()));
        for (Polyline& one_loop : all_loops)
            one_loop.translate(scaled_plate_offset);
    }

    extrusion_entities_append_loops_and_paths(brim.entities, std::move(all_loops), erBrim, float(flow.mm3_per_mm()), float(flow.width()), float(print.skirt_first_layer_height()));
    return brim;
}

//BBS: a function creates the ExtrusionEntityCollection from the brim area defined by ExPolygons
ExtrusionEntityCollection makeBrimInfill(const ExPolygons& singleBrimArea, const Print& print, const Polygons& islands_area)
{
    return makeBrimInfillImpl(singleBrimArea, print, islands_area, true);
}

ExtrusionEntityCollection makeBrimInfillFromPlateCoordinates(const ExPolygons& singleBrimArea, const Print& print, const Polygons& islands_area)
{
    return makeBrimInfillImpl(singleBrimArea, print, islands_area, false);
}

// ORCA: the first-layer outline of each part filament (0-based), for brim_match_part_filament.
// Parts printed with a mixed filament count as default_filament, the object's brim filament.
static std::map<unsigned int, ExPolygons> part_filament_outlines(const Print& print, const PrintObject& object,
    unsigned int default_filament)
{
    std::map<unsigned int, ExPolygons> outlines;
    if (object.layers().empty())
        return outlines;
    const std::vector<unsigned char>& is_mixed = print.config().filament_is_mixed.values;
    for (const LayerRegion* region : object.layers().front()->regions()) {
        const unsigned int filament = region->region().extruder(frExternalPerimeter);
        if (filament == 0)
            continue;
        const bool mixed = filament - 1 < is_mixed.size() && is_mixed[filament - 1];
        append(outlines[mixed ? default_filament : filament - 1], to_expolygons(region->slices.surfaces));
    }
    for (auto& [_, outline] : outlines)
        outline = union_ex(outline);
    return outlines;
}

// ORCA: give each piece of area to the nearest of parts, growing their outlines in steps. Returns what reaches none.
static ExPolygons assign_to_nearest_part(ExPolygons area, const std::map<unsigned int, ExPolygons>& parts, coord_t step,
    std::map<unsigned int, ExPolygons>& pieces)
{
    const BoundingBox bbox     = get_extents(area);
    const coord_t     max_dist = bbox.defined ? coord_t(bbox.size().cast<double>().norm()) + step : 0;
    for (coord_t dist = step; !area.empty() && !parts.empty() && dist <= max_dist; dist += step)
        for (const auto& [filament, outline] : parts) {
            ExPolygons piece = intersection_ex(area, offset_ex(outline, float(dist), jtRound, SCALED_RESOLUTION));
            if (piece.empty())
                continue;
            area = diff_ex(area, piece);
            append(pieces[filament], std::move(piece));
        }
    return area;
}

// ORCA: split one instance's brim area between the part filaments.
// - An enforcer goes whole to the part it touches most.
// - The brim a group of touching parts generated goes to the parts of that group only: whole when they share one
//   filament, else to the nearest of them. So a brim passing another part never takes that part's filament.
// - Anything else goes to the nearest part, and what reaches no part keeps default_filament.
static std::vector<std::pair<unsigned int, ExPolygons>> split_brim_by_part_filament(ExPolygons remaining,
    const std::map<unsigned int, ExPolygons>& parts, const ExPolygons& enforcers, const std::vector<GroupBrimRing>& rings,
    unsigned int default_filament, coord_t touch_distance, coord_t step)
{
    std::map<unsigned int, ExPolygons> pieces;
    for (const ExPolygon& enforcer : union_ex(enforcers)) {
        ExPolygons piece = intersection_ex(remaining, ExPolygons{ enforcer });
        if (piece.empty())
            continue;
        const ExPolygons near_enforcer = offset_ex(enforcer, float(touch_distance));
        double       best_area = 0.;
        unsigned int best_filament = default_filament;
        for (const auto& [filament, outline] : parts)
            if (const double touching = area(intersection_ex(outline, near_enforcer)); touching > best_area) {
                best_area     = touching;
                best_filament = filament;
            }
        if (best_area <= 0.)
            continue;
        remaining = diff_ex(remaining, piece);
        append(pieces[best_filament], std::move(piece));
    }
    const double min_part_area = double(step) * double(step);
    for (const GroupBrimRing& ring : rings) {
        ExPolygons piece = intersection_ex(remaining, ring.ring);
        if (piece.empty())
            continue;
        std::map<unsigned int, ExPolygons> group_parts;
        for (const auto& [filament, outline] : parts)
            if (ExPolygons own = intersection_ex(outline, ring.slices); area(own) > min_part_area)
                group_parts.emplace(filament, std::move(own));
        if (group_parts.empty())
            continue;
        remaining = diff_ex(remaining, piece);
        if (group_parts.size() == 1)
            append(pieces[group_parts.begin()->first], std::move(piece));
        else
            append(pieces[default_filament], assign_to_nearest_part(std::move(piece), group_parts, step, pieces));
    }
    append(pieces[default_filament], assign_to_nearest_part(std::move(remaining), parts, step, pieces));

    std::vector<std::pair<unsigned int, ExPolygons>> out;
    for (auto& [filament, piece] : pieces)
        if (!piece.empty())
            out.emplace_back(filament, union_ex(piece));
    return out;
}

//BBS: an overload of the orignal brim generator that generates the brim by obj and by extruders
void make_brim(const Print& print, PrintTryCancel try_cancel, Polygons& islands_area,
    std::map<ObjectID, ExtrusionEntityCollection>& brimMap,
    std::map<ObjectInstanceID, ExtrusionEntityCollection>& brimMapByInstance,
    std::vector<std::pair<ObjectID, unsigned int>> &objPrintVec,
    std::vector<unsigned int>& printExtruders,
    std::map<ObjectInstanceID, ExPolygons>* objectBrimAreasByInstanceOut,
    std::map<ObjectInstanceID, std::vector<std::pair<unsigned int, ExtrusionEntityCollection>>>* partFilamentBrimsOut)
{
    // Belt printers never use the flat plate brim.
    //
    // With a tilted belt the brim has to be laid onto the belt plane over many layers,
    // which BeltBrim.cpp does during posSupportMaterial.  With an untilted belt this
    // could in principle fall through and produce an ordinary brim, but it would never
    // reach the G-code: the plate brim is emitted out of skirt_brim_groups(), which
    // _make_skirt() builds, and that returns early for every belt printer.  Running the
    // generator anyway would just burn time on geometry nobody prints.
    if (print.config().belt_printer.value)
        return;

    std::map<ObjectInstanceID, ExPolygons> brimAreaMap;
    std::map<ObjectID, std::vector<GroupBrimRing>> groupRings;
    Flow                 flow = print.brim_flow();
    ExPolygons           islands_area_ex = outer_inner_brim_area(print,
        float(flow.scaled_spacing()), brimAreaMap, objPrintVec, printExtruders, groupRings);

    if (!print.config().combine_brims) {
        ExPolygons claimed_area;
        for (auto& [_, areas] : brimAreaMap) {
            areas = diff_ex(areas, claimed_area);
            expolygons_append(claimed_area, areas);
        }
    }

    // BBS: Find boundingbox of the first layer
    for (const ObjectID printObjID : print.print_object_ids()) {
        BoundingBox bbx;
        PrintObject* object = const_cast<PrintObject*>(print.get_object(printObjID));
        //ORCA: Use EFC-compensated outline for brim bounding box when enabled.
        const ExPolygons brim_slices = use_brim_efc_outline(*object) ?
            get_print_object_bottom_layer_expolygons(*object) : object->layers().front()->lslices;
        for (const ExPolygon& ex_poly : brim_slices)
            for (const PrintInstance& instance : object->instances()) {
                auto ex_poly_translated = ex_poly;
                ex_poly_translated.translate(instance.shift_without_plate_offset());
                bbx.merge(get_extents(ex_poly_translated.contour));
            }
        if (!object->support_layers().empty())
        for (const Polygon& support_contour : object->support_layers().front()->support_fills.polygons_covered_by_spacing())
            for (const PrintInstance& instance : object->instances()) {
                auto ex_poly_translated = support_contour;
                ex_poly_translated.translate(instance.shift_without_plate_offset());
                bbx.merge(get_extents(ex_poly_translated));
            }
        for (const auto& [key, areas] : brimAreaMap)
            if (key.object_id == printObjID)
                for (const ExPolygon& ex_poly : areas)
                    bbx.merge(get_extents(ex_poly.contour));
        object->firstLayerObjectBrimBoundingBox = bbx;
    }

    islands_area = to_polygons(islands_area_ex);

    // BBS: plate offset is applied
    const Vec3d plate_offset = print.get_plate_origin();
    Point plate_shift = Point(scaled(plate_offset.x()), scaled(plate_offset.y()));
    for (size_t iia = 0; iia < islands_area.size(); ++iia)
        islands_area[iia].translate(plate_shift);

    // Orca: keep translated brim footprints for skirt grouping.
    auto translate_area_map = [plate_shift](const auto& src) {
        auto dst = src;
        for (auto& [_, areas] : dst)
            for (ExPolygon& area : areas)
                area.translate(plate_shift);
        return dst;
    };
    if (objectBrimAreasByInstanceOut != nullptr)
        *objectBrimAreasByInstanceOut = translate_area_map(brimAreaMap);

    // Orca: Generate brims per object instance. If Combine brims is enabled,
    // Print::_make_skirt() will join the touching ones.
    for (auto iter = brimAreaMap.begin(); iter != brimAreaMap.end(); ++iter) {
        if (iter->second.empty())
            continue;
        // ORCA: with brim_match_part_filament, each part's brim prints in that part's filament.
        const PrintObject* object = print.get_object(iter->first.object_id);
        if (partFilamentBrimsOut != nullptr && object != nullptr && object->config().brim_match_part_filament.value) {
            const auto default_it = std::find_if(objPrintVec.begin(), objPrintVec.end(),
                [object](const std::pair<ObjectID, unsigned int>& item) { return item.first == object->id(); });
            const unsigned int default_filament = default_it == objPrintVec.end() || default_it->second == 0 ? 0 : default_it->second - 1;
            const PrintInstance& instance = object->instances()[iter->first.instance_id];
            std::map<unsigned int, ExPolygons> parts = part_filament_outlines(print, *object, default_filament);
            for (auto& [_, outline] : parts)
                for (ExPolygon& expoly : outline)
                    expoly.translate(instance.shift_without_plate_offset());
            ExPolygons enforcers;
            append_and_translate(enforcers, object->brim_enforcers_footprint(), instance);
            const coord_t spacing = flow.scaled_spacing();
            std::vector<GroupBrimRing> rings;
            if (const auto rings_it = groupRings.find(object->id()); rings_it != groupRings.end()) {
                rings = rings_it->second;
                for (GroupBrimRing& ring : rings) {
                    for (ExPolygon& expoly : ring.ring)
                        expoly.translate(instance.shift_without_plate_offset());
                    for (ExPolygon& expoly : ring.slices)
                        expoly.translate(instance.shift_without_plate_offset());
                }
            }
            std::vector<std::pair<unsigned int, ExPolygons>> pieces = split_brim_by_part_filament(iter->second, parts, enforcers,
                rings, default_filament, scale_(object->config().brim_object_gap.value) + 2 * spacing, 2 * spacing);
            ExtrusionEntityCollection whole;
            auto& matched = (*partFilamentBrimsOut)[iter->first];
            for (const auto& [filament, piece] : pieces) {
                ExtrusionEntityCollection brim = makeBrimInfill(piece, print, islands_area);
                if (brim.empty())
                    continue;
                whole.append(brim.entities);
                matched.emplace_back(filament, std::move(brim));
            }
            brimMap[iter->first.object_id].append(whole.entities);
            brimMapByInstance.emplace(iter->first, std::move(whole));
            continue;
        }
        ExtrusionEntityCollection brim = makeBrimInfill(iter->second, print, islands_area);
        brimMap[iter->first.object_id].append(brim.entities);
        brimMapByInstance.emplace(iter->first, std::move(brim));
    }
}
} // namespace Slic3r
