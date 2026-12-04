#ifndef FILLBEDJOB_HPP
#define FILLBEDJOB_HPP

#include "ArrangeJob.hpp"
#include "slic3r/GUI/Jobs/Job.hpp"
#include "libslic3r/Arrange.hpp"
#include "libslic3r/Point.hpp"
#include <exception>
#include <optional>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI {

class Plater;

class FillBedJob : public Job
{
    // Objects being copied, and the instance of each that the copies are made from.
    std::vector<int> m_object_idxs;
    std::vector<int> m_instance_idxs;

    using ArrangePolygon  = arrangement::ArrangePolygon;
    using ArrangePolygons = arrangement::ArrangePolygons;

    ArrangePolygons m_selected;
    ArrangePolygons m_unselected;
    //BBS: add partplate related logic
    ArrangePolygons m_locked;;

    Points m_bedpts;

    arrangement::ArrangeParams params;

    int m_status_range = 0;
    Plater *m_plater;

    bool m_instances;

    // The plate and new position of a prime tower prepare() moved to a corner.
    std::optional<std::pair<int, Vec2d>> m_moved_wipe_tower;

public:

    void prepare();
    void process(Ctl &ctl) override;

    FillBedJob(bool instances = false);

    int status_range() const
    {
        return m_status_range;
    }

    void finalize(bool canceled, std::exception_ptr &e) override;
};

}} // namespace Slic3r::GUI

#endif // FILLBEDJOB_HPP
