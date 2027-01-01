#ifndef libslic3r_SurfaceTexture_hpp_
#define libslic3r_SurfaceTexture_hpp_

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <admesh/stl.h>

#include "libslic3r/Point.hpp"
#include "libslic3r/Polygon.hpp"

// Relief textures for painted surfaces.
//
// A surface is painted with a texture slot (1 to MaxSlots). The settings of the slots are kept in the object
// option "surface_textures", as the text produced by serialize(). The same code drives the live preview of the
// texture gizmo and the slicer, so both show the same relief.
namespace Slic3r::SurfaceTexture {

static constexpr int MaxSlots = 8;
// Longest side of an imported image, in pixels.
static constexpr int MaxImageSize = 256;

enum class Direction : int { Raise = 0, Center, Engrave };
enum class Mapping : int { Auto = 0, Wrap, Flat };
enum class ImageTiling : int { Blend = 0, Mirror, Repeat };

// Height map, one byte per pixel, row 0 on top. 0 is low, 255 is high.
struct Image
{
    std::string          name;
    int                  width  = 0;
    int                  height = 0;
    std::vector<uint8_t> pixels;

    bool valid() const { return width > 0 && height > 0 && pixels.size() == size_t(width) * size_t(height); }
    bool operator==(const Image &rhs) const { return name == rhs.name && width == rhs.width && height == rhs.height && pixels == rhs.pixels; }
};

struct Params
{
    std::string pattern      = "knurl"; // id from patterns(), or "image"
    double      size         = 6.;      // mm, width of one repeat
    double      stretch      = 1.;      // height of one repeat relative to its natural height
    double      rotation     = 0.;      // degrees
    double      displacement = 0.6;     // mm, depth of the relief
    double      bump         = 0.;      // mm, extra depth of the fine detail (edges and grain)
    double      sharpness    = 50.;     // 0 soft, 50 as designed, 100 hard edged
    double      shift_x      = 0.;      // mm
    double      shift_y      = 0.;      // mm
    double      edge_fade    = 0.;      // mm over which the relief fades out towards the border of the painted area
    double      speed        = 0.;      // mm/s, 0 keeps the speed of the feature
    Direction   direction    = Direction::Raise;
    Mapping     mapping      = Mapping::Auto;
    ImageTiling tiling       = ImageTiling::Blend;
    bool        invert       = false;
    bool        first_layer  = false;   // also texture the layer touching the bed
    std::shared_ptr<const Image> image;

    void clamp();
    bool operator==(const Params &rhs) const;
    bool operator!=(const Params &rhs) const { return !(*this == rhs); }
};

// Key is the slot, 1 based.
using Slots = std::map<int, Params>;

std::string serialize(const Slots &slots);
// Never throws. Slots that cannot be read are left out.
Slots       deserialize(const std::string &text);

struct Pattern
{
    const char *id;
    const char *name;     // English, translated by the GUI
    const char *category; // English, translated by the GUI
    double      aspect;   // natural height / width of a repeat
    Params      defaults;
};
const std::vector<Pattern> &patterns();
const Pattern              *find_pattern(const std::string &id);

// One repeat of the relief. It is periodic in both directions. Values are in mm along the surface normal.
class Tile
{
public:
    explicit Tile(const Params &params);

    // u and v are in repeats. Bilinear, periodic.
    double sample(double u, double v) const;

    int    cols() const { return m_cols; }
    int    rows() const { return m_rows; }
    float  at(int col, int row) const { return m_data[size_t(row) * m_cols + col]; }
    double min_value() const { return m_min; }
    double max_value() const { return m_max; }
    // Size of a repeat in mm, before it is adjusted to close around the object.
    double width() const { return m_width; }
    double height() const { return m_height; }

private:
    int                m_cols{0}, m_rows{0};
    double             m_width{1.}, m_height{1.};
    double             m_min{0.}, m_max{0.};
    std::vector<float> m_data;
};

// Maps painted triangles to the texture.
class Mapper
{
public:
    struct Border;
    enum class Kind : int { None = 0, Wall, Top };

