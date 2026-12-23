#pragma once

#include "Arrange.hpp"
#include "ExPolygon.hpp"
#include "Point.hpp"

#include <admesh/stl.h>

#include <utility>
#include <vector>

namespace Slic3r { namespace arrangement {

// The grid arranger, an alternative to the libnest2d one behind arrangement::arrange().
//
// Each item's shape (its footprint when given, else its convex hull) and every bed are turned
// into rasters of square cells, conservatively: a cell is taken when the shape touches it. Items
// go on the first bed with room. The price of the cells is up to about a cell of extra gap on
// each side of an item.
//
// With row_layout the items are laid out as blocks in rows. With group_similar, items of about
// the same footprint form one block of rows and columns, whatever they print with when several
// materials may share a plate; the block keeps each set of filaments together, one to a row or
// to a column where the counts allow. An item on its own is a block of one. The blocks go into
// rows from a corner of the bed, the deepest first: a row is as deep as its first block, and a
// later block takes the shape that best fills what the row has left, beside the last block or
// on top of it. Several row lengths are tried, and the one that places the most items in the
// smallest bed-shaped box wins, a block with a part row or mixed filaments in a row counting
// against it. A row's blocks are then spread a little so the rows end together.
//
// Without row_layout the items gather into one cluster: each takes the spot next to the others
// that grows the box around the cluster least, then slides in as far as it can, so a concave
// footprint leaves its gaps to other items, and with place_in_holes its holes too. With
// group_similar, items of about the same footprint and the same materials are placed as one block.
//
// Either way the items start from a corner of the bed and are then moved to the alignment point
// as a group, as far as they can go.
//
// It keeps the classic arranger's material rules (no high and low temperature filaments on one
// bed, and allow_multi_materials_on_same_plate), conditional bed exclusions and the excluded
// and non-preferred regions. It does not do sequential printing or belt printers, nor an
// unbounded bed: see grid_arrange_supports().
bool grid_arrange_supports(const ArrangeParams &params, const Points &bed);

void grid_arrange(ArrangePolygons &items, const ArrangePolygons &fixed, const Points &bed, const ArrangeParams &params);

// The outline of meshes seen from above, each under its transformation, for ArrangePolygon::footprint.
// The triangles are stamped onto cells of a tenth of a millimetre (coarser for a very large
// object) and the cells' outline is traced, so the time grows with the triangle count and not with
// how rough the surface is, which merging the projected triangles does. The outline covers the
// projection and reaches at most about three cells past it.
ExPolygons mesh_footprint(const std::vector<std::pair<const indexed_triangle_set *, Transform3d>> &parts);

}} // namespace Slic3r::arrangement
