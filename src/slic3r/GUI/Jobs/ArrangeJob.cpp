#include "ArrangeJob.hpp"

#include "libslic3r/BuildVolume.hpp"
#include "libslic3r/SVG.hpp"
#include "libslic3r/MTUtils.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/ModelArrange.hpp"
#include "libslic3r/IMEXArrange.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/GCode/WipeTower.hpp"

#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/format.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/plugin/PluginManager.hpp"

#include "libnest2d/common.hpp"
#include "libslic3r/Arrange.hpp"
#include <libslic3r/BoundingBox.hpp>
#include <utility>
#include "libslic3r/Point.hpp"
#include "libslic3r/Polygon.hpp"
#include <boost/log/trivial.hpp>
#include <cstddef>
#include <vector>
#include "slic3r/GUI/Selection.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoBase.hpp"
#include <set>
#include <algorithm>
#include "libslic3r/PrintConfig.hpp"
#include <map>
#include <cassert>
#include "slic3r/GUI/Jobs/Job.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/libslic3r.h"
#include <numeric>
#include <functional>
#include <exception>
#include "libslic3r/LifecycleEvents.hpp"
#include <optional>
#include "libslic3r/Geometry.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Config.hpp"
#include <cmath>
#include <string>
#include <array>
#include <tuple>
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
#include "libslic3r/GridArrange.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include <memory>
#include <mutex>

#define SAVE_ARRANGE_POLY 0

namespace Slic3r { namespace GUI {
    using ArrangePolygon = arrangement::ArrangePolygon;

void set_arrange_polygon_bed_exclusion_extruders(ArrangePolygon &polygon, const ModelObject &object,
                                                  const PartPlate &plate, const DynamicPrintConfig &config)
{
    polygon.bed_exclusion_extruder_ids.clear();
    if (active_bed_exclude_volume_mode(config) == BedExcludeVolumeMode::Shared)
        return;

    const ConfigOptionFloats *nozzle_diameters = config.opt<ConfigOptionFloats>("nozzle_diameter");
    const size_t extruder_count = nozzle_diameters != nullptr ? nozzle_diameters->size() : 0;
    if (extruder_count == 0)
        return;

    PresetBundle *preset_bundle = wxGetApp().preset_bundle;
    if (preset_bundle == nullptr)
        return;

    const DynamicPrintConfig &project_config = preset_bundle->project_config;
    // Automatic Bambu mapping may be recalculated after arrangement or differ
    // between destination plates. Leave it unresolved so every nozzle volume
    // is checked rather than embedding a temporary assignment in the item.
    if (preset_bundle->is_bbl_vendor() &&
        is_auto_filament_map_mode(plate.get_real_filament_map_mode(project_config)))
        return;

    std::set<int> extruder_ids;
    for (const auto &mapping : plate.get_object_filament_extruders(object, project_config, extruder_count))
        extruder_ids.emplace(int(mapping.second));
    polygon.bed_exclusion_extruder_ids.assign(extruder_ids.begin(), extruder_ids.end());
}

static void set_arrange_polygon_bed_exclusion_extruders_for_all_plates(ArrangePolygon &polygon,
                                                                       const ModelObject &object,
                                                                       PartPlateList &plate_list,
                                                                       const DynamicPrintConfig &config)
{
    polygon.bed_exclusion_extruder_ids.clear();
    if (active_bed_exclude_volume_mode(config) == BedExcludeVolumeMode::Shared)
        return;

    std::set<int> extruder_ids;
    for (int plate_index = 0; plate_index < plate_list.get_plate_count(); ++plate_index) {
        ArrangePolygon mapped = polygon;
        set_arrange_polygon_bed_exclusion_extruders(mapped, object, *plate_list.get_plate(plate_index), config);
        if (mapped.bed_exclusion_extruder_ids.empty()) {
            polygon.bed_exclusion_extruder_ids.clear();
            return;
        }
        extruder_ids.insert(mapped.bed_exclusion_extruder_ids.begin(), mapped.bed_exclusion_extruder_ids.end());
    }
    polygon.bed_exclusion_extruder_ids.assign(extruder_ids.begin(), extruder_ids.end());
}

// Cache the wti info
class WipeTower: public GLCanvas3D::WipeTowerInfo {
public:
    explicit WipeTower(const GLCanvas3D::WipeTowerInfo &wti)
        : GLCanvas3D::WipeTowerInfo(wti)
    {}

    explicit WipeTower(GLCanvas3D::WipeTowerInfo &&wti)
        : GLCanvas3D::WipeTowerInfo(std::move(wti))
    {}

    void apply_arrange_result(const Vec2d& tr, double rotation, int item_id)
    {
        m_pos = unscaled(tr); m_rotation = rotation;
        apply_wipe_tower();
    }