    struct Patch
    {
        Kind   kind = Kind::None;
        bool   wrap = false;
        // The pattern closes on itself around the object.
        bool   seamless = false;
        // Wrap: whole repeats along the two texture axes in one turn.
        int    repeats_u = 0, repeats_v = 0;
        // Size and rotation in use, after closing the pattern around the object.
        double size = 0., rotation = 0.;
        double circumference = 0.;

        // Internals of the projection.
        Vec2d               center{0., 0.};
        Vec2d               tangent{1., 0.};
        double              z0 = 0.;
        double              flip = 1.;
        std::vector<double> arc;          // arc length by angle
        double              m[4]{1., 0., 0., 1.}; // mm to repeats
        Vec2d               shift{0., 0.};
        std::shared_ptr<const Border> border; // only with edge_fade
    };

    // Coordinates are in mm, Z is up. Translating the facets does not change the result.
    Mapper(const indexed_triangle_set &facets, const Params &params);

    const Params             &params() const { return m_params; }
    const Tile               &tile() const { return m_tile; }
    const std::vector<Patch> &patches() const { return m_patches; }
    // Index into patches() for each triangle, or -1 where the texture does not apply (surfaces facing down).
    const std::vector<int>   &triangle_patches() const { return m_triangle_patch; }

    Vec2d  texture_coordinates(int patch, const Vec3d &p) const;
    // Displacement along the surface normal in mm, positive is outwards.
    // Top surfaces are only ever cut into: their highest point stays at the surface.
    double displacement(int patch, const Vec3d &p) const;

    // Largest overhang angle in degrees the relief makes on an upright wall, ignoring the steepest 2 %.
    double steepest_overhang() const;

private:
    Params             m_params;
    Tile               m_tile;
    std::vector<Patch> m_patches;
    std::vector<int>   m_triangle_patch;
};

// Relief of the painted facets as a triangle mesh, for the live preview. Splitting the facets into small triangles is
// the slow part and only depends on what is painted, so it is done once. Each change of the settings only moves the vertices.
class PreviewMesh
{
public:
    // Triangles are split until their edges are no longer than detail (mm), or coarser to stay near max_triangles.
    // The patches of any Mapper made from the same facets match.
    PreviewMesh(const indexed_triangle_set &facets, const Mapper &mapper, double detail, size_t max_triangles);

    // Positions and normals of all vertices. lift moves the relief off the plain surface to keep both from flickering.
    void displace(const Mapper &mapper, float lift, std::vector<Vec3f> &positions, std::vector<Vec3f> &normals) const;
    const std::vector<stl_triangle_vertex_indices> &indices() const { return m_indices; }

private:
    std::vector<Vec3f>                       m_base;
    std::vector<Vec3f>                       m_normals;
    std::vector<int>                         m_patch;
    // Extra vertices that close the step along the borders: copies of a border vertex, on the relief (1) or on the plain surface (0).
    std::vector<std::pair<int, int>>         m_skirt;
    size_t                                   m_relief_triangles{0};
    std::vector<stl_triangle_vertex_indices> m_indices;
};

// Marks the upright faces on the outside of a closed mesh, which leaves out the inside of a mug or vase.
std::vector<bool> outer_walls(const indexed_triangle_set &its);

} // namespace Slic3r::SurfaceTexture

namespace Slic3r {
class Layer;
class PrintObject;
// Applies the painted textures to the slices of the object. Called at the end of the slicing step.
void apply_surface_textures(PrintObject &print_object, const std::function<void()> &throw_if_canceled);
// Keeps the supports away from overhangs that are only there because of the relief. One entry per object layer.
void append_texture_overhangs(const PrintObject &print_object, std::vector<Polygons> &blockers);
// Sets the print speed of the textures on the walls, or else on the top infill, of a layer.
void apply_texture_speeds(Layer &layer, bool walls);
} // namespace Slic3r

#endif // libslic3r_SurfaceTexture_hpp_
