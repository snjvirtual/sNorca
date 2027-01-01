#include <catch2/catch_all.hpp>

#include <boost/filesystem.hpp>

#include "libslic3r/Feature/SurfaceTexture/SurfaceTexture.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::SurfaceTexture;

namespace {

constexpr double Radius = 20., Height = 12.;

// Paints the facets picked by the function with slot 1, and slices.
void process(Print &print, Model &model, TriangleMesh mesh, const Params &params, const std::function<bool(const Vec3f &normal)> &painted,
             const std::vector<ConfigBase::SetDeserializeItem> &options = {})
{
    DynamicPrintConfig config = Test::default_print_config();
    config.set_deserialize_strict({{"layer_height", "0.2"}, {"initial_layer_print_height", "0.2"}, {"elefant_foot_compensation", "0"}});
    for (const ConfigBase::SetDeserializeItem &option : options)
        config.set_deserialize_strict({option});
    Test::init_print({std::move(mesh)}, print, model, config);
    ModelObject     &object = *model.objects.front();
    ModelVolume     &volume = *object.volumes.front();
    TriangleSelector selector(volume.mesh());
    const auto      &its = volume.mesh().its;
    for (size_t i = 0; i < its.indices.size(); ++i)
        if (painted(its_face_normal(its, int(i))))
            selector.set_facet(int(i), EnforcerBlockerType(1));
    volume.texture_facets.set(selector);
    object.config.set_key_value("surface_textures", new ConfigOptionString(serialize({{1, params}})));
    print.apply(model, config);
    print.process();
}

TriangleMesh cylinder() { return TriangleMesh(its_make_cylinder(Radius, Height, 2. * PI / 180.)); }

Params flutes(double displacement)
{
    Params params       = find_pattern("flutes")->defaults;
    params.size         = 5.;
    params.displacement = displacement;
    return params;
}

double layer_area(const Layer &layer) { return area(layer.lslices) * SCALING_FACTOR * SCALING_FACTOR; }

// Distance from the axis to the outline in a direction.
double radius_at(const Polygon &outline, const Point &center, double angle)
{
    const Line ray(center, center + Point::new_scale(2. * Radius * std::cos(angle), 2. * Radius * std::sin(angle)));
    Points     hits;
    outline.intersections(ray, &hits);
    double out = 0.;
    for (const Point &hit : hits)
        out = std::max(out, unscale<double>((hit - center).cast<double>().norm()));
    return out;
}

} // namespace

TEST_CASE("Every pattern closes around a cylinder", "[SurfaceTexture]")
{
    const indexed_triangle_set its = its_make_cylinder(Radius, Height, 2. * PI / 180.);
    indexed_triangle_set       wall;
    wall.vertices = its.vertices;
    for (size_t i = 0; i < its.indices.size(); ++i)
        if (std::abs(its_face_normal(its, int(i)).z()) < 0.1f)
            wall.indices.emplace_back(its.indices[i]);
    for (const Pattern &pattern : patterns())
        for (double rotation : {0., 30., -71.}) {
            INFO(pattern.id << " " << rotation);
            Params params   = pattern.defaults;
            params.rotation = rotation;
            const Mapper mapper(wall, params);
            REQUIRE(mapper.patches().size() == 1);
            REQUIRE(mapper.patches().front().seamless);
            const Vec2d difference = mapper.texture_coordinates(0, {Radius, -1e-6, 5.}) - mapper.texture_coordinates(0, {Radius, 1e-6, 5.});
            CHECK(std::abs(difference.x()) + std::abs(difference.y()) > 0.5);
            CHECK(std::abs(difference.x() - std::round(difference.x())) < 1e-4);
            CHECK(std::abs(difference.y() - std::round(difference.y())) < 1e-4);
        }
}

TEST_CASE("Settings survive being written as text", "[SurfaceTexture]")
{
    Slots slots;
    slots[1]           = find_pattern("knurl")->defaults;
    slots[1].rotation  = -12.5;
    slots[1].speed     = 35.;
    auto image         = std::make_shared<Image>();
    image->name        = "a; \"b\"|c,d=e.png";
    image->width       = 7;
    image->height      = 5;
    image->pixels      = std::vector<uint8_t>(35, 200);
    slots[4].pattern   = "image";
    slots[4].direction = Direction::Engrave;
    slots[4].image     = image;
    CHECK(deserialize(serialize(slots)) == slots);
    CHECK(deserialize("slot=99|slot=x,|nonsense").empty());
}