    ArrangePolygon get_arrange_polygon() const
    {
        Polygon ap({
            {scaled(m_bb.min)},
            {scaled(m_bb.max.x()), scaled(m_bb.min.y())},
            {scaled(m_bb.max)},
            {scaled(m_bb.min.x()), scaled(m_bb.max.y())}
            });

        ArrangePolygon ret;
        ret.poly.contour = std::move(ap);
        ret.translation  = scaled(m_pos);
        ret.rotation     = m_rotation;
        //BBS
        ret.name = "WipeTower";
        ret.is_virt_object = true;
        ret.is_wipe_tower = true;
        ++ret.priority;

        BOOST_LOG_TRIVIAL(debug) << " arrange: wipe tower info:" << m_bb << ", m_pos: " << m_pos.transpose();

        return ret;
    }
};

// The belt purge prism is generated from the arranged parts (ensure_belt_purge_tower),
// so arrange neither moves it nor packs around it; it reserves the prism's strip instead.
static bool is_belt_purge_prism(const ModelObject *mo)
{
    const ConfigOption *opt = mo->config.option("belt_purge_tower_object");
    return opt != nullptr && opt->getBool();
}

// BBS: add partplate logic
static WipeTower get_wipe_tower(const Plater &plater, int plate_idx)
{
    return WipeTower{plater.canvas3D()->get_wipe_tower_info(plate_idx)};
}

// Orca: the gap in mm the arranger will leave around each of the objects it is about to place, which
// is the smallest inflation update_selected_items_inflation() gives them. It is worked out on copies,
// since the arrange jobs only inflate the objects after the tower is in place.
static double arranged_object_gap(const arrangement::ArrangeParams& params, const ArrangePolygons& selected, const DynamicPrintConfig* print_cfg)
{
    if (selected.empty())
        return 0.;
    arrangement::ArrangeParams params_copy   = params;
    ArrangePolygons            selected_copy = selected;
    update_selected_items_inflation(selected_copy, print_cfg, params_copy);
    const auto by_inflation = [](const ArrangePolygon& lhs, const ArrangePolygon& rhs) { return lhs.inflation < rhs.inflation; };
    return unscale<double>(std::min_element(selected_copy.begin(), selected_copy.end(), by_inflation)->inflation);
}

// Orca: a prime tower compacted by "No sparse layers" stays low, so the toolhead comes down beside it
// at every tool change. The objects in placed have to keep from it the clearance
// compacted_tower_arrange_clearance() gives, as they do from one another when printing by object, so
// the arranger is given the tower grown by that much, less the gap it keeps around those objects
// anyway. params.compacted_tower says whether the tower is compacted at all; once grown,
// params.compacted_tower_growth holds by how much (scaled) the polygon now reaches past the tower's
// own zone, which the arranger needs to find the tower's Y span again.
static void grow_compacted_wipe_tower(arrangement::ArrangePolygon& ap, arrangement::ArrangeParams& params, const ArrangePolygons& placed)
{
    if (!params.compacted_tower || ap.poly.contour.points.empty())
        return;

    // The config init_arrange_params() read params from.
    Plater*            plater = wxGetApp().plater();
    const PrintConfig& config = plater->get_partplate_list().get_current_fff_print().config();
    // The tower's polygon holds its brim already, both the one of a tower already there and the
    // estimated one, so only the margin for the line width is left to add.
    const Polygons footprint = offset(ap.poly.contour, float(scale_(compacted_tower_footprint_padding(config, 0.))));
    if (footprint.empty())
        return;
    const CompactedTowerZone zone = compacted_wipe_tower_zone(config, footprint.front());
    if (zone.empty())
        return;
    const double   clearance = compacted_tower_arrange_clearance(placed, params, zone.body_radius);
    const coord_t  growth    = scaled(std::max(0., clearance - arranged_object_gap(params, placed, plater->config())));
    const Polygons grown     = offset(zone.hull, float(growth), jtRound, scale_(0.1));
    if (grown.empty())
        return;
    ap.poly.contour               = grown.front();
    params.compacted_tower_growth = growth;
}

arrangement::ArrangePolygon get_wipetower_arrange_poly(WipeTower* tower, arrangement::ArrangeParams& params, const ArrangePolygons& placed)
{
    ArrangePolygon ap = tower->get_arrange_polygon();
    ap.bed_idx = 0;
    ap.setter = NULL; // do not move wipe tower
    grow_compacted_wipe_tower(ap, params, placed);
    return ap;
}

// Belt printers pack their parts against the edges of the bed, so what has to stay
// free there is reserved with fixed virtual items on every plate, the way the bed's
// own exclusion areas are:
// - the strip the purge prism comes back to, flush with the far lateral edge (see
//   ensure_belt_purge_tower), when the parts use more than one filament;
// - the brim along every edge: a belt brim is printed brim_width wide for every brim
//   type but none. Between parts the brims may overlap, as on any printer.
void ArrangeJob::prepare_belt_regions(int num_plates)
{
    if (!params.is_belt || params.is_seq_print)
        return;
    const DynamicPrintConfig &config    = wxGetApp().preset_bundle->full_config();
    const BoundingBoxf        bed       = get_extents(config.opt<ConfigOptionPoints>("printable_area")->values);
    const bool                belt_is_y = params.belt_axis == 1;
    std::vector<BoundingBoxf> regions;

    std::set<int> filaments;
    for (const ArrangePolygons *items : { &m_selected, &m_unselected })
        for (const ArrangePolygon &ap : *items)
            if (!ap.is_virt_object)
                filaments.insert(ap.extrude_ids.begin(), ap.extrude_ids.end());
    if (config.opt_bool("enable_belt_purge_tower") && filaments.size() > 1) {
        // The prism is at least one millimetre per island plus the gaps between them.
        const int    islands = int(filaments.size()) - 1;
        const double width   = std::max(config.opt_float("belt_purge_tower_width"), 2. * islands - 1.) + 1.; // + the prism's edge inset
        BoundingBoxf strip   = bed;
        if (belt_is_y)
            strip.min.x() = std::max(bed.min.x(), bed.max.x() - width);
        else
            strip.min.y() = std::max(bed.min.y(), bed.max.y() - width);
        regions.push_back(strip);
    }

    // Virtual items are inflated by the one millimetre exclusion gap already.
    const double brim = config.opt_enum<BrimType>("brim_type") == btNoBrim ? 0. :
        config.opt_float("brim_width") + config.opt_float("brim_object_gap") + config.opt_float("extra_brim_width") - 1.;
    if (brim > 0.) {
        regions.emplace_back(bed.min, Vec2d(bed.min.x() + brim, bed.max.y()));
        regions.emplace_back(Vec2d(bed.max.x() - brim, bed.min.y()), bed.max);
        regions.emplace_back(bed.min, Vec2d(bed.max.x(), bed.min.y() + brim));
        regions.emplace_back(Vec2d(bed.min.x(), bed.max.y() - brim), bed.max);
    }

    for (int j = 0; j < num_plates; ++j)
        for (size_t i = 0; i < regions.size(); ++i) {
            ArrangePolygon ap;
            ap.poly.contour   = scaled(regions[i]).polygon();
            ap.translation    = Vec2crd(0, 0);
            ap.rotation       = 0.f;
            ap.is_virt_object = true;
            ap.bed_idx        = j;
            ap.height         = 1;
            ap.name           = "BeltRegion" + std::to_string(i);
            m_unselected.emplace_back(std::move(ap));
        }
}

void ArrangeJob::clear_input()
{
    const Model &model = m_plater->model();

    size_t count = 0, cunprint = 0; // To know how much space to reserve
    for (auto obj : model.objects)
        for (auto mi : obj->instances)
            mi->printable ? count++ : cunprint++;

    params.nonprefered_regions.clear();
    m_selected.clear();
    m_unselected.clear();
    m_unprintable.clear();
    m_locked.clear();
    m_unarranged.clear();
    m_uncompatible_plates.clear();
    m_wipe_towers.clear();
    m_moved_wipe_towers.clear();
    m_selected_object.clear();
    m_selected_print_time.clear();
    m_left_in_place.clear();
    m_classic_fallback = ClassicFallback::None;
    m_selected.reserve(count + 1 /* for optional wti */);
    m_unselected.reserve(count + 1 /* for optional wti */);
    m_unprintable.reserve(cunprint /* for optional wti */);
    m_locked.reserve(count + 1 /* for optional wti */);
    current_plate_index = 0;
}

namespace {
struct SlicedPrintTime
{
    double seconds;
    // What the time depends on besides the settings: the instance's rotation and scale and its object's parts.
    Matrix3d linear;
    double   volume;
};
// By model object id and instance index.
std::map<std::pair<size_t, int>, SlicedPrintTime> sliced_print_times;

double object_volume(const ModelObject &object)
{
    double volume = 0.;
    for (const ModelVolume *mv : object.volumes)
        if (mv->is_model_part())
            volume += std::max(0.f, mv->mesh().stats().volume) * std::abs(mv->get_matrix().matrix().block<3, 3>(0, 0).determinant());
    return volume;
}

Matrix3d instance_linear(const ModelInstance &instance) { return instance.get_matrix().matrix().block<3, 3>(0, 0); }
} // namespace

// A rough print time in seconds, only good for ranking objects against each other before
// slicing: the object's volume at a typical flow plus a fixed cost per layer.
static double estimate_print_time(const ModelInstance &mi, double height, double layer_height)
{
    constexpr double flow_mm3_per_s = 10.;
    constexpr double seconds_per_layer = 2.;
    const double volume = object_volume(*mi.get_object()) * std::abs(instance_linear(mi).determinant());
    return volume / flow_mm3_per_s + (layer_height > 0. ? height / layer_height : 0.) * seconds_per_layer;
}

void update_sliced_print_times(Plater &plater)
{
    PartPlateList &plates = plater.get_partplate_list();
    const Model   &model  = plater.model();
    for (int i = 0; i < plates.get_plate_count(); ++i) {
        PartPlate   *plate  = plates.get_plate(i);
        GCodeResult *result = nullptr;
        plate->get_print(nullptr, &result, nullptr);
        if (result == nullptr || !plate->is_slice_result_valid())
            continue;
        for (const GCodeProcessorResult::ObjectMass &mass : result->object_masses) {
            if (mass.print_time <= 0.f || mass.instance < 0)
                continue;
            const auto object = std::find_if(model.objects.begin(), model.objects.end(),
                                             [&mass](const ModelObject *mo) { return mo->id().id == mass.object_id; });
            if (object == model.objects.end() || size_t(mass.instance) >= (*object)->instances.size())
                continue;
            sliced_print_times[{ mass.object_id, mass.instance }] = { mass.print_time, instance_linear(*(*object)->instances[mass.instance]),
                                                                       object_volume(**object) };
        }
    }
}

std::optional<double> sliced_print_time(const ModelInstance &instance)
{
    const ModelObject &object = *instance.get_object();
    const int          index  = int(std::find(object.instances.begin(), object.instances.end(), &instance) - object.instances.begin());
    const auto         it     = sliced_print_times.find({ object.id().id, index });
    if (it == sliced_print_times.end() || !it->second.linear.isApprox(instance_linear(instance)) ||
        std::abs(it->second.volume - object_volume(object)) > 1e-6 * std::max(1., it->second.volume))
        return std::nullopt;
    return it->second.seconds;
}

namespace {
struct FootprintPart
{
    std::shared_ptr<const TriangleMesh> mesh;
    Transform3d                         trafo;
};

// Footprints worked out before, by their parts.
struct CachedFootprint
{
    std::vector<std::pair<std::weak_ptr<const TriangleMesh>, Transform3d>> parts;
    ExPolygons                                                             footprint;
};
std::mutex                  footprint_cache_mutex;
std::vector<CachedFootprint> footprint_cache;

ExPolygons footprint_of(const std::vector<FootprintPart> &parts)
{
    const auto matches = [&parts](const CachedFootprint &cached) {
        if (cached.parts.size() != parts.size())
            return false;
        for (size_t i = 0; i < parts.size(); ++i)
            if (cached.parts[i].first.lock() != parts[i].mesh || !cached.parts[i].second.isApprox(parts[i].trafo))
                return false;
        return true;
    };
    {
        std::lock_guard<std::mutex> lock(footprint_cache_mutex);
        footprint_cache.erase(std::remove_if(footprint_cache.begin(), footprint_cache.end(), [](const CachedFootprint &cached) {
            return std::any_of(cached.parts.begin(), cached.parts.end(), [](const auto &part) { return part.first.expired(); });
        }), footprint_cache.end());
        if (const auto it = std::find_if(footprint_cache.begin(), footprint_cache.end(), matches); it != footprint_cache.end())
            return it->footprint;
    }

    std::vector<std::pair<const indexed_triangle_set *, Transform3d>> meshes;
    for (const FootprintPart &part : parts)
        meshes.emplace_back(&part.mesh->its, part.trafo);
    const ExPolygons footprint = arrangement::mesh_footprint(meshes);

    std::lock_guard<std::mutex> lock(footprint_cache_mutex);
    CachedFootprint cached{{}, footprint};
    for (const FootprintPart &part : parts)
        cached.parts.emplace_back(part.mesh, part.trafo);
    footprint_cache.push_back(std::move(cached));
    return footprint;
}
} // namespace

ArrangePolygon ArrangeJob::prepare_arrange_polygon(void *model_instance, const PartPlate *mapping_plate)
{
    ModelInstance* instance = (ModelInstance*)model_instance;
    const Slic3r::DynamicPrintConfig& config = wxGetApp().preset_bundle->full_config();
    ArrangePolygon polygon = get_instance_arrange_poly(instance, config);
    // A locked position keeps the rotation too; position-locked items are fixed anyway.
    polygon.keep_rotation = instance->get_object()->arrange_lock != ArrangeLock::None;
    if (params.grid_engine) {
        // The parts in the frame of polygon.poly: the instance without its Z rotation and X and Y offset,
        // as ModelInstance::get_arrange_polygon() takes it. The meshes are shared, so the footprint can
        // be worked out off the main thread.
        Geometry::Transformation t(instance->get_transformation());
        t.set_offset(instance->get_offset().z() * Vec3d::UnitZ());
        Vec3d rotation = instance->get_rotation();
        rotation.z()   = 0.;
        t.set_rotation(rotation);
        std::vector<FootprintPart> parts;
        for (const ModelVolume *volume : instance->get_object()->volumes)
            if (volume->is_model_part())
                parts.push_back({volume->mesh_ptr(), t.get_matrix() * volume->get_matrix()});
        polygon.get_footprint = [parts = std::move(parts)]() { return footprint_of(parts); };
    }
    if (mapping_plate != nullptr)
        set_arrange_polygon_bed_exclusion_extruders(polygon, *instance->get_object(), *mapping_plate, config);
    return polygon;
}

void ArrangeJob::prepare_selected() {
    PartPlateList& plate_list = m_plater->get_partplate_list();

    clear_input();

    Model& model = m_plater->model();
    bool selected_is_locked = false;
    //BBS: remove logic for unselected object
    //double stride = bed_stride_x(m_plater);

    std::vector<const Selection::InstanceIdxsList*>
        obj_sel(model.objects.size(), nullptr);

    for (auto& s : m_plater->get_selection().get_content())
        if (s.first < int(obj_sel.size()))
            obj_sel[size_t(s.first)] = &s.second;

    // Go through the objects and check if inside the selection
    for (size_t oidx = 0; oidx < model.objects.size(); ++oidx) {
        const Selection::InstanceIdxsList* instlist = obj_sel[oidx];
        ModelObject* mo = model.objects[oidx];
        if (is_belt_purge_prism(mo))
            continue;

        std::vector<bool> inst_sel(mo->instances.size(), false);

        if (instlist)
            for (auto inst_id : *instlist)
                inst_sel[size_t(inst_id)] = true;

        for (size_t i = 0; i < inst_sel.size(); ++i) {
            ModelInstance* mi = mo->instances[i];
            ArrangePolygon&& ap = prepare_arrange_polygon(mo->instances[i]);
            set_arrange_polygon_bed_exclusion_extruders_for_all_plates(
                ap, *mo, plate_list, wxGetApp().preset_bundle->full_config());
            //BBS: partplate_list preprocess
            //remove the locked plate's instances, neither in selected, nor in un-selected
            bool locked = plate_list.preprocess_arrange_polygon(oidx, i, ap, inst_sel[i]);
            if (!locked)
                {
                ArrangePolygons& cont = mo->instances[i]->printable ?
                    (inst_sel[i] ? m_selected :
                        m_unselected) :
                    m_unprintable;

                ap.itemid = cont.size();
                cont.emplace_back(std::move(ap));
                }
            else
                {
                //skip this object due to be locked in plate
                ap.itemid = m_locked.size();
                m_locked.emplace_back(std::move(ap));
                if (inst_sel[i])
                    selected_is_locked = true;
                BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": skip locked instance, obj_id %1%, instance_id %2%, name %3%") % oidx % i % mo->name;
                }
            }
        }


