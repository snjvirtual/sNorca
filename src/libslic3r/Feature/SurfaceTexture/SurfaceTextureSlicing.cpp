// Applies painted textures to the slices of an object, and the print speed of the textures to its extrusions.
#include "SurfaceTexture.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>

#include <boost/log/trivial.hpp>
#include <tbb/parallel_for.h>

#include "libslic3r/AABBTreeLines.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"

namespace Slic3r {

using SurfaceTexture::Mapper;

namespace {

struct TexturedFacets
{
    indexed_triangle_set    its;
    std::unique_ptr<Mapper> mapper;
};

// Cut of a painted wall triangle with a layer.
struct WallSegment
{
    const Mapper *mapper;
    int           patch;
    Vec2d         normal;      // horizontal, unit length
    double        slope_scale; // displacement along the surface normal to horizontal displacement
};

// What is taken out of a layer under a textured top surface.
struct TopCut
{
    size_t     layer;
    Polygons   cut;
    ExPolygons area;
    double     speed;
};

constexpr double CloseToPaint = 0.1; // mm

// Outline of the area where the field is positive. The field is given at the corners of a grid, and is negative
// along the border of the grid.
Polygons positive_area(const std::vector<float> &field, int cols, int rows, const Vec2d &origin, double cell)
{
    // Edges of the grid are numbered 2 * corner for the edge towards +x and 2 * corner + 1 for the one towards +y.
    std::unordered_map<int64_t, int64_t> next;
    auto                                 value = [&](int x, int y) { return field[size_t(y) * cols + x]; };
    for (int y = 0; y + 1 < rows; ++y)
        for (int x = 0; x + 1 < cols; ++x) {
            const float a = value(x, y), b = value(x + 1, y), c = value(x + 1, y + 1), d = value(x, y + 1);
            const int   mask = (a > 0.f) | (b > 0.f) << 1 | (c > 0.f) << 2 | (d > 0.f) << 3;
            if (mask == 0 || mask == 15)
                continue;
            const int64_t corner = int64_t(y) * cols + x;
            const int64_t bottom = 2 * corner, top = 2 * (corner + cols), left = 2 * corner + 1, right = 2 * (corner + 1) + 1;
            // The positive side is on the left of each segment.
            switch (mask) {
            case 1: next[bottom] = left; break;
            case 2: next[right] = bottom; break;
            case 3: next[right] = left; break;
            case 4: next[top] = right; break;
            case 6: next[top] = bottom; break;
            case 7: next[top] = left; break;
            case 8: next[left] = top; break;
            case 9: next[bottom] = top; break;
            case 11: next[right] = top; break;
            case 12: next[left] = right; break;
            case 13: next[bottom] = right; break;
            case 14: next[left] = bottom; break;
            case 5:
                if (a + b + c + d > 0.f) {
                    next[bottom] = right;
                    next[top]    = left;
                } else {
                    next[bottom] = left;
                    next[top]    = right;
                }
                break;
            case 10:
                if (a + b + c + d > 0.f) {
                    next[left]  = bottom;
                    next[right] = top;
                } else {
                    next[left]  = top;
                    next[right] = bottom;
                }
                break;
            }
        }

    auto crossing = [&](int64_t edge) {
        const int64_t corner = edge / 2;
        const int     x = int(corner % cols), y = int(corner / cols);
        const bool    up = edge % 2 == 1;
        const float   f0 = value(x, y), f1 = up ? value(x, y + 1) : value(x + 1, y);
        const double  t = std::clamp(double(f0) / (double(f0) - double(f1)), 0.02, 0.98);
        return Point(scaled<coord_t>(origin.x() + cell * (x + (up ? 0. : t))), scaled<coord_t>(origin.y() + cell * (y + (up ? t : 0.))));
    };
    Polygons out;
    while (!next.empty()) {
        Polygon       polygon;
        const int64_t first = next.begin()->first;
        for (int64_t edge = first;;) {
            const auto it = next.find(edge);
            if (it == next.end())
                break;
            polygon.points.emplace_back(crossing(edge));
            edge = it->second;
            next.erase(it);
        }
        if (polygon.points.size() >= 3)
            out.emplace_back(std::move(polygon));
    }
    return out;
}

// Relief on surfaces facing up. It is cut into the layers below the surface, in steps of the layer height.
void cut_top_patch(const TexturedFacets &textured, int patch, const LayerPtrs &layers, size_t first_layer, std::vector<TopCut> &out)
{
    const Mapper &mapper = *textured.mapper;
    const double  depth  = mapper.tile().max_value() - mapper.tile().min_value();
    if (depth <= 0.)
        return;

    std::vector<size_t> triangles;
    Vec2d               lo = Vec2d::Constant(std::numeric_limits<double>::max()), hi = -lo;
    double              zmin = std::numeric_limits<double>::max(), zmax = -zmin;
    Polygons            projection;
    for (size_t i = 0; i < textured.its.indices.size(); ++i)
        if (mapper.triangle_patches()[i] == patch) {
            triangles.emplace_back(i);
            Polygon polygon;
            for (int k = 0; k < 3; ++k) {
                const Vec3d v = textured.its.vertices[textured.its.indices[i][k]].cast<double>();
                lo            = lo.cwiseMin(Vec2d(v.x(), v.y()));
                hi            = hi.cwiseMax(Vec2d(v.x(), v.y()));
                zmin          = std::min(zmin, v.z());
                zmax          = std::max(zmax, v.z());
                polygon.points.emplace_back(scaled<coord_t>(v.x()), scaled<coord_t>(v.y()));
            }
            polygon.make_counter_clockwise();
            projection.emplace_back(std::move(polygon));
        }
    const double max_lowering = depth / 0.7; // the steepest top surface
    if (layers.back()->slice_z < zmin - max_lowering || layers[first_layer]->slice_z > zmax)
        return;
    // A little larger, so no sliver is left at the edge and along shared edges.
    const Polygons area = offset(union_(projection), scaled<float>(0.03));

    constexpr int margin = 3;
    const Vec2d   size   = hi - lo;
    const double  cell   = std::max({0.1, std::sqrt(size.x() * size.y() / 4e6), std::max(size.x(), size.y()) / 8000.});
    const int     cols   = int(std::ceil(size.x() / cell)) + 1 + 2 * margin;
    const int     rows   = int(std::ceil(size.y() / cell)) + 1 + 2 * margin;
    const Vec2d   origin = lo - Vec2d::Constant(margin * cell);

    // Height of the surface and of the relief at the grid corners.
    constexpr float    nowhere = -std::numeric_limits<float>::max();
    std::vector<float> surface(size_t(cols) * rows, nowhere), stretch(surface.size(), 1.f);
    for (size_t i : triangles) {
        Vec3d p[3];
        for (int k = 0; k < 3; ++k)
            p[k] = textured.its.vertices[textured.its.indices[i][k]].cast<double>();
        const Vec3d n = (p[1] - p[0]).cross(p[2] - p[0]);
        if (n.z() <= 0.)
            continue;
        const double steep = n.norm() / n.z();
        const int    x0    = int(std::floor((std::min({p[0].x(), p[1].x(), p[2].x()}) - origin.x()) / cell));
        const int    x1    = int(std::ceil((std::max({p[0].x(), p[1].x(), p[2].x()}) - origin.x()) / cell));
        const int    y0    = int(std::floor((std::min({p[0].y(), p[1].y(), p[2].y()}) - origin.y()) / cell));
        const int    y1    = int(std::ceil((std::max({p[0].y(), p[1].y(), p[2].y()}) - origin.y()) / cell));
        for (int y = std::max(0, y0); y <= std::min(rows - 1, y1); ++y)
            for (int x = std::max(0, x0); x <= std::min(cols - 1, x1); ++x) {
                const Vec2d q      = origin + cell * Vec2d(x, y);
                bool        inside = true;
                for (int k = 0; k < 3 && inside; ++k) {
                    const Vec3d &a = p[k], &b = p[(k + 1) % 3];
                    inside = (b.x() - a.x()) * (q.y() - a.y()) - (b.y() - a.y()) * (q.x() - a.x()) >= -1e-6;
                }
                if (!inside)
                    continue;
                const float z = float(p[0].z() - (n.x() * (q.x() - p[0].x()) + n.y() * (q.y() - p[0].y())) / n.z());
                float      &s = surface[size_t(y) * cols + x];
                if (z > s) {
                    s                            = z;
                    stretch[size_t(y) * cols + x] = float(steep);
                }
            }
    }
    // Continue the surface past its border, so that the relief reaches it. The outline is cut to shape below.
    for (int pass = 0; pass + 1 < margin; ++pass) {
        const std::vector<float> before = surface;
        for (int y = 1; y + 1 < rows; ++y)
            for (int x = 1; x + 1 < cols; ++x) {
                const size_t i = size_t(y) * cols + x;
                if (before[i] != nowhere)
                    continue;
                float sum = 0.f, steep = 0.f;
                int   count = 0;
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx)
                        if (const size_t j = i + dy * cols + dx; before[j] != nowhere) {
                            sum += before[j];
                            steep += stretch[j];
                            ++count;
                        }
                if (count > 0) {
                    surface[i] = sum / count;
                    stretch[i] = steep / count;
                }
            }
    }
    std::vector<float> relief(surface.size(), nowhere);
    tbb::parallel_for(tbb::blocked_range<int>(0, rows), [&](const tbb::blocked_range<int> &range) {
        for (int y = range.begin(); y < range.end(); ++y)
            for (int x = 0; x < cols; ++x) {
                const size_t i = size_t(y) * cols + x;
                if (surface[i] != nowhere)
                    relief[i] = surface[i] + stretch[i] * float(mapper.displacement(patch, Vec3d(origin.x() + cell * x, origin.y() + cell * y, surface[i])));
            }
    });

