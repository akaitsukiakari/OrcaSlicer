# Brim on parts, brim enforcers and brim painting

Three ways to put a brim on only some of an object: a part can carry its own brim settings, a brim enforcer
volume marks an area of the first layer to fill with brim, and painted edges get a brim or none.

## Per-part brim settings

The brim settings are object settings (`PrintObjectConfig`), so the region configs that modifiers and parts
feed never see them. `part_brim_options()` (PrintConfig) lists the three a model part may override:
`brim_type`, `brim_width` and `brim_object_gap`. Everything else about the brim (flow, filament, ear angles,
EFC outline, combining) stays per object.

The brim is already built per group of parts that touch on the first layer
(`PrintObject::firstLayerObjGroups()`), and a group has a single outline. So the settings are resolved per
group, in `group_brim_settings()` (Brim.cpp): each part's settings are the object's overlaid with its own,
and the group takes those of a part that prints a brim over one that does not, then the widest. Parts that
must differ have to stand apart on the first layer.

The code only takes the per-group path when some part of the object has one of the keys
(`has_part_brim_settings()`), so an object without part overrides produces the same brim as before. On that
path each group keeps its own gap: the area kept clear of brim is the union of every group's footprint
grown by its own gap, plus the bare first-layer footprint for anything no group covers.

`PrintObject::has_brim()` also answers true when a part asks for a brim (`has_part_brim()`), since the brim
step, the extruder list and the support trimming all key off it.

Changes to a part's brim keys are invisible to the region diff in `Print::apply()`, so
`model_part_brim_configs_changed()` compares them and invalidates `posSupportMaterial`, which is how an
object brim change invalidates the brim too.

In the GUI the part tab (`TabPrintPart`) lists the three keys next to the region keys and hides them when
the selection holds anything but model parts. `SettingsFactory::get_options(true)` lists them so the object
list shows a part's brim overrides.

## Brim enforcers

`ModelVolumeType::BRIM_ENFORCER` is a non-printing helper volume, like a support enforcer.
`PrintObject::brim_enforcers_footprint()` slices the enforcers at the first layer's slice height, and
`outer_inner_brim_area()` adds that footprint to the object's brim area whatever the object's brim type. The
object's islands and no-brim areas are cut out of it in the same pass as every other brim area, so an
enforcer that overlaps the object fills only the space around it. The existing rule that a brim area must
touch an object island or another brim keeps a stray enforcer from printing an isolated patch.

Adding, removing, moving or retyping an enforcer is handled with the other helper volumes in
`Print::apply()`: it invalidates `posSupportMaterial` and syncs the volume list without a reslice.

## Brim painting

"Outer only" puts a brim around the outside of every first-layer island, also of one that stands inside
another island's hole. Painting decides it edge by edge: `ModelVolume::brim_facets` holds enforcers (these
edges get a brim, whatever the brim type) and blockers (these get none). It works on model parts, through
`GLGizmoBrimPaint`, a facet painter like the support and seam ones. Mouse ears (`brim_points`) are separate.

The brim is a property of the first-layer outline, not of facets, so `outer_inner_brim_area()` maps the paint
onto the outline, per group of touching parts:

- `painted_first_layer_facets()` cuts the painted facets to the height of the first layer and projects them onto
  the bed. Paint that ends above the first layer has no effect.
- `outline_spans_near_facets()` finds the spans of each contour and hole edge within a tolerance of a projected
  facet; the tolerance covers the elephant foot and XY compensations. It works on spans along the edges because a
  brush splits the surface into a great many small facets, and growing and uniting those as polygons can take
  minutes.
- `outline_stretches()` joins the spans into stretches. A painted bottom face touches all of its edges, so it
  sets them all.
- `band_along_outline()` turns the stretches into the band of brim beside them. Bands are cut from, or added
  to, the brim of that island only, so blocking an edge leaves the brim of a neighboring island alone except
  for one brim line kept clear along the blocked edge.

A painted wall takes the convex corners at its ends with it: the tolerance carries the paint just around them.
Blockers win over enforcers. An enforced edge takes the object's or part's brim width and gap, and the
configured width where an automatic brim works out to none. That is why both settings stay editable with
"No brim".

An enforcer makes `PrintObject::has_brim()` true, like a brim enforcer volume. A change of paint invalidates
`posSupportMaterial` (`model_brim_painting_data_changed()`), which regenerates the brim without a reslice.
Belt printers ignore the paint.

## Brim in each part's filament

`brim_match_part_filament` (an object setting, off by default) prints each part's brim in that part's outer
wall filament. A brim is generated as one area per object instance, so the split happens after that area is
final, in `make_brim()`. `outer_inner_brim_area()` keeps the brim each group of touching parts generated,
before clipping, and `split_brim_by_part_filament()` then:

- gives each enforcer footprint whole to the part filament whose first-layer outline it touches most;
- gives each group's brim to the parts of that group only, whole when they share a filament, else to the
  nearest of them. A brim that runs close to another part, as it does in a narrow gap, never takes that
  part's filament;
- gives what is left to the nearest part, by growing the part outlines in steps of two brim lines.

What reaches no part, and the brim of a part printed with a mixed filament, keeps the object's brim filament
(`brim_filament_id`, else the default). The option stays editable when the object's brim is off, since parts
and enforcers can still print one.
Each piece is filled on its own, so the brim lines follow the boundary between two pieces.

`make_brim()` reports the pieces per instance, and `Print` turns each piece into its own
`SkirtBrimGroup::Brim` with `part_filament` set. Such brims are never combined with others. The G-code
writer tracks every brim it still owes rather than every instance, since an instance now owns several, and
prints a `part_filament` brim only in the pass of its own filament, at the start of that pass, the same way
as a brim with a chosen filament. The part filaments already print on the first layer, so tool ordering
needs nothing more.

## 3MF

A brim enforcer is stored with `subtype="modifier_part"`, a `brim_enforcer` metadata key set to 1, and no
settings. A slicer that does not know the key drops it as an unknown setting and loads an inert modifier;
without settings that modifier changes nothing. Per-part brim keys are ordinary volume settings, which a
slicer without this feature loads and ignores.

Brim painting is the triangle attribute `paint_brim` (`slic3rpe:brim` in the PrusaSlicer format), which other
slicers ignore.