    // If the selection was empty arrange everything
    //if (m_selected.empty()) m_selected.swap(m_unselected);
    if (m_selected.empty()) {
        if (!selected_is_locked)
            m_selected.swap(m_unselected);
        else {
            m_plater->get_notification_manager()->push_notification(NotificationType::BBLPlateInfo,
                NotificationManager::NotificationLevel::WarningNotificationLevel, into_u8(_L("All the selected objects are on a locked plate.\nCannot auto-arrange these objects.")));
            }
        }

    prepare_wipe_tower();
    prepare_belt_regions(MAX_NUM_PLATES);


    // The strides have to be removed from the fixed items. For the
    // arrangeable (selected) items bed_idx is ignored and the
    // translation is irrelevant.
    //BBS: remove logic for unselected object
    //for (auto &p : m_unselected) p.translation(X) -= p.bed_idx * stride;
}

void ArrangeJob::prepare_all() {
    clear_input();

    PartPlateList& plate_list = m_plater->get_partplate_list();    
    for (size_t i = 0; i < plate_list.get_plate_count(); i++) {
        PartPlate* plate = plate_list.get_plate(i);
        bool same_as_global_print_seq = true;
        plate->get_real_print_seq(&same_as_global_print_seq);
        if (plate->is_locked() == false && !same_as_global_print_seq) {
            plate->lock(true);
            m_uncompatible_plates.push_back(i);
        }
    }


    Model &model = m_plater->model();
    bool selected_is_locked = false;
    const double layer_height = wxGetApp().preset_bundle->full_config().opt_float("layer_height");
    update_sliced_print_times(*m_plater);
    // Per item, by itemid, its estimate and its time from slicing, if any.
    std::vector<double>                estimates;
    std::vector<std::optional<double>> sliced;

    // Go through the objects and check if inside the selection
    for (size_t oidx = 0; oidx < model.objects.size(); ++oidx) {
        ModelObject *mo = model.objects[oidx];
        if (is_belt_purge_prism(mo))
            continue;

        for (size_t i = 0; i < mo->instances.size(); ++i) {
            ModelInstance * mi = mo->instances[i];
            ArrangePolygon&& ap = prepare_arrange_polygon(mo->instances[i]);
            set_arrange_polygon_bed_exclusion_extruders_for_all_plates(
                ap, *mo, plate_list, wxGetApp().preset_bundle->full_config());
            // A position-locked instance stays where it is: other items keep clear of it when it is
            // printable, and an unprintable one is just left alone.
            const bool keep_position = mo->arrange_lock == ArrangeLock::Position;
            //BBS: partplate_list preprocess
            //remove the locked plate's instances, neither in selected, nor in un-selected
            bool locked = plate_list.preprocess_arrange_polygon(oidx, i, ap, !keep_position);
            if (!locked && keep_position && !mi->printable) {
                ap.itemid = m_locked.size();
                m_locked.emplace_back(std::move(ap));
            }
            else if (!locked)
            {
                ArrangePolygons& cont = keep_position ? m_unselected : mi->printable ? m_selected : m_unprintable;

                ap.itemid = cont.size();
                if (&cont == &m_selected) {
                    m_selected_object.push_back(int(oidx));
                    estimates.push_back(estimate_print_time(*mi, ap.height, layer_height));
                    sliced.push_back(sliced_print_time(*mi));
                }
                cont.emplace_back(std::move(ap));
            }
            else
            {
                //skip this object due to be locked in plate
                ap.itemid = m_locked.size();
                m_locked.emplace_back(std::move(ap));
                selected_is_locked = true;
                BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": skip locked instance, obj_id %1%, instance_id %2%") % oidx % i;
            }
        }
    }


    // Scale the estimates of the items not sliced to the times of those that were.
    double sliced_sum = 0., estimated_sum = 0.;
    for (size_t i = 0; i < sliced.size(); ++i)
        if (sliced[i]) {
            sliced_sum += *sliced[i];
            estimated_sum += estimates[i];
        }
    const double scale = sliced_sum > 0. && estimated_sum > 0. ? sliced_sum / estimated_sum : 1.;
    for (size_t i = 0; i < sliced.size(); ++i)
        m_selected_print_time.push_back(sliced[i] ? *sliced[i] : estimates[i] * scale);

    // If the selection was empty arrange everything
    //if (m_selected.empty()) m_selected.swap(m_unselected);
    if (m_selected.empty()) {
        if (!selected_is_locked) {
            m_plater->get_notification_manager()->push_notification(NotificationType::BBLPlateInfo,
                NotificationManager::NotificationLevel::WarningNotificationLevel, into_u8(_L("No arrangeable objects are selected.")));
        }
        else {
            m_plater->get_notification_manager()->push_notification(NotificationType::BBLPlateInfo,
                NotificationManager::NotificationLevel::WarningNotificationLevel, into_u8(_L("All the selected objects are on a locked plate.\nCannot auto-arrange these objects.")));
        }
    }

    prepare_wipe_tower();

    const DynamicPrintConfig& current_config = wxGetApp().preset_bundle->prints.get_edited_preset().config;
    bool   enable_wrapping = current_config.option<ConfigOptionBool>("enable_wrapping_detection")->value;

    // add the virtual object into unselect list if has
    plate_list.preprocess_exclude_areas(m_unselected, wxGetApp().preset_bundle->full_config(), enable_wrapping, MAX_NUM_PLATES);
    prepare_belt_regions(MAX_NUM_PLATES);
}