TEST_CASE("Relief on a round wall", "[SurfaceTexture]")
{
    Print print;
    Model model;
    process(print, model, cylinder(), flutes(0.6), [](const Vec3f &normal) { return std::abs(normal.z()) < 0.1f; });

    const PrintObject &object = *print.objects().front();
    REQUIRE(object.layer_count() == 60);
    // The layer on the bed keeps its shape.
    CHECK(layer_area(*object.get_layer(0)) == Catch::Approx(PI * Radius * Radius).epsilon(0.005));

    for (int i : {20, 40, 59}) {
        INFO("layer " << i);
        const Layer &layer = *object.get_layer(i);
        REQUIRE(layer.lslices.size() == 1);
        REQUIRE(layer.lslices.front().holes.empty());
        const Polygon &outline = layer.lslices.front().contour;
        const Point    center(0, 0); // objects are sliced around their center
        const int      count   = int(std::lround(2. * PI * Radius / 5.));
        const double   turn    = 2. * PI / count;
        double         lowest = 1e9, highest = 0., worst = 0.;
        for (double angle = 0.01; angle < 2. * PI; angle += 0.007) {
            const double radius = radius_at(outline, center, angle);
            lowest              = std::min(lowest, radius);
            highest             = std::max(highest, radius);
            // Every repeat is like the next one, all the way around.
            worst = std::max(worst, std::abs(radius - radius_at(outline, center, angle + turn)));
        }
        CHECK(lowest == Catch::Approx(Radius).margin(0.05));
        CHECK(highest == Catch::Approx(Radius + 0.6).margin(0.05));
        CHECK(worst < 0.06);
    }
}

TEST_CASE("Relief is only where the paint is", "[SurfaceTexture]")
{
    Print print;
    Model model;
    process(print, model, cylinder(), flutes(0.6), [](const Vec3f &normal) { return std::abs(normal.z()) < 0.1f && normal.x() > 0.05f; });
    const Polygon &outline = print.objects().front()->get_layer(30)->lslices.front().contour;
    double         painted = 0., plain = 0.;
    // The center of the plain half, which has kept its size.
    const BoundingBox box = get_extents(outline);
    const Point       center(box.min.x() + scaled<coord_t>(Radius), (box.min.y() + box.max.y()) / 2);
    for (double angle = 0.; angle < PI / 2. - 0.1; angle += 0.01) {
        painted = std::max(painted, radius_at(outline, center, angle) - Radius);
        plain   = std::max(plain, std::abs(radius_at(outline, center, PI - angle) - Radius));
    }
    CHECK(painted > 0.5);
    CHECK(plain < 0.06);
}

TEST_CASE("Relief on a flat top is cut into the surface", "[SurfaceTexture]")
{
    Print  print;
    Model  model;
    Params params       = find_pattern("pyramids") ? find_pattern("pyramids")->defaults : patterns().front().defaults;
    params.size         = 5.;
    params.displacement = 0.8;
    process(print, model, make_cube(20., 20., 10.), params, [](const Vec3f &normal) { return normal.z() > 0.9f; });
    const PrintObject &object = *print.objects().front();
    REQUIRE(object.layer_count() == 50);
    // 0.8 mm are the top four layers, which get smaller towards the top.
    CHECK(layer_area(*object.get_layer(44)) == Catch::Approx(400.).epsilon(0.001));
    double below = 400.1;
    for (int i = 46; i < 50; ++i) {
        const double here = layer_area(*object.get_layer(i));
        INFO("layer " << i << " area " << here);
        CHECK(here < below);
        below = here;
    }
    CHECK(below < 200.);
}

TEST_CASE("A texture can have its own print speed", "[SurfaceTexture]")
{
    for (double speed : {0., 23.}) {
        Print  print;
        Model  model;
        Params params = flutes(0.4);
        params.speed  = speed;
        process(print, model, cylinder(), params, [](const Vec3f &normal) { return std::abs(normal.z()) < 0.1f; });
        size_t with_speed = 0, outer = 0;
        for (const ExtrusionEntity *entity : print.objects().front()->get_layer(30)->get_region(0)->perimeters.flatten().entities)
            if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(entity))
                for (const ExtrusionPath &path : loop->paths) {
                    outer += path.role() == erExternalPerimeter;
                    with_speed += path.texture_speed == float(speed) && speed > 0.;
                    CHECK((path.role() == erExternalPerimeter || path.role() == erOverhangPerimeter || path.texture_speed == 0.f));
                }
        REQUIRE(outer > 0);
        CHECK((speed > 0.) == (with_speed > 0));
        const std::string gcode = Test::gcode(print);
        CHECK((gcode.find("F1380") != std::string::npos) == (speed > 0.));
    }
}