    std::vector<size_t> affected;
    for (size_t i = first_layer; i < layers.size(); ++i)
        if (layers[i]->slice_z > zmin - max_lowering && layers[i]->slice_z <= zmax)
            affected.emplace_back(i);
    const size_t first = out.size();
    out.resize(first + affected.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, affected.size(), 1), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t k = range.begin(); k < range.end(); ++k) {
            const Layer       &layer = *layers[affected[k]];
            const float        z     = float(layer.slice_z);
            std::vector<float> field(surface.size());
            for (size_t i = 0; i < field.size(); ++i)
                // Above the relief, but not above the surface itself: that may be another part of the object.
                field[i] = surface[i] == nowhere ? -1.f : std::min(z - relief[i], surface[i] + float(layer.height) - z);
            for (int x = 0; x < cols; ++x)
                field[x] = field[size_t(rows - 1) * cols + x] = -1.f;
            for (int y = 0; y < rows; ++y)
                field[size_t(y) * cols] = field[size_t(y) * cols + cols - 1] = -1.f;
            TopCut &result = out[first + k];
            result.layer   = affected[k];
            result.speed   = mapper.params().speed;
            result.cut     = intersection(positive_area(field, cols, rows, origin, cell), area);
            if (result.speed > 0.)
                result.area = union_ex(area);
        }
    });
}