arrangement::ArrangePolygon estimate_wipe_tower_info(int plate_index, std::set<int>& extruder_ids)
{
    PartPlateList& ppl = wxGetApp().plater()->get_partplate_list();
    const auto& full_config = wxGetApp().preset_bundle->full_config();
    int plate_count = ppl.get_plate_count();
    int plate_index_valid = std::min(plate_index, plate_count - 1);

    // we have to estimate the depth using the extruder number of all plates
    int extruder_size = extruder_ids.size();

    Vec3d wipe_tower_size, wipe_tower_pos;
    auto arrange_poly = ppl.get_plate(plate_index_valid)->estimate_wipe_tower_polygon(full_config, plate_index, wipe_tower_pos, wipe_tower_size, extruder_size);
    arrange_poly.bed_idx = plate_index;
    return arrange_poly;
}

// 准备料塔。逻辑如下：
// 1. 以下几种情况不需要料塔：
//    1）料塔被禁用，
//    2）逐件打印，
//    3）不允许不同材料落在相同盘，且没有多色对象
// 2. 以下情况需要料塔：
//    1）某对象是多色对象；
//    2）打开了支撑，且支撑体与接触面使用的是不同材料
//    3）允许不同材料落在相同盘，且所有选定对象中使用了多种热床温度相同的材料
//     （所有对象都是单色的，但不同对象的材料不同，例如：对象A使用红色PLA，对象B使用白色PLA）
void ArrangeJob::prepare_wipe_tower()
{
    bool need_wipe_tower = false;

    // if wipe tower is explicitly disabled, no need to estimate
    DynamicPrintConfig& current_config = wxGetApp().preset_bundle->prints.get_edited_preset().config;
    auto                op = current_config.option("enable_prime_tower");
    bool enable_prime_tower = op && op->getBool();
    if (!enable_prime_tower || params.is_seq_print) return;

    // Belt printers have no classic wipe tower; purging goes into the belt purge
    // prism, whose strip prepare_belt_regions() reserves.
    if (params.is_belt)
        return;

    bool smooth_timelapse = false;
    auto sop = current_config.option("timelapse_type");
    if (sop) { smooth_timelapse = sop->getInt() == TimelapseType::tlSmooth; }
    if (smooth_timelapse) { need_wipe_tower = true; }

    // estimate if we need wipe tower for all plates:
    // need wipe tower if some object has multiple extruders (has paint-on colors or support material)
    for (const auto& item : m_selected) {
        std::set<int> obj_extruders;
        obj_extruders.insert(item.extrude_ids.begin(), item.extrude_ids.end());
        if (obj_extruders.size() > 1) {
            need_wipe_tower = true;
            BOOST_LOG_TRIVIAL(info) << "arrange: need wipe tower because object " << item.name << " has multiple extruders (has paint-on colors)";
            break;
        }
    }

    // if multile extruders have same bed temp, we need wipe tower
    // 允许不同材料落在相同盘，且所有选定对象中使用了多种热床温度相同的材料
    if (params.allow_multi_materials_on_same_plate) {
        std::map<int, std::set<int>> bedTemp2extruderIds;
        for (const auto& item : m_selected)
            for (auto id : item.extrude_ids) { bedTemp2extruderIds[item.bed_temp].insert(id); }
        for (const auto& be : bedTemp2extruderIds) {
            if (be.second.size() > 1) {
                need_wipe_tower = true;
                BOOST_LOG_TRIVIAL(info) << "arrange: need wipe tower because allow_multi_materials_on_same_plate=true and we have multiple extruders of same type";
                break;
            }
        }
    }
    BOOST_LOG_TRIVIAL(info) << "arrange: need_wipe_tower=" << need_wipe_tower;


    ArrangePolygon    wipe_tower_ap;
    wipe_tower_ap.name = "WipeTower";
    wipe_tower_ap.is_virt_object = true;
    wipe_tower_ap.is_wipe_tower = true;
    const GLCanvas3D* canvas3D = static_cast<const GLCanvas3D*>(m_plater->canvas3D());

    std::set<int> extruder_ids;
    PartPlateList& ppl = wxGetApp().plater()->get_partplate_list();
    int plate_count = ppl.get_plate_count();
    if (!only_on_partplate) {
        extruder_ids = ppl.get_extruders(true);
    }

    int bedid_unlocked = 0;
    for (int bedid = 0; bedid < MAX_NUM_PLATES; bedid++) {
        int plate_index_valid = std::min(bedid, plate_count - 1);
        PartPlate* pl = ppl.get_plate(plate_index_valid);
        if(bedid<plate_count && pl->is_locked())
            continue;
        if (auto wti = get_wipe_tower(*m_plater, bedid)) {
            // wipe tower is already there
            wipe_tower_ap = get_wipetower_arrange_poly(&wti, params, m_selected);
            wipe_tower_ap.bed_idx = bedid_unlocked;
            m_wipe_towers.emplace_back(bedid, m_unselected.size());
            m_unselected.emplace_back(wipe_tower_ap);
        }
        else if (need_wipe_tower) {
            if (only_on_partplate) {
                auto plate_extruders = pl->get_extruders(true);
                extruder_ids.clear();
                extruder_ids.insert(plate_extruders.begin(), plate_extruders.end());
            }
            wipe_tower_ap = estimate_wipe_tower_info(bedid, extruder_ids);
            grow_compacted_wipe_tower(wipe_tower_ap, params, m_selected);
            wipe_tower_ap.bed_idx = bedid_unlocked;
            m_unselected.emplace_back(wipe_tower_ap);
        }
        bedid_unlocked++;
    }
}


//BBS: prepare current part plate for arranging
void ArrangeJob::prepare_partplate() {
    clear_input();

    PartPlateList& plate_list = m_plater->get_partplate_list();
    PartPlate* plate = plate_list.get_curr_plate();
    current_plate_index = plate_list.get_curr_plate_index();
    assert(plate != nullptr);

    if (plate->empty())
    {
        //no instances on this plate
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": no instances in current plate!");

        return;
    }

    if (plate->is_locked()) {
        m_plater->get_notification_manager()->push_notification(NotificationType::BBLPlateInfo,
            NotificationManager::NotificationLevel::WarningNotificationLevel, into_u8(_L("This plate is locked.\nCannot auto-arrange on this plate.")));
        return;
    }

    Model& model = m_plater->model();

    // Go through the objects and check if inside the selection
    for (size_t oidx = 0; oidx < model.objects.size(); ++oidx)
    {
        ModelObject* mo = model.objects[oidx];
        if (is_belt_purge_prism(mo))
            continue;
        for (size_t inst_idx = 0; inst_idx < mo->instances.size(); ++inst_idx)
        {
            bool             in_plate = plate->contain_instance(oidx, inst_idx) || plate->intersect_instance(oidx, inst_idx);
            ArrangePolygon&& ap = prepare_arrange_polygon(mo->instances[inst_idx], plate);

            ArrangePolygons& cont = mo->instances[inst_idx]->printable ?
                (in_plate ? m_selected : m_unselected) :
                m_unprintable;
            bool locked = plate_list.preprocess_arrange_polygon_other_locked(oidx, inst_idx, ap, in_plate);
            if (in_plate && mo->arrange_lock == ArrangeLock::Position) {
                if (mo->instances[inst_idx]->printable) {
                    // Fixed on the plate's bed 0, in the plate's frame as preprocess_arrange_polygon()
                    // puts fixed items; finalize() maps it back to the plate.
                    const int row = current_plate_index / plate_list.get_plate_cols(), col = current_plate_index % plate_list.get_plate_cols();
                    ap.translation(X) -= scaled<double>(plate_list.plate_stride_x() * col);
                    ap.translation(Y) += scaled<double>(plate_list.plate_stride_y() * row);
                    ap.bed_idx = 0;
                    ap.itemid  = m_unselected.size();
                    m_unselected.emplace_back(std::move(ap));
                } else {
                    // Left where it is, as the instances on other plates are.
                    ap.bed_idx = arrangement::UNARRANGED;
                    ap.itemid  = m_locked.size();
                    m_locked.emplace_back(std::move(ap));
                }
            }
            else if (!locked)
            {
                ap.itemid = cont.size();
                cont.emplace_back(std::move(ap));
            }
            else
            {
                //skip this object due to be not in current plate, treated as locked
                ap.itemid = m_locked.size();
                m_locked.emplace_back(std::move(ap));
                //BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": skip locked instance, obj_id %1%, name %2%") % oidx % mo->name;
            }
        }
    }

    // BBS
    if (auto wti = get_wipe_tower(*m_plater, current_plate_index)) {
        ArrangePolygon&& ap = get_wipetower_arrange_poly(&wti, params, m_selected);
        m_wipe_towers.emplace_back(current_plate_index, m_unselected.size());
        m_unselected.emplace_back(std::move(ap));
    }

    const DynamicPrintConfig &current_config  = wxGetApp().preset_bundle->prints.get_edited_preset().config;
    bool   enable_wrapping = current_config.option<ConfigOptionBool>("enable_wrapping_detection")->value;

    // add the virtual object into unselect list if has
    plate_list.preprocess_exclude_areas(
        m_unselected, wxGetApp().preset_bundle->full_config(), enable_wrapping, current_plate_index + 1);
    prepare_belt_regions(current_plate_index + 1);
}