TEST_CASE("Supports leave the relief alone", "[SurfaceTexture]")
{
    for (const char *type : {"normal(auto)", "tree(auto)"})
        for (Direction direction : {Direction::Raise, Direction::Engrave}) {
            INFO(type << " " << int(direction));
            Print  print;
            Model  model;
            Params params       = find_pattern("bricks")->defaults;
            params.displacement = 1.2;
            params.sharpness    = 100.;
            params.direction    = direction;
            process(print, model, cylinder(), params, [](const Vec3f &normal) { return std::abs(normal.z()) < 0.1f; },
                    {{"enable_support", "1"}, {"support_type", type}});
            const PrintObject &object = *print.objects().front();
            size_t ledges = 0, supports = 0;
            for (size_t i = 1; i < object.layer_count(); ++i)
                ledges += !object.get_layer(int(i))->texture_overhangs.empty();
            for (const SupportLayer *layer : object.support_layers())
                supports += layer->support_fills.entities.size();
            CHECK(ledges > 0);
            CHECK(supports == 0);
        }
}

TEST_CASE("Textures are saved in the project file", "[SurfaceTexture]")
{
    Print  print;
    Model  model;
    Params params = flutes(0.4);
    auto   image  = std::make_shared<Image>();
    image->name   = "ramp <1> & \"2\".png";
    image->width = image->height = 16;
    for (int i = 0; i < 256; ++i)
        image->pixels.emplace_back(uint8_t(i));
    params.pattern = "image";
    params.image   = image;
    process(print, model, cylinder(), params, [](const Vec3f &normal) { return normal.z() > 0.9f; });

    const std::string  path   = (boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("texture-%%%%%%.3mf")).string();
    DynamicPrintConfig config = Test::default_print_config();
    StoreParams        store;
    store.path   = path.c_str();
    store.model  = &model;
    store.config = &config;
    REQUIRE(store_bbs_3mf(store));

    Model                     loaded;
    DynamicPrintConfig        loaded_config;
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::Enable);
    PlateDataPtrs             plates;
    std::vector<Preset *>     presets;
    bool                      is_bbl = false;
    Semver                    version;
    REQUIRE(load_bbs_3mf(path.c_str(), &loaded_config, &substitutions, &loaded, &plates, &presets, &is_bbl, &version, nullptr,
                         LoadStrategy::LoadModel | LoadStrategy::LoadConfig));
    release_PlateData_list(plates);
    boost::filesystem::remove(path);
    REQUIRE(loaded.objects.size() == 1);
    const ModelObject &before = *model.objects.front(), &after = *loaded.objects.front();
    CHECK(after.volumes.front()->texture_facets.get_data() == before.volumes.front()->texture_facets.get_data());
    REQUIRE(after.config.has("surface_textures"));
    CHECK(deserialize(after.config.get().opt_string("surface_textures")) == Slots{{1, params}});
}

TEST_CASE("Outer walls leave out the inside of a mug", "[SurfaceTexture]")
{
    // A box with a slot around it on the outside, and a cavity that is open at the top.
    const Polygons outside{Polygon::new_scale({{0, 0}, {30, 0}, {30, 12}, {24, 12}, {24, 18}, {30, 18}, {30, 30}, {0, 30}})};
    indexed_triangle_set its;
    auto wall = [&its](const Polygon &polygon, double z0, double z1) {
        for (size_t i = 0; i < polygon.size(); ++i) {
            const Vec2f a = unscaled<float>(polygon[i]), b = unscaled<float>(polygon[(i + 1) % polygon.size()]);
            const int   n = int(its.vertices.size());
            its.vertices.insert(its.vertices.end(), {{a.x(), a.y(), float(z0)}, {b.x(), b.y(), float(z0)}, {b.x(), b.y(), float(z1)}, {a.x(), a.y(), float(z1)}});
            its.indices.insert(its.indices.end(), {{n, n + 1, n + 2}, {n, n + 2, n + 3}});
        }
    };
    wall(outside.front(), 0., 20.);
    const size_t outer = its.indices.size();
    Polygon inside = Polygon::new_scale({{4, 4}, {20, 4}, {20, 26}, {4, 26}});
    inside.reverse();
    wall(inside, 3., 20.);
    its_merge_vertices(its);
    const std::vector<bool> walls = outer_walls(its);
    for (size_t i = 0; i < walls.size(); ++i) {
        INFO("face " << i);
        CHECK(walls[i] == (i < outer));
    }
}