struct LayerWalls
{
    std::vector<Linef>       lines;
    std::vector<WallSegment> segments;
};

// The painted part of a contour after displacement, for the print speed.
struct TexturedRun
{
    double   speed;
    Polyline line;
};

Polygon displace_contour(const Polygon &contour, const AABBTreeLines::LinesDistancer<Linef> &distancer, const LayerWalls &walls,
                         double slice_z, double tolerance, double ramp, double spacing, bool &changed, std::vector<TexturedRun> &runs)
{
    const size_t n = contour.points.size();
    if (n < 3)
        return contour;

    std::vector<Vec2d> points(n), normals(n);
    for (size_t i = 0; i < n; ++i)
        points[i] = unscaled<double>(contour.points[i]);
    for (size_t i = 0; i < n; ++i) {
        // Away from the material, for contours as well as for holes.
        const Vec2d  d      = points[(i + 1) % n] - points[i];
        const double length = d.norm();
        normals[i]          = length > 0. ? Vec2d(d.y() / length, -d.x() / length) : Vec2d::Zero();
    }

    struct Sample
    {
        bool   painted = false;
        double shift   = 0.;
        double speed   = 0.;
    };
    auto sample_at = [&](const Vec2d &p, const Vec2d &normal) {
        Sample out;
        const auto [distance, index, nearest] = distancer.distance_from_lines_extra<false>(p);
        if (index >= walls.segments.size() || distance > tolerance)
            return out;
        const WallSegment &segment = walls.segments[index];
        // The nearest paint may be on the other side of a thin wall or around a corner.
        if (segment.normal.dot(normal) < 0.3)
            return out;
        out.painted = true;
        out.shift   = ramp * segment.slope_scale * segment.mapper->displacement(segment.patch, Vec3d(p.x(), p.y(), slice_z));
        out.speed   = segment.mapper->params().speed;
        return out;
    };

    Polygon out;
    out.points.reserve(n * 4);
    double run_speed = 0.;
    auto   emit      = [&](const Vec2d &p, double speed) {
        const Point q = scaled<coord_t>(p);
        if (speed > 0.) {
            if (run_speed != speed)
                runs.push_back({speed, {}});
            runs.back().line.points.emplace_back(q);
        }
        run_speed = speed;
        if (out.points.empty() || out.points.back() != q)
            out.points.emplace_back(q);
    };

    for (size_t i = 0; i < n; ++i) {
        const Vec2d &a = points[i], &b = points[(i + 1) % n], &normal = normals[i];
        const Vec2d &before = normals[(i + n - 1) % n], &after = normals[(i + 1) % n];
        const double length = (b - a).norm();
        if (length == 0.)
            continue;
        // On curves the direction changes gradually between the edges. Corners keep the direction of the edge.
        const bool   smooth_start = before.dot(normal) > 0.85, smooth_end = after.dot(normal) > 0.85;
        const Vec2d  start_normal = smooth_start ? Vec2d((before + normal).normalized()) : normal;
        const Vec2d  end_normal   = smooth_end ? Vec2d((after + normal).normalized()) : normal;
        const int    steps        = std::max(1, int(std::ceil(length / spacing)));
        const double nudge        = std::min(0.05, 0.25 * length);
        for (int k = smooth_start ? 1 : 0; k <= steps; ++k) {
            const double t = double(k) / steps;
            const Vec2d  p = a + t * (b - a);
            // At the ends look a little inside the edge, to find the paint of this edge and not of the next one.
            const Vec2d  probe  = a + std::clamp(t * length, nudge, length - nudge) / length * (b - a);
            Vec2d        dir    = normal;
            const double reach  = std::min(0.5 * length, 2. * spacing);
            if (const double s = t * length; s < reach)
                dir = (start_normal + (normal - start_normal) * (s / reach)).normalized();
            else if (const double e = (1. - t) * length; e < reach)
                dir = (end_normal + (normal - end_normal) * (e / reach)).normalized();
            const Sample sample = sample_at(probe, normal);
            if (!sample.painted) {
                if (k == 0 || k == steps)
                    emit(p, 0.);
                continue;
            }
            changed = true;
            emit(p + sample.shift * dir, sample.speed);
            if (k == steps && !smooth_end && sample.shift > 0. && normal.x() * after.y() - normal.y() * after.x() > 0.) {
                // Raised relief on both sides of an outer corner: fill the corner.
                const Vec2d &c = points[(i + 2) % n];
                const double l = (c - b).norm();
                if (l > 0.) {
                    const Sample next = sample_at(b + std::min(0.05, 0.25 * l) / l * (c - b), after);
                    const double cosine = normal.dot(after);
                    if (next.painted && next.shift > 0. && cosine > -0.3)
                        emit(b + std::min(sample.shift, next.shift) * (normal + after) / (1. + cosine), sample.speed);
                }
            }
        }
    }
    if (out.points.size() > 1 && out.points.front() == out.points.back())
        out.points.pop_back();
    return out;
}