// Snapshot each plate's IMEX zones on the main thread, so process() never has to touch
// PartPlate's IMEX cache; see the members' declaration for why that matters. The beds are the
// arranger's: arranging one plate packs into bed 0, and arranging all of them numbers the beds
// over the unlocked plates, as postprocess_bed_index_for_selected() maps them back.
void ArrangeJob::prepare_imex_zones()
{
    m_imex = {};
    PartPlateList& plate_list = m_plater->get_partplate_list();
    std::vector<PartPlate*> plates;
    if (only_on_partplate)
        plates.push_back(plate_list.get_curr_plate());
    else
        for (int i = 0; i < plate_list.get_plate_count(); ++i)
            if (!plate_list.get_plate(i)->is_locked())
                plates.push_back(plate_list.get_plate(i));

    for (PartPlate* plate : plates) {
        std::optional<ImexArrangeZones> zones;
        if (const std::optional<BoundingBoxf> pz = plate ? plate->imex_primary_zone() : std::nullopt) {
            const Vec2d o = plate->get_origin().head<2>();
            zones = ImexArrangeZones{BoundingBoxf(Vec2d(pz->min - o), Vec2d(pz->max - o)), {}};
            for (const BoundingBoxf3& strip : plate->imex_collision_zones())
                zones->collision_zones.emplace_back(Vec2d(strip.min.head<2>() - o), Vec2d(strip.max.head<2>() - o));
        }
        m_imex.beds.push_back(std::move(zones));
    }
    m_imex.adds_plates = !only_on_partplate;
    m_imex.read_config(wxGetApp().preset_bundle->full_config());
}

//BBS: add partplate logic
void ArrangeJob::prepare()
{
    m_plater->get_notification_manager()->push_notification(NotificationType::ArrangeOngoing,
        NotificationManager::NotificationLevel::RegularNotificationLevel, _u8L("Arranging..."));
    m_plater->get_notification_manager()->bbl_close_plateinfo_notification();

    params = init_arrange_params(m_plater);
    const GLCanvas3D::ArrangeSettings &settings = m_plater->canvas3D()->get_arrange_settings();
    m_keep_on_plate = settings.keep_on_plate;
    m_mode          = int(settings.mode);

    //BBS update extruder params and speed table before arranging
    const Slic3r::DynamicPrintConfig& config = wxGetApp().preset_bundle->full_config();
    auto& print = wxGetApp().plater()->get_partplate_list().get_current_fff_print();
    auto print_config = print.config();
    int numExtruders = wxGetApp().preset_bundle->filament_presets.size();

    Model::setExtruderParams(config, numExtruders);
    Model::setPrintSpeedTable(config, print_config);

    int state = m_plater->get_prepare_state();
    if (state == Job::JobPrepareState::PREPARE_STATE_DEFAULT) {
        only_on_partplate = false;
        prepare_all();
    }
    else if (state == Job::JobPrepareState::PREPARE_STATE_MENU) {
        only_on_partplate = true;   // only arrange items on current plate
        prepare_partplate();
    }

    // After prepare_all(), which locks the plates it must leave alone.
    prepare_imex_zones();

    if (settings.move_wipe_tower_to_corner)
        move_wipe_towers_to_corners();


#if SAVE_ARRANGE_POLY
    if (1)
    { // subtract excluded region and get a polygon bed
        auto& print = wxGetApp().plater()->get_partplate_list().get_current_fff_print();
        auto print_config = print.config();
        bed_poly.points = get_bed_shape(*m_plater->config());
        Polygons exclude_polys = get_bed_excluded_area(print_config);
        bed_poly = diff({ bed_poly }, exclude_polys)[0];
    }

    BoundingBox bbox = bed_poly.bounding_box();
    Point center = bbox.center();
    auto polys_to_draw = m_selected;
    for (auto it = polys_to_draw.begin(); it != polys_to_draw.end(); it++) {
        it->poly.translate(center);
        bbox.merge(it->poly);
    }
    SVG svg("SVG/arrange_poly.svg", bbox);
    if (svg.is_opened()) {
        svg.draw_outline(bed_poly);
        //svg.draw_grid(bbox, "gray", scale_(0.05));
        std::vector<std::string> color_array = { "red","black","yellow","gree","blue" };
        for (auto it = polys_to_draw.begin(); it != polys_to_draw.end(); it++) {
            std::string color = color_array[(it - polys_to_draw.begin()) % color_array.size()];
            svg.add_comment(it->name);
            svg.draw_text(get_extents(it->poly).min, it->name.c_str(), color.c_str());
            svg.draw_outline(it->poly, color);
        }
    }
#endif

    check_unprintable();
}

void ArrangeJob::check_unprintable()
{
    for (auto it = m_selected.begin(); it != m_selected.end();) {
        if (it->poly.area() < 0.001 || it->height > params.printable_height + BuildVolume::SceneEpsilon)
        {
#if SAVE_ARRANGE_POLY
            SVG svg(data_dir() + "/SVG/arrange_unprintable_"+it->name+".svg", get_extents(it->poly));
            if (svg.is_opened())
                svg.draw_outline(it->poly);
#endif
            if (it->poly.area() < 0.001) {
                auto msg = (boost::format(
                    _u8L("Object %s has zero size and can't be arranged."))
                    % it->name).str();
                m_plater->get_notification_manager()->push_notification(NotificationType::BBLPlateInfo,
                    NotificationManager::NotificationLevel::WarningNotificationLevel, msg);
            }
            m_unprintable.push_back(*it);
            it = m_selected.erase(it);
        }
        else
            it++;
    }
}

// Makes the arranger take the items in decreasing order of key, ahead of its own order.
static void order_items(ArrangePolygons &items, const std::function<double(const ArrangePolygon &)> &key)
{
    std::vector<size_t> order(items.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return key(items[a]) > key(items[b]); });
    for (size_t rank = 0; rank < order.size(); ++rank)
        items[order[rank]].priority = int(order.size() - rank);
}

static double item_area(const ArrangePolygon &ap) { return std::abs(ap.poly.area()); }

static double item_longest_side(const ArrangePolygon &ap)
{
    const BoundingBox bb = get_extents(ap.poly);
    return double(std::max(bb.size().x(), bb.size().y()));
}

void ArrangeJob::process(Ctl &ctl)
{
    static const auto arrangestr = _u8L("Arranging");
    ctl.update_status(0, arrangestr);
    ctl.call_on_main_thread([this]{ prepare(); }).wait();;

    auto & partplate_list = m_plater->get_partplate_list();

    const Slic3r::DynamicPrintConfig& global_config = wxGetApp().preset_bundle->full_config();
    PresetBundle* preset_bundle = wxGetApp().preset_bundle;
    const bool is_bbl = wxGetApp().preset_bundle->is_bbl_vendor();
    if (is_bbl && params.avoid_extrusion_cali_region && global_config.opt_bool("scan_first_layer"))
        partplate_list.preprocess_nonprefered_areas(m_unselected, MAX_NUM_PLATES);

    update_arrange_items(m_selected, m_unselected, m_plater->config(), params);

    Points      bedpts = get_shrink_bedpts(m_plater->config(),params);

    // Keep the parts on IDEX/IQEX plates in their primary zones; see ImexArranger.
    const ImexArranger imex(m_imex, params, bedpts);
    bedpts = imex.bed_shape();
    imex.add_keep_outs(m_unselected);

    if (params.grid_engine && arrangement::grid_arrange_supports(params, bedpts)) {
        // The grid arranger arranges the objects by their real outlines.
        const size_t count = m_selected.size() + m_unselected.size();
        size_t       done  = 0;
        for (ArrangePolygons *list : {&m_selected, &m_unselected})
            for (ArrangePolygon &ap : *list) {
                if (ctl.was_canceled())
                    return;
                if (ap.get_footprint) {
                    ctl.update_status(int(done * 100 / count), _u8L("Measuring the outlines of the objects"));
                    ap.footprint = ap.get_footprint();
                }
                ++done;
            }
    } else if (params.grid_engine)
        m_classic_fallback = params.is_seq_print ? ClassicFallback::ByObject : ClassicFallback::Belt;

    bool   enable_wrapping = global_config.option<ConfigOptionBool>("enable_wrapping_detection")->value;
    partplate_list.preprocess_exclude_areas(params.excluded_regions, global_config, enable_wrapping, 1, scale_(1));

    BOOST_LOG_TRIVIAL(debug) << "arrange bedpts:" << bedpts[0].transpose() << ", " << bedpts[1].transpose() << ", " << bedpts[2].transpose() << ", " << bedpts[3].transpose();

    params.stopcondition = [&ctl]() { return ctl.was_canceled(); };

    params.progressind = [this, &ctl](unsigned num_finished, std::string str = "") {
        // TRN Progress status. %1% is the name of the object being arranged.
        ctl.update_status(num_finished * 100 / status_range(), GUI::format(_u8L("Arranging %1%"), str));
    };

    {
        BOOST_LOG_TRIVIAL(warning)<< "Arrange full params: "<< params.to_json();
        BOOST_LOG_TRIVIAL(info) << boost::format("arrange: items selected before arranging: %1%") % m_selected.size();
        for (auto selected : m_selected) {
            BOOST_LOG_TRIVIAL(debug) << selected.name << ", extruder: " << selected.extrude_ids.back() << ", bed: " << selected.bed_idx << ", filemant_type:" << selected.filament_temp_type
                << ", trans: " << selected.translation.transpose();
        }
        BOOST_LOG_TRIVIAL(debug) << "arrange: items unselected before arrange: " << m_unselected.size();
        for (auto item : m_unselected)
            BOOST_LOG_TRIVIAL(debug) << item.name << ", bed: " << item.bed_idx << ", trans: " << item.translation.transpose()
            <<", bbox:"<<get_extents(item.poly).min.transpose()<<","<<get_extents(item.poly).max.transpose();
    }

    const Arranger arrange = [&](ArrangePolygons &items, const ArrangePolygons &fixed, const arrangement::ArrangeParams &p) {
        const ArrangePolygons before = imex.active() ? items : ArrangePolygons();
        arrangement::arrange(items, fixed, bedpts, p);
        if (!ctl.was_canceled())
            imex.finish(items, before, fixed, p);
    };
    using Mode = GLCanvas3D::ArrangeSettings::Mode;
    const auto run = [&] {
        if (only_on_partplate && m_keep_on_plate)
            arrange_keeping_on_plate(arrange);
        else if (!only_on_partplate && m_mode == int(Mode::FewestPlates))
            arrange_fewest_plates(arrange);
        else if (!only_on_partplate && m_mode == int(Mode::LongestPlates))
            arrange_most_time_per_plate(arrange);
        else if (!only_on_partplate && m_mode == int(Mode::OnePerPlate))
            arrange_one_object_per_plate(arrange);
        else
            arrange(m_selected, m_unselected, params);
    };
    // Items without a place first, then the plates used.
    const auto cost = [this] {
        int unfit = int(m_left_in_place.size()), plates = 0;
        for (const ArrangePolygon &ap : m_selected)
            if (ap.bed_idx < 0)
                ++unfit;
            else
                plates = std::max(plates, ap.bed_idx + 1);
        return std::make_pair(unfit, plates);
    };
    const ArrangePolygons selected = m_selected;
    run();
    // A tower moved to a corner keeps a comfort margin from the plate's edges, which can take
    // the room the objects need beside it. When they did not all fit on one plate, arrange
    // again with the towers against the edges, and keep that when it fits more.
    if (!m_moved_wipe_towers.empty() && cost() > std::make_pair(0, 1) && !ctl.was_canceled()) {
        const auto            first_cost     = cost();
        const ArrangePolygons first_selected = m_selected, first_fixed = m_unselected;
        const auto            first_towers   = m_moved_wipe_towers;
        const auto            first_left     = m_left_in_place;
        m_selected = selected;
        m_left_in_place.clear();
        move_wipe_towers_to_corners(WIPE_TOWER_MARGIN);
        run();
        if (ctl.was_canceled() || cost() >= first_cost) {
            m_selected          = first_selected;
            m_unselected        = first_fixed;
            m_moved_wipe_towers = first_towers;
            m_left_in_place     = first_left;
        }
    }

    // sort by item id
    std::sort(m_selected.begin(), m_selected.end(), [](auto a, auto b) {return a.itemid < b.itemid; });
    {
        BOOST_LOG_TRIVIAL(info) << boost::format("arrange: items selected after arranging: %1%") % m_selected.size();
        for (auto selected : m_selected)
            BOOST_LOG_TRIVIAL(debug) << selected.name << ", extruder: " << selected.extrude_ids.back() << ", bed: " << selected.bed_idx
                                     << ", bed_temp: " << selected.first_bed_temp << ", print_temp: " << selected.print_temp
                                     << ", trans: " << unscale<double>(selected.translation(X)) << ","<< unscale<double>(selected.translation(Y));
        BOOST_LOG_TRIVIAL(debug) << "arrange: items unselected after arrange: "<< m_unselected.size();
        for (auto item : m_unselected)
            BOOST_LOG_TRIVIAL(debug) << item.name << ", bed: " << item.bed_idx << ", trans: " << item.translation.transpose();
    }

    // put unpackable items to m_unprintable so they goes outside
    bool we_have_unpackable_items = false;
    for (auto item : m_selected) {
        if (item.bed_idx < 0) {
            //BBS: already processed in m_selected
            //m_unprintable.push_back(std::move(item));
            we_have_unpackable_items = true;
        }
    }

    // finalize just here.
    ctl.update_status(100,
        ctl.was_canceled() ? _u8L("Arranging canceled.") :
        we_have_unpackable_items ? _u8L("Arranging complete, but some items were not able to be arranged. Reduce spacing and try again.") : _u8L("Arranging done."));
}

// The arranger packs greedily in one order, so an item it cannot place gets a new plate
// even when another order fits everything. Try a few orders and keep the first that fits
// the plate; when none does, leave the items that never fit where they were.
// The rules about which filaments may share a plate do not apply: an item they refuse would stay
// on this plate anyway, only unarranged.
void ArrangeJob::arrange_keeping_on_plate(const Arranger &arrange)
{
    const std::vector<std::function<double(const ArrangePolygon &)>> orders = { nullptr, item_area, item_longest_side };
    const auto on_plate = [](const ArrangePolygons &items) {
        return std::count_if(items.begin(), items.end(), [](const ArrangePolygon &ap) { return ap.bed_idx == 0; });
    };

    ArrangePolygons            selected = m_selected, fixed = m_unselected;
    arrangement::ArrangeParams p        = params;
    arrangement::allow_any_materials_together(selected, fixed, p);

    ArrangePolygons best;
    for (const auto &key : orders) {
        ArrangePolygons items = selected;
        if (key)
            order_items(items, key);
        arrange(items, fixed, p);
        if (best.empty() || on_plate(items) > on_plate(best))
            best = std::move(items);
        if (on_plate(best) == ptrdiff_t(best.size()) || params.stopcondition())
            break;
    }

    for (size_t i = 0; i < best.size(); ++i)
        if (best[i].bed_idx != 0) {
            // Keep it where it is: bed 0 maps back to this plate, and an applied item is not moved.
            best[i] = m_selected[i];
            best[i].bed_idx    = 0;
            best[i].is_applied = 1;
            m_left_in_place.push_back(best[i].name);
        }
    m_selected = std::move(best);
}

// The arranger already opens a plate only for an item no plate has room for, so fewer
// plates come from a better packing order: try a few and keep the one using fewest plates.
// Each order runs twice: once as the arranger picks a plate, which is the plate whose spot
// scores best and so is often the emptier one, and once filling each plate before the next.
void ArrangeJob::arrange_fewest_plates(const Arranger &arrange)
{
    const std::vector<std::function<double(const ArrangePolygon &)>> orders = { nullptr, item_area, item_longest_side };
    // Unarranged items first, then the plates used.
    const auto cost = [](const ArrangePolygons &items) {
        int unfit = 0, plates = 0;
        for (const ArrangePolygon &ap : items)
            if (ap.bed_idx < 0)
                ++unfit;
            else
                plates = std::max(plates, ap.bed_idx + 1);
        return std::make_pair(unfit, plates);
    };

    ArrangePolygons best;
    for (const bool first_fit : { false, true })
        for (const auto &key : orders) {
            arrangement::ArrangeParams p = params;
            p.first_fit = first_fit;
            ArrangePolygons items = m_selected;
            if (key)
                order_items(items, key);
            arrange(items, m_unselected, p);
            if (params.stopcondition())
                return;
            if (best.empty() || cost(items) < cost(best))
                best = std::move(items);
        }
    m_selected = std::move(best);
}

// Fills the plates one at a time, each with as much print time as fits on it: packing a
// plate is a knapsack of the remaining objects' times, so try a few orders and keep the one
// that puts the most time on it. Packed objects stay where they are as fixed items while the
// next plate is packed, so a later, smaller object can still take a gap on an earlier plate.
void ArrangeJob::arrange_most_time_per_plate(const Arranger &arrange)
{
    arrangement::ArrangeParams p = params;
    p.first_fit = true; // an object takes the first plate with room, not the emptiest

    // Until it is arranged, an item's itemid is its index in m_selected.
    const auto time = [this](const ArrangePolygon &ap) { return m_selected_print_time[ap.itemid]; };
    const std::vector<std::function<double(const ArrangePolygon &)>> orders = {
        time,
        [&](const ArrangePolygon &ap) { return time(ap) / std::max(item_area(ap), 1.); },
        item_area,
    };

    std::vector<size_t> left(m_selected.size());
    std::iota(left.begin(), left.end(), 0);
    ArrangePolygons fixed = m_unselected;
    for (int plate = 0; !left.empty(); ++plate) {
        const auto on_plate = [plate](const ArrangePolygon &ap) { return ap.bed_idx >= 0 && ap.bed_idx <= plate; };
        ArrangePolygons best;
        double          best_time = -1.;
        for (const auto &key : orders) {
            ArrangePolygons items;
            for (size_t i : left)
                items.push_back(m_selected[i]);
            order_items(items, key);
            arrange(items, fixed, p);
            if (params.stopcondition())
                return;
            double placed_time = 0.;
            size_t placed      = 0;
            for (size_t k = 0; k < items.size(); ++k)
                if (on_plate(items[k])) {
                    placed_time += time(m_selected[left[k]]);
                    ++placed;
                }
            if (placed_time > best_time) {
                best_time = placed_time;
                best      = std::move(items);
            }
            if (placed == left.size())
                break; // everything fits, no order can do better
        }

        // Keep what landed on this plate or in a gap of an earlier one, and pack the rest again.
        // When nothing fits even this plate, more plates will not help: take the packing as it is.
        const bool take_all = plate + 1 >= MAX_NUM_PLATES || std::none_of(best.begin(), best.end(), on_plate);
        std::vector<size_t> next;
        for (size_t k = 0; k < best.size(); ++k) {
            const size_t i = left[k];
            if (take_all || on_plate(best[k])) {
                const int itemid = m_selected[i].itemid;
                m_selected[i]        = best[k];
                m_selected[i].itemid = itemid; // the arranger renumbers it in packing order
                fixed.push_back(m_selected[i]);
            } else
                next.push_back(i);
        }
        if (take_all)
            break;
        left = std::move(next);
    }
}