// Replaces the slices of the layer by the given outline. New material goes to the region next to it.
void assign_outline(Layer &layer, const ExPolygons &outline, double reach)
{
    if (layer.region_count() == 1) {
        layer.get_region(0)->slices.set(outline, stInternal);
        return;
    }
    ExPolygons added = diff_ex(outline, layer.lslices);
    for (size_t i = 0; i < layer.region_count(); ++i) {
        LayerRegion &region = *layer.get_region(int(i));
        if (region.slices.empty())
            continue;
        const ExPolygons before = to_expolygons(region.slices.surfaces);
        ExPolygons       after  = intersection_ex(before, outline);
        if (!added.empty()) {
            const ExPolygons near = offset_ex(before, scaled<float>(reach));
            const ExPolygons mine = intersection_ex(added, near);
            if (!mine.empty()) {
                added = diff_ex(added, near);
                append(after, mine);
                after = union_safety_offset_ex(after);
            }
        }
        region.slices.set(std::move(after), stInternal);
    }
}

} // namespace

void apply_surface_textures(PrintObject &object, const std::function<void()> &throw_if_canceled)
{
    const SurfaceTexture::Slots slots = SurfaceTexture::deserialize(object.config().surface_textures.value);
    if (slots.empty() || object.layer_count() == 0)
        return;
    for (Layer *layer : object.layers())
        layer->texture_speeds.clear();

    std::vector<TexturedFacets> textured;
    for (const ModelVolume *volume : object.model_object()->volumes) {
        if (!volume->is_model_part() || !volume->is_texture_painted())
            continue;
        const Transform3d trafo = object.trafo_centered() * volume->get_matrix();
        for (const auto &[slot, params] : slots) {
            throw_if_canceled();
            indexed_triangle_set its = volume->texture_facets.get_facets_strict(*volume, EnforcerBlockerType(slot));
            if (its.indices.empty())
                continue;
            its_transform(its, trafo, true);
            TexturedFacets entry;
            entry.mapper = std::make_unique<Mapper>(its, params);
            entry.its    = std::move(its);
            textured.emplace_back(std::move(entry));
        }
    }
    if (textured.empty())
        return;
    BOOST_LOG_TRIVIAL(debug) << "Applying surface textures - begin";

    const LayerPtrs    layers(object.layers().begin(), object.layers().end());
    std::vector<float> zs;
    for (const Layer *layer : layers)
        zs.emplace_back(float(layer->slice_z));

    // Cut the painted walls into the layers.
    std::vector<LayerWalls> walls(layers.size());
    double                  spacing = 0.2, reach = 0.;
    for (const TexturedFacets &entry : textured) {
        const Mapper &mapper = *entry.mapper;
        spacing              = std::min(spacing, std::max(0.08, std::min(mapper.tile().width(), mapper.tile().height()) / 40.));
        reach                = std::max({reach, mapper.tile().max_value(), -mapper.tile().min_value()});
        for (size_t i = 0; i < entry.its.indices.size(); ++i) {
            const int patch = mapper.triangle_patches()[i];
            if (patch < 0 || mapper.patches()[patch].kind != Mapper::Kind::Wall)
                continue;
            Vec3d p[3];
            for (int k = 0; k < 3; ++k)
                p[k] = entry.its.vertices[entry.its.indices[i][k]].cast<double>();
            const Vec3d  n  = (p[1] - p[0]).cross(p[2] - p[0]).normalized();
            const double nh = std::hypot(n.x(), n.y());
            const double z0 = std::min({p[0].z(), p[1].z(), p[2].z()}), z1 = std::max({p[0].z(), p[1].z(), p[2].z()});
            for (size_t l = std::lower_bound(zs.begin(), zs.end(), float(z0)) - zs.begin(); l < zs.size() && zs[l] <= z1; ++l) {
                if (l == 0 && !mapper.params().first_layer)
                    continue;
                Vec2d cut[3];
                int   count = 0;
                for (int k = 0; k < 3; ++k) {
                    const Vec3d &a = p[k], &b = p[(k + 1) % 3];
                    if ((a.z() < zs[l]) != (b.z() < zs[l])) {
                        const Vec3d q = a + (b - a) * ((zs[l] - a.z()) / (b.z() - a.z()));
                        cut[count++]  = Vec2d(q.x(), q.y());
                    }
                }
                if (count != 2 || (cut[0] - cut[1]).squaredNorm() < 1e-12)
                    continue;
                walls[l].lines.emplace_back(cut[0], cut[1]);
                walls[l].segments.push_back({&mapper, patch, Vec2d(n.x() / nh, n.y() / nh), 1. / nh});
            }
        }
    }
    throw_if_canceled();

    // Cut the relief of the painted tops into the layers.
    std::vector<TopCut> tops;
    for (const TexturedFacets &entry : textured)
        for (size_t patch = 0; patch < entry.mapper->patches().size(); ++patch)
            if (entry.mapper->patches()[patch].kind == Mapper::Kind::Top) {
                cut_top_patch(entry, int(patch), layers, entry.mapper->params().first_layer ? 0 : std::min<size_t>(1, layers.size() - 1), tops);
                throw_if_canceled();
            }
    std::vector<std::vector<const TopCut *>> layer_tops(layers.size());
    for (const TopCut &top : tops)
        layer_tops[top.layer].emplace_back(&top);

    // The slices may already be grown or shrunk by the size compensation.
    const double compensation = std::max(std::abs(object.config().xy_contour_compensation.value), std::abs(object.config().xy_hole_compensation.value));
    const double first_layer_compensation = std::abs(object.config().elefant_foot_compensation.value);
    const double resolution               = std::max(object.print()->config().resolution.value, 0.005);

    // Outlines before the relief, of the layers that changed.
    std::vector<ExPolygons> originals(layers.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, layers.size(), 4), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t l = range.begin(); l < range.end(); ++l) {
            throw_if_canceled();
            Layer &layer = *layers[l];
            if ((walls[l].lines.empty() && layer_tops[l].empty()) || layer.lslices.empty())
                continue;
            ExPolygons               outline;
            std::vector<TexturedRun> runs;
            bool                     changed = false;
            if (walls[l].lines.empty())
                outline = layer.lslices;
            else {
                const AABBTreeLines::LinesDistancer<Linef> distancer(walls[l].lines);
                const double tolerance = CloseToPaint + compensation + (l == 0 ? first_layer_compensation : 0.);
                // Let the relief grow from the bed at no more than 45 degrees.
                const double ramp = l == 0 || reach <= 0. ? 1. : std::min(1., (layer.slice_z - layers.front()->slice_z) / reach);
                for (const ExPolygon &island : layer.lslices) {
                    Polygons rings;
                    for (size_t k = 0; k <= island.holes.size(); ++k)
                        rings.emplace_back(displace_contour(k == 0 ? island.contour : island.holes[k - 1], distancer, walls[l], layer.slice_z,
                                                            tolerance, ramp, spacing, changed, runs));
                    // Where the displaced outline crosses itself, the inverted loops are dropped.
                    append(outline, union_ex(rings, ClipperLib::pftPositive));
                }
                if (changed) {
                    outline = union_ex(outline);
                    for (ExPolygon &island : outline)
                        island.douglas_peucker(scaled<double>(0.5 * resolution));
                }
            }
            for (const TopCut *top : layer_tops[l])
                if (!top->cut.empty()) {
                    // Gaps and ridges too thin to print are left out.
                    const Polygons cut = opening(top->cut, scaled<float>(0.1));
                    if (!cut.empty()) {
                        outline = diff_ex(outline, cut);
                        changed = true;
                    }
                }
            if (changed) {
                outline.erase(std::remove_if(outline.begin(), outline.end(), [](const ExPolygon &e) { return e.area() < sqr(scaled<double>(0.1)); }),
                              outline.end());
                if (!outline.empty()) {
                    originals[l] = layer.lslices;
                    assign_outline(layer, outline, reach / 0.7 + 0.05);
                    layer.make_slices();
                }
            }

            std::map<double, Polygons> by_speed;
            for (const TexturedRun &run : runs)
                if (run.line.size() > 1)
                    polygons_append(by_speed[run.speed], offset(run.line, scaled<float>(0.8)));
            for (const TopCut *top : layer_tops[l])
                if (top->speed > 0.)
                    polygons_append(by_speed[top->speed], to_polygons(top->area));
            for (const auto &[speed, polygons] : by_speed)
                layer.texture_speeds.emplace_back(speed, union_ex(polygons));
        }
    });
    throw_if_canceled();

    tbb::parallel_for(tbb::blocked_range<size_t>(1, std::max<size_t>(1, layers.size()), 4), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t l = range.begin(); l < range.end(); ++l) {
            Layer    &layer = *layers[l];
            Polygons &relief = layer.texture_overhangs;
            relief.clear();
            if (!originals[l].empty())
                relief = to_polygons(diff_ex(layer.lslices, originals[l]));
            if (!originals[l - 1].empty())
                polygons_append(relief, to_polygons(intersection_ex(diff_ex(originals[l - 1], layers[l - 1]->lslices), layer.lslices)));
        }
    });
    throw_if_canceled();
    BOOST_LOG_TRIVIAL(debug) << "Applying surface textures - end";
}