// Arranges each object, with all its instances, alone on the next plate. An object whose
// instances need more than one plate takes as many as it needs.
void ArrangeJob::arrange_one_object_per_plate(const Arranger &arrange)
{
    std::map<int, std::vector<size_t>> objects;
    for (size_t i = 0; i < m_selected.size(); ++i)
        objects[m_selected[i].itemid < int(m_selected_object.size()) ? m_selected_object[m_selected[i].itemid] : -1].push_back(i);

    int plate = 0;
    for (const auto &[obj_idx, indices] : objects) {
        if (params.stopcondition())
            return;
        ArrangePolygons items;
        for (size_t i : indices)
            items.push_back(m_selected[i]);
        // The fixed items of this plate and the ones after it, numbered from this plate.
        ArrangePolygons fixed;
        for (const ArrangePolygon &ap : m_unselected)
            if (ap.bed_idx >= plate) {
                fixed.push_back(ap);
                fixed.back().bed_idx -= plate;
            }
        arrange(items, fixed, params);

        int next = plate;
        for (size_t k = 0; k < indices.size(); ++k) {
            ArrangePolygon &ap = m_selected[indices[k]];
            ap = items[k];
            if (ap.bed_idx >= 0) {
                ap.bed_idx += plate;
                if (ap.bed_idx >= MAX_NUM_PLATES)
                    ap.bed_idx = -1; // out of plates, left beside them like any item that does not fit
                else
                    next = std::max(next, ap.bed_idx + 1);
            }
        }
        plate = next;
    }
}

ArrangeJob::ArrangeJob() : m_plater{wxGetApp().plater()} { }

static std::string concat_strings(const std::set<std::string> &strings,
                                  const std::string &delim = "\n")
{
    return std::accumulate(
        strings.begin(), strings.end(), std::string(""),
        [delim](const std::string &s, const std::string &name) {
            return s + name + delim;
        });
}

void ArrangeJob::finalize(bool canceled, std::exception_ptr &eptr) {
    try {
        if (eptr)
            std::rethrow_exception(eptr);
    } catch (libnest2d::GeometryException &) {
        show_error(m_plater, _(L("Arrange failed. "
                                 "Found some exceptions when processing object geometries.")));
        eptr = nullptr;
    } catch (...) {
        eptr = std::current_exception();
    }

    if (canceled || eptr)
        return;

    // Nothing could be placed: leave the plates and the instances exactly as they were.
    // Rebuilding the plates would only re-home the instances by their bounds, which moves
    // a too large item to whichever plate it happens to reach over.
    const bool nothing_arranged = !m_selected.empty() &&
        std::all_of(m_selected.begin(), m_selected.end(), [](const ArrangePolygon &ap) { return !ap.is_arranged(); });
    if (nothing_arranged) {
        m_plater->get_notification_manager()->close_notification_of_type(NotificationType::ArrangeOngoing);
        m_plater->m_arrange_running.store(false);
        return;
    }

    // Unprintable items go to the last virtual bed
    int beds = 0;

    //BBS: partplate
    PartPlateList& plate_list = m_plater->get_partplate_list();
    //clear all the relations before apply the arrangement results
    if (only_on_partplate) {
        plate_list.clear(false, false, true, current_plate_index);
    }
    else
        plate_list.clear(false, false, true, -1);
    //BBS: adjust the bed_index, create new plates, get the max bed_index
    for (ArrangePolygon& ap : m_selected) {
        //if (ap.bed_idx < 0) continue;  // bed_idx<0 means unarrangable
        //BBS: partplate postprocess
        if (only_on_partplate)
            plate_list.postprocess_bed_index_for_current_plate(ap);
        else
            plate_list.postprocess_bed_index_for_selected(ap);

        beds = std::max(ap.bed_idx, beds);

        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": arrange selected %4%: bed_id %1%, trans {%2%,%3%}") % ap.bed_idx % unscale<double>(ap.translation(X)) % unscale<double>(ap.translation(Y)) % ap.name;
    }

    //BBS: adjust the bed_index, create new plates, get the max bed_index
    for (ArrangePolygon& ap : m_unselected)
    {
        if (ap.is_virt_object)
            continue;

        //BBS: partplate postprocess
        if (!only_on_partplate)
            plate_list.postprocess_bed_index_for_unselected(ap);
        else
            // Only position-locked objects of the plate are fixed here, on its bed 0.
            plate_list.postprocess_bed_index_for_current_plate(ap);

        beds = std::max(ap.bed_idx, beds);
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":arrange unselected %4%: bed_id %1%, trans {%2%,%3%}") % ap.bed_idx % unscale<double>(ap.translation(X)) % unscale<double>(ap.translation(Y)) % ap.name;
    }

    for (ArrangePolygon& ap : m_locked) {
        beds = std::max(ap.bed_idx, beds);

        plate_list.postprocess_arrange_polygon(ap, false);

        ap.apply();
    }

    // Apply the arrange result to all selected objects
    for (ArrangePolygon& ap : m_selected) {
        //BBS: partplate postprocess
        plate_list.postprocess_arrange_polygon(ap, true);

        ap.apply();
    }

    // Apply the arrange result to unselected objects(due to the sukodu-style column changes, the position of unselected may also be modified)
    for (ArrangePolygon& ap : m_unselected)
    {
        if (ap.is_virt_object)
            continue;

        //BBS: partplate postprocess
        plate_list.postprocess_arrange_polygon(ap, false);

        ap.apply();
    }

    // Move the unprintable items to the last virtual bed.
    // Note ap.apply() moves relatively according to bed_idx, so we need to subtract the orignal bed_idx
    for (ArrangePolygon& ap : m_unprintable) {
        ap.bed_idx = beds + 1;
        plate_list.postprocess_arrange_polygon(ap, true);

        ap.apply();
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":arrange m_unprintable: name: %4%, bed_id %1%, trans {%2%,%3%}") % ap.bed_idx % unscale<double>(ap.translation(X)) % unscale<double>(ap.translation(Y)) % ap.name;
    }

    {
        Slic3r::LifecycleEventContext ctx;
        ctx.code = Slic3r::LifecycleEvtCode::Ok;
        ctx.msg = "arranged";
        Slic3r::fire_lifecycle_event(Slic3r::LifecycleEvent::ObjectTransformed, ctx);
    }

    m_plater->update();
    // BBS
    //wxGetApp().obj_manipul()->set_dirty();

    if (m_classic_fallback != ClassicFallback::None)
        m_plater->get_notification_manager()->push_notification(NotificationType::BBLPlateInfo,
            NotificationManager::NotificationLevel::WarningNotificationLevel,
            m_classic_fallback == ClassicFallback::ByObject ?
                _u8L("The grid arranger does not support printing by object, so the classic arranger was used.") :
                _u8L("The grid arranger does not support belt printers, so the classic arranger was used."));

    if (!m_left_in_place.empty())
        m_plater->get_notification_manager()->push_notification(NotificationType::BBLPlateInfo,
            NotificationManager::NotificationLevel::WarningNotificationLevel,
            GUI::format(_L_PLURAL("%1% object did not fit on the plate and was left where it was:\n%2%",
                                  "%1% objects did not fit on the plate and were left where they were:\n%2%", m_left_in_place.size()),
                        m_left_in_place.size(), concat_strings(std::set<std::string>(m_left_in_place.begin(), m_left_in_place.end()))));

    if (!m_unarranged.empty()) {
        std::set<std::string> names;
        for (ModelInstance *mi : m_unarranged)
            names.insert(mi->get_object()->name);

        m_plater->get_notification_manager()->push_notification(GUI::format(
            _L("Arrangement ignored the following objects which can't fit into a single bed:\n%s"),
            concat_strings(names, "\n")));
    }
    m_plater->get_notification_manager()->close_notification_of_type(NotificationType::ArrangeOngoing);

    // Before the plates are rebuilt, which can remove a plate and its tower position.
    for (const auto &[plate_idx, pos] : m_moved_wipe_towers)
        set_wipe_tower_position(plate_idx, pos);

    //BBS: reload all objects due to arrange. Plates are never recycled here: arranging
    // must not remove a plate the user created, even when the arrange left it empty.
    if (only_on_partplate) {
        plate_list.rebuild_plates_after_arrangement(false, true, current_plate_index);
    }
    else {
        // Orca fork: the Arrange all plates modes other than Default repack every plate, so they
        // remove the plates they leave empty, as arranging all plates did before.
        plate_list.rebuild_plates_after_arrangement(m_mode != int(GLCanvas3D::ArrangeSettings::Mode::Default), true);
    }

    // unlock the plates we just locked
    for (int i : m_uncompatible_plates)
        plate_list.get_plate(i)->lock(false);

    // BBS: update slice context and gcode result.
    m_plater->update_slicing_context_to_current_partplate();

    // The plates were rebuilt in arrange order, so the GLVolume ids are stale until the scene reloads.
    m_plater->get_view3D_canvas3D()->reload_scene(true);

    wxGetApp().obj_list()->reload_all_plates();

    m_plater->update();

    m_plater->m_arrange_running.store(false);
}