void append_texture_overhangs(const PrintObject &object, std::vector<Polygons> &blockers)
{
    for (size_t i = 0; i < object.layer_count(); ++i)
        if (const Polygons &relief = object.get_layer(int(i))->texture_overhangs; !relief.empty()) {
            if (blockers.size() <= i)
                blockers.resize(object.layer_count());
            polygons_append(blockers[i], relief);
        }
}

// -------------------------------------------------------------------------------------------------------------------
// Print speed
// -------------------------------------------------------------------------------------------------------------------

namespace {

struct SpeedArea
{
    double     speed;
    ExPolygons area;
    std::vector<BoundingBox> boxes;
};

double speed_at(const std::vector<SpeedArea> &areas, const Point &p)
{
    for (const SpeedArea &area : areas)
        for (size_t i = 0; i < area.area.size(); ++i)
            if (area.boxes[i].contains(p) && area.area[i].contains(p))
                return area.speed;
    return 0.;
}

// Splits the path where the speed changes.
void split_by_speed(ExtrusionPath &&path, const std::vector<SpeedArea> &areas, ExtrusionPaths &out)
{
    const Points points = path.polyline.points;
    if (points.size() < 2) {
        out.emplace_back(std::move(path));
        return;
    }
    size_t begin = 0;
    double speed = 0.;
    auto   flush = [&](size_t end) {
        ExtrusionPath part(Polyline(Points(points.begin() + begin, points.begin() + end + 1)), path);
        part.texture_speed = float(speed);
        out.emplace_back(std::move(part));
    };
    for (size_t i = 0; i + 1 < points.size(); ++i) {
        const double here = speed_at(areas, (points[i] + points[i + 1]) / 2);
        if (i == 0)
            speed = here;
        else if (here != speed) {
            flush(i);
            begin = i;
            speed = here;
        }
    }
    flush(points.size() - 1);
}

void set_speeds(ExtrusionEntityCollection &collection, const std::vector<SpeedArea> &areas)
{
    for (ExtrusionEntity *&entity : collection.entities) {
        auto wanted = [](ExtrusionRole role) { return role == erExternalPerimeter || role == erOverhangPerimeter || role == erTopSolidInfill; };
        auto split  = [&](ExtrusionPaths &paths) {
            ExtrusionPaths out;
            for (ExtrusionPath &path : paths)
                if (wanted(path.role()))
                    split_by_speed(std::move(path), areas, out);
                else
                    out.emplace_back(std::move(path));
            paths = std::move(out);
        };
        if (auto *nested = dynamic_cast<ExtrusionEntityCollection *>(entity))
            set_speeds(*nested, areas);
        else if (auto *loop = dynamic_cast<ExtrusionLoop *>(entity)) {
            // Only the outer wall. Inner walls keep their speed.
            if (std::any_of(loop->paths.begin(), loop->paths.end(), [](const ExtrusionPath &p) { return p.role() == erExternalPerimeter; }))
                split(loop->paths);
        } else if (auto *multi = dynamic_cast<ExtrusionMultiPath *>(entity))
            split(multi->paths);
        else if (auto *path = dynamic_cast<ExtrusionPath *>(entity))
            if (wanted(path->role()) && !path->polyline.points.empty())
                // Infill lines and open walls take the speed at their middle.
                path->texture_speed = float(speed_at(areas, path->polyline.points[path->polyline.points.size() / 2]));
    }
}

} // namespace

void apply_texture_speeds(Layer &layer, bool walls)
{
    if (layer.texture_speeds.empty())
        return;
    std::vector<SpeedArea> areas;
    for (const auto &[speed, area] : layer.texture_speeds) {
        SpeedArea item{speed, area, {}};
        for (const ExPolygon &island : area)
            item.boxes.emplace_back(get_extents(island));
        areas.emplace_back(std::move(item));
    }
    for (size_t i = 0; i < layer.region_count(); ++i) {
        LayerRegion &region = *layer.get_region(int(i));
        set_speeds(walls ? region.perimeters : region.fills, areas);
    }
}

} // namespace Slic3r