void ArrangeJob::move_wipe_towers_to_corners(double margin)
{
    const Points bed = get_bed_shape(*m_plater->config());
    m_moved_wipe_towers.clear();
    for (const auto &[plate_idx, item_idx] : m_wipe_towers) {
        ArrangePolygon &tower = m_unselected[item_idx];
        if (move_wipe_tower_to_corner(tower, m_unselected, bed, params.compacted_tower_growth, margin))
            m_moved_wipe_towers.emplace_back(plate_idx, unscaled(tower.translation));
    }
}

bool move_wipe_tower_to_corner(ArrangePolygon &tower, const ArrangePolygons &fixed, const Points &bed, coord_t growth, double margin)
{
    Polygons obstacles;
    for (const ArrangePolygon &item : fixed)
        if (&item != &tower && !item.is_wipe_tower && item.bed_idx == tower.bed_idx)
            append(obstacles, offset(item.transformed_poly().contour, float(scaled(WIPE_TOWER_MARGIN) + std::max<coord_t>(0, item.inflation))));

    // The polygon of a tower compacted by "No sparse layers" reaches `growth` past the tower on
    // every side, which keeps the objects away from the toolhead coming down to it. Only the tower
    // itself has to go in the corner; the margin around it may hang off the plate.
    const Polygon grown    = tower.transformed_poly().contour;
    BoundingBox   tower_bb = get_extents(grown);
    if (growth > 0) {
        tower_bb.min += Point(growth, growth);
        tower_bb.max -= Point(growth, growth);
    }
    const BoundingBox bed_bb = get_extents(bed);
    const Point       size   = tower_bb.size();
    // The tower's position ranges, keeping the comfort margin from the plate edges where the
    // plate leaves room for it.
    auto anchors = [&bed_bb, &size](double margin) {
        const Point m(scaled(margin), scaled(margin));
        return std::make_pair(Point(bed_bb.min + m), Point(bed_bb.max - size - m));
    };
    auto [lo, hi] = anchors(margin);
    if (lo.x() > hi.x() || lo.y() > hi.y())
        std::tie(lo, hi) = anchors(WIPE_TOWER_MARGIN);
    if (lo.x() > hi.x() || lo.y() > hi.y())
        return false;

    std::array<Point, 4> corners{lo, Point(hi.x(), lo.y()), hi, Point(lo.x(), hi.y())};
    std::sort(corners.begin(), corners.end(), [&tower_bb](const Point &a, const Point &b) {
        return (a - tower_bb.min).cast<double>().squaredNorm() < (b - tower_bb.min).cast<double>().squaredNorm();
    });
    Polygon footprint = BoundingBox(Point::Zero(), size).polygon();
    if (growth > 0) {
        footprint = grown;
        footprint.translate(-tower_bb.min);
    }
    for (const Point &corner : corners)
        if (const std::optional<Point> anchor = nearest_clear_wipe_tower_anchor(BoundingBox(corner, corner), footprint, obstacles, corner)) {
            tower.translation += *anchor - tower_bb.min;
            return true;
        }
    return false;
}

void set_wipe_tower_position(int plate_idx, const Vec2d &pos)
{
    DynamicConfig &proj_cfg = wxGetApp().preset_bundle->project_config;
    ConfigOptionFloat x(pos.x()), y(pos.y());
    proj_cfg.option<ConfigOptionFloats>("wipe_tower_x", true)->set_at(&x, plate_idx, 0);
    proj_cfg.option<ConfigOptionFloats>("wipe_tower_y", true)->set_at(&y, plate_idx, 0);
}

std::optional<arrangement::ArrangePolygon>
get_wipe_tower_arrangepoly(const Plater &plater, arrangement::ArrangeParams &params, const arrangement::ArrangePolygons &placed)
{
    int id = plater.canvas3D()->fff_print()->get_plate_index();
    if (auto wti = get_wipe_tower(plater, id))
        return get_wipetower_arrange_poly(&wti, params, placed);

    return {};
}

//BBS: add sudoku-style stride
double bed_stride_x(const Plater* plater) {
    double bedwidth = plater->build_volume().bounding_box().size().x();
    return (1. + LOGICAL_BED_GAP) * bedwidth;
}

double bed_stride_y(const Plater* plater) {
    double beddepth = plater->build_volume().bounding_box().size().y();
    return (1. + LOGICAL_BED_GAP) * beddepth;
}

// call before get selected and unselected
arrangement::ArrangeParams init_arrange_params(Plater *p)
{
    arrangement::ArrangeParams         params;
    GLCanvas3D::ArrangeSettings       &settings     = p->canvas3D()->get_arrange_settings();
    auto                              &print        = wxGetApp().plater()->get_partplate_list().get_current_fff_print();
    const PrintConfig                 &print_config = print.config();

    float object_skirt_offset = print.object_skirt_offset();

    params.clearance_height_to_rod             = print_config.extruder_clearance_height_to_rod.value;
    params.clearance_height_to_lid             = print_config.extruder_clearance_height_to_lid.value;
    params.clearance_dist_to_rod               = print_config.extruder_clearance_dist_to_rod.value;
    params.clearance_radius                    = print_config.extruder_clearance_radius.value + object_skirt_offset * 2;
    params.object_skirt_offset                 = object_skirt_offset;
    params.printable_height                    = print_config.printable_height.value;
    params.allow_rotations                     = settings.enable_rotation;
    params.nozzle_height                       = print_config.nozzle_height.value;
    params.align_center                        = print_config.best_object_pos.value;
    params.allow_multi_materials_on_same_plate = settings.allow_multi_materials_on_same_plate;
    params.avoid_extrusion_cali_region         = settings.avoid_extrusion_cali_region;
    params.is_seq_print                        = settings.is_seq_print;
    params.min_obj_distance                    = scaled(settings.distance);
    params.align_to_y_axis                     = settings.align_to_y_axis;
    params.grid_engine                         = !settings.classic_engine;
    params.place_in_holes                      = settings.place_in_holes;
    params.group_similar                       = settings.group_similar;
    // Putting an object inside another's hole takes the search for single spots.
    params.row_layout                          = !settings.place_in_holes;
    if (settings.center_on_plate)
        params.align_center = Vec2d(0.5, 0.5);
    if (print_config.belt_printer.value) {
        // Parts print in belt order: the belt runs across the gantry's tilt axis, a
        // rotation about X prints toward +Y and one about Y toward -X (see
        // BeltTransform), a negative angle flips that, and a tilted layer reaches
        // cot(angle) * height past a part's far edge.
        const BeltRotationAxis axis   = print_config.belt_slice_rotation.value;
        const double           angle  = print_config.belt_slice_rotation_angle.value;
        const bool             tilted = (axis == BeltRotationAxis::X || axis == BeltRotationAxis::Y) && std::abs(angle) > EPSILON;
        params.is_belt         = true;
        params.belt_axis       = axis == BeltRotationAxis::Y ? 0 : 1;
        params.belt_reversed   = tilted && ((axis == BeltRotationAxis::Y) != (angle < 0.));
        params.belt_tilt_slope = tilted ? float(1. / std::tan(Geometry::deg2rad(std::clamp(std::abs(angle), 5., 90.)))) : 0.f;
    }

    int state = p->get_prepare_state();
    if (state == Job::JobPrepareState::PREPARE_STATE_MENU) {
        PartPlateList &plate_list = p->get_partplate_list();
        PartPlate *    plate      = plate_list.get_curr_plate();
        bool plate_same_as_global = true;
        params.is_seq_print       = plate->get_real_print_seq(&plate_same_as_global) == PrintSequence::ByObject;
        // if plate's print sequence is not the same as global, the settings.distance is no longer valid, we set it to auto
        if (!plate_same_as_global)
            params.min_obj_distance = 0;
    }

    if (params.is_seq_print) {
        params.bed_shrink_x = BED_SHRINK_SEQ_PRINT;
        params.bed_shrink_y = BED_SHRINK_SEQ_PRINT;
    }

    // Orca: the same condition as the slicer's clearance check for a compacted prime tower. Smooth
    // timelapse and wrapping detection keep the tower at full height, and printing by object has a
    // clearance check of its own.
    params.compacted_tower = !params.is_seq_print && wipe_tower_sparse_layers_skipped(print_config);
    return params;
}

}} // namespace Slic3r::GUI
