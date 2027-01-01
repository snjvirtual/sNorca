#include "GLGizmoSurfaceTexture.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"

#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/format.hpp"
#include "slic3r/Utils/UndoRedo.hpp"

#include <GL/glew.h>
#include <algorithm>

#include <boost/filesystem/path.hpp>
#include <wx/filedlg.h>
#include <wx/image.h>
#include <wx/log.h>

#include <imgui/imgui_internal.h>

namespace Slic3r::GUI {

using SurfaceTexture::Direction;
using SurfaceTexture::Image;
using SurfaceTexture::ImageTiling;
using SurfaceTexture::Mapper;
using SurfaceTexture::Mapping;
using SurfaceTexture::Params;

namespace {

constexpr int ThumbnailSize = 96; // pixels

const ColorRGBA &slot_color(int slot)
{
    static const std::array<ColorRGBA, SurfaceTexture::MaxSlots> colors = {
        ColorRGBA(0.18f, 0.66f, 0.62f, 1.f), ColorRGBA(0.93f, 0.56f, 0.25f, 1.f), ColorRGBA(0.38f, 0.53f, 0.88f, 1.f), ColorRGBA(0.86f, 0.38f, 0.51f, 1.f),
        ColorRGBA(0.58f, 0.43f, 0.80f, 1.f), ColorRGBA(0.82f, 0.68f, 0.22f, 1.f), ColorRGBA(0.42f, 0.69f, 0.32f, 1.f), ColorRGBA(0.52f, 0.58f, 0.64f, 1.f)};
    return colors[size_t(std::clamp(slot, 1, SurfaceTexture::MaxSlots) - 1)];
}

ImU32 to_imgui(const ColorRGBA &color, float alpha = 1.f)
{
    return ImGui::ColorConvertFloat4ToU32({color.r(), color.g(), color.b(), alpha});
}

// Settings a pattern starts with.
Params default_params(const std::string &pattern)
{
    if (const SurfaceTexture::Pattern *known = SurfaceTexture::find_pattern(pattern))
        return known->defaults;
    Params out;
    out.pattern = "image";
    out.size    = 25.;
    return out;
}

std::shared_ptr<const Image> load_height_map(const wxString &path)
{
    wxLogNull silent;
    wxImage   source(path);
    if (!source.IsOk() || source.GetWidth() < 2 || source.GetHeight() < 2)
        return nullptr;
    const int longest = std::max(source.GetWidth(), source.GetHeight());
    if (longest > SurfaceTexture::MaxImageSize) {
        const double scale = double(SurfaceTexture::MaxImageSize) / longest;
        source.Rescale(std::max(2, int(std::lround(scale * source.GetWidth()))), std::max(2, int(std::lround(scale * source.GetHeight()))), wxIMAGE_QUALITY_HIGH);
    }
    if (source.HasMask() && !source.HasAlpha())
        source.InitAlpha();
    auto out    = std::make_shared<Image>();
    out->name   = into_u8(wxFileNameFromPath(path));
    out->width  = source.GetWidth();
    out->height = source.GetHeight();
    out->pixels.resize(size_t(out->width) * out->height);
    const unsigned char *rgb = source.GetData(), *alpha = source.HasAlpha() ? source.GetAlpha() : nullptr;
    for (size_t i = 0; i < out->pixels.size(); ++i) {
        const double luminance = 0.299 * rgb[3 * i] + 0.587 * rgb[3 * i + 1] + 0.114 * rgb[3 * i + 2];
        // See-through parts count as white, like paper.
        const double opacity = alpha ? alpha[i] / 255. : 1.;
        out->pixels[i]       = uint8_t(std::clamp(std::lround(luminance * opacity + 255. * (1. - opacity)), 0l, 255l));
    }
    return out;
}

} // namespace

GLGizmoSurfaceTexture::GLGizmoSurfaceTexture(GLCanvas3D &parent, const std::string &icon_filename, unsigned int sprite_id)
    : GLGizmoPainterBase(parent, icon_filename, sprite_id), m_current_tool(ImGui::FillButtonIcon)
{
    m_tool_type        = ToolType::SMART_FILL;
    m_cursor_type      = TriangleSelector::CursorType::POINTER;
    m_cursor_radius    = 4.f;
    m_slots[1]         = default_params("knurl");
}

bool GLGizmoSurfaceTexture::on_init()
{
    m_shortcut_key = 0;
    return true;
}

std::string GLGizmoSurfaceTexture::on_get_name() const
{
    return _u8L("Surface textures");
}

void GLGizmoSurfaceTexture::on_shutdown()
{
    m_reliefs.clear();
    m_notes.clear();
    m_stroke = false;
    m_parent.use_slope(false);
    m_parent.toggle_model_objects_visibility(true);
}

wxString GLGizmoSurfaceTexture::handle_snapshot_action_name(bool shift_down, Button button_down) const
{
    return shift_down || button_down == Button::Right ? _L("Erase surface texture") : _L("Paint surface texture");
}

bool GLGizmoSurfaceTexture::gizmo_event(SLAGizmoEventType action, const Vec2d &mouse_position, bool shift_down, bool alt_down, bool control_down)
{
    const bool used = GLGizmoPainterBase::gizmo_event(action, mouse_position, shift_down, alt_down, control_down);
    if (action == SLAGizmoEventType::LeftDown || action == SLAGizmoEventType::RightDown) {
        m_stroke  = used;
        m_erasing = used && (shift_down || action == SLAGizmoEventType::RightDown);
    } else if (action == SLAGizmoEventType::LeftUp || action == SLAGizmoEventType::RightUp)
        m_stroke = m_erasing = false;
    return used;
}

// -------------------------------------------------------------------------------------------------------------------
// Settings
// -------------------------------------------------------------------------------------------------------------------

bool GLGizmoSurfaceTexture::is_painted() const
{
    const ModelObject *object = m_c->selection_info()->model_object();
    return object != nullptr && std::any_of(object->volumes.begin(), object->volumes.end(), [](const ModelVolume *v) { return v->is_texture_painted(); });
}

bool GLGizmoSurfaceTexture::write_slots()
{
    ModelObject            *object = m_c->selection_info()->model_object();
    const std::string       text   = SurfaceTexture::serialize(m_slots);
    const ConfigOption     *option = object->config.option("surface_textures");
    if (option != nullptr && static_cast<const ConfigOptionString *>(option)->value == text)
        return false;
    object->config.set_key_value("surface_textures", new ConfigOptionString(text));
    return true;
}

void GLGizmoSurfaceTexture::commit_slots(const std::string &snapshot_name)
{
    // Without paint the settings have no effect, and are kept here for when the user starts painting.
    if (!is_painted())
        return;
    Plater::TakeSnapshot snapshot(wxGetApp().plater(), snapshot_name, UndoRedo::SnapshotType::GizmoAction);
    if (write_slots())
        m_parent.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
}

void GLGizmoSurfaceTexture::set_pattern(const std::string &id, std::shared_ptr<const Image> image)
{
    Params      &current = params();
    const Params before = default_params(current.pattern), after = default_params(id);
    // Settings the user has changed are kept.
    for (double Params::*value : {&Params::size, &Params::stretch, &Params::rotation, &Params::displacement, &Params::bump, &Params::sharpness})
        if (current.*value == before.*value)
            current.*value = after.*value;
    current.pattern = id;
    current.image   = std::move(image);
    m_settings_changed = true;
    commit_slots(_u8L("Change texture pattern"));
}

void GLGizmoSurfaceTexture::add_slot()
{
    for (int slot = 1; slot <= SurfaceTexture::MaxSlots; ++slot)
        if (m_slots.count(slot) == 0) {
            // Start with a pattern that is not in use yet.
            std::string pattern = "knurl";
            for (const SurfaceTexture::Pattern &candidate : SurfaceTexture::patterns())
                if (std::none_of(m_slots.begin(), m_slots.end(), [&](const auto &s) { return s.second.pattern == candidate.id; })) {
                    pattern = candidate.id;
                    break;
                }
            m_slots[slot] = default_params(pattern);
            m_slot        = slot;
            m_settings_changed = true;
            return;
        }
}

void GLGizmoSurfaceTexture::remove_slot()
{
    FinishPaintingInteraction();
    // Later textures move up by one, in the paint as well as in the settings.
    for (auto &selector : m_triangle_selectors) {
        const auto data = selector->serialize();
        selector->deserialize(data, true, EnforcerBlockerType::ExtruderMax, EnforcerBlockerType(m_slot), EnforcerBlockerType::NONE);
        selector->request_update_render_data(true);
    }
    SurfaceTexture::Slots slots;
    for (auto &[slot, value] : m_slots)
        if (slot != m_slot)
            slots[slot > m_slot ? slot - 1 : slot] = std::move(value);
    m_slots = std::move(slots);
    if (m_slots.empty())
        m_slots[1] = default_params("knurl");
    m_slot = std::clamp(m_slot, 1, m_slots.rbegin()->first);

    Plater::TakeSnapshot snapshot(wxGetApp().plater(), _u8L("Remove surface texture"), UndoRedo::SnapshotType::GizmoAction);
    update_model_object();
    m_settings_changed = true;
}

void GLGizmoSurfaceTexture::import_image()
{
    wxFileDialog dialog(wxGetApp().plater(), _L("Choose an image: bright is high, dark is low"), wxEmptyString, wxEmptyString,
                        _L("Images") + " (*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.tif;*.tiff)|*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.tif;*.tiff;*.PNG;*.JPG;*.JPEG;*.BMP;*.GIF;*.TIF;*.TIFF",
                        wxFD_OPEN | wxFD_FILE_MUST_EXIST);
    if (dialog.ShowModal() != wxID_OK)
        return;
    std::shared_ptr<const Image> image = load_height_map(dialog.GetPath());
    if (!image) {
        show_error(wxGetApp().plater(), _L("The image could not be read."));
        return;
    }
    // The gizmo may have been closed while the dialog was open.
    if (get_state() != On || m_c->selection_info()->model_object() == nullptr)
        return;
    m_images.emplace_back(image);
    set_pattern("image", image);
    m_parent.set_as_dirty();
}

void GLGizmoSurfaceTexture::fill(bool walls_only)
{
    FinishPaintingInteraction();
    const ModelObject *object = m_c->selection_info()->model_object();
    int                index  = -1;
    for (const ModelVolume *volume : object->volumes) {
        if (!volume->is_model_part())
            continue;
        ++index;
        indexed_triangle_set its = volume->mesh().its;
        its_transform(its, volume_matrix(*volume), true);
        const std::vector<bool> walls = walls_only ? SurfaceTexture::outer_walls(its) : std::vector<bool>();
        for (size_t i = 0; i < its.indices.size(); ++i) {
            if (walls_only ? bool(walls[i]) : its_face_normal(its, int(i)).z() > -0.7f)
                m_triangle_selectors[index]->set_facet(int(i), EnforcerBlockerType(m_slot));
        }
        m_triangle_selectors[index]->request_update_render_data(true);
    }
    Plater::TakeSnapshot snapshot(wxGetApp().plater(), _u8L("Paint surface texture"), UndoRedo::SnapshotType::GizmoAction);
    update_model_object();
    m_parent.set_as_dirty();
}

void GLGizmoSurfaceTexture::erase_all()
{
    FinishPaintingInteraction();
    Plater::TakeSnapshot snapshot(wxGetApp().plater(), _u8L("Erase all surface textures"), UndoRedo::SnapshotType::GizmoAction);
    for (auto &selector : m_triangle_selectors) {
        selector->reset();
        selector->request_update_render_data(true);
    }
    update_model_object();
    m_parent.set_as_dirty();
}

void GLGizmoSurfaceTexture::update_model_object()
{
    bool         updated = false;
    ModelObject *object  = m_c->selection_info()->model_object();
    int          index   = -1;
    for (ModelVolume *volume : object->volumes)
        if (volume->is_model_part())
            updated |= volume->texture_facets.set(*m_triangle_selectors[++index]);

    if (is_painted())
        updated |= write_slots();
    m_facets_changed = true;
    if (updated) {
        const ModelObjectPtrs &objects = wxGetApp().model().objects;
        wxGetApp().obj_list()->update_info_items(std::find(objects.begin(), objects.end(), object) - objects.begin());
        m_parent.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    }
}

void GLGizmoSurfaceTexture::update_from_model_object(bool first_update)
{
    wxBusyCursor wait;

    const ModelObject *object = m_c->selection_info()->model_object();
    // Model data replaces these selectors, so drop the active stroke instead of writing it back.
    ResetPaintingStroke();
    DetachTriangleSelectorGlResources();
    m_triangle_selectors.clear();
    m_reliefs.clear();
    m_stroke = false;

    for (const ModelVolume *volume : object->volumes) {
        if (!volume->is_model_part())
            continue;
        std::vector<ColorRGBA> colors{GLVolume::NEUTRAL_COLOR};
        for (int slot = 1; slot <= SurfaceTexture::MaxSlots; ++slot)
            colors.emplace_back(slot_color(slot));
        m_triangle_selectors.emplace_back(std::make_unique<TriangleSelectorPatch>(volume->mesh(), colors));
        m_triangle_selectors.back()->deserialize(volume->texture_facets.get_data(), false);
        m_triangle_selectors.back()->request_update_render_data();
        m_triangle_selectors.back()->SetPointerPreviewEnabled(m_current_tool == ImGui::TriangleButtonIcon);
    }

    // An object without textures starts with the ones used last.
    if (const ConfigOption *option = object->config.option("surface_textures")) {
        SurfaceTexture::Slots slots = SurfaceTexture::deserialize(static_cast<const ConfigOptionString *>(option)->value);
        if (!slots.empty())
            m_slots = std::move(slots);
    }
    if (m_slots.count(m_slot) == 0)
        m_slot = m_slots.begin()->first;
    for (const auto &[slot, value] : m_slots)
        if (value.image && std::none_of(m_images.begin(), m_images.end(), [&image = value.image](const auto &other) { return *other == *image; }))
            m_images.emplace_back(value.image);
    m_facets_changed = m_settings_changed = true;
}

// -------------------------------------------------------------------------------------------------------------------
// Preview
// -------------------------------------------------------------------------------------------------------------------

Transform3d GLGizmoSurfaceTexture::volume_matrix(const ModelVolume &volume) const
{
    const ModelInstance &instance = *volume.get_object()->instances[m_parent.get_selection().get_instance_idx()];
    if (m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
        Transform3d out = instance.get_assemble_transformation().get_matrix() * volume.get_matrix();
        out.translate(volume.get_transformation().get_offset() * (GLVolume::explosion_ratio - 1.0) +
                      instance.get_offset_to_assembly() * (GLVolume::explosion_ratio - 1.0));
        return out;
    }
    return instance.get_transformation().get_matrix() * volume.get_matrix();
}

void GLGizmoSurfaceTexture::update_reliefs()
{
    const ModelObject *object = m_c->selection_info()->model_object();
    std::vector<Transform3d> trafos;
    for (const ModelVolume *volume : object->volumes)
        if (volume->is_model_part())
            trafos.emplace_back(volume_matrix(*volume));
    for (const auto &relief : m_reliefs)
        if (!relief->trafo.isApprox(trafos[relief->volume]))
            m_facets_changed = true;
    if (!m_facets_changed && !m_settings_changed)
        return;

    if (m_facets_changed) {
        std::vector<std::unique_ptr<Relief>> before = std::move(m_reliefs);
        m_reliefs.clear();
        for (size_t volume = 0; volume < m_triangle_selectors.size(); ++volume)
            for (const auto &[slot, value] : m_slots) {
                indexed_triangle_set facets = m_triangle_selectors[volume]->get_facets_strict(EnforcerBlockerType(slot));
                if (facets.indices.empty())
                    continue;
                its_transform(facets, trafos[volume], true);
                // Splitting the facets for the preview takes the most time, so textures that did not change are kept.
                const auto same = std::find_if(before.begin(), before.end(), [&](const auto &relief) {
                    return relief && relief->volume == int(volume) && relief->slot == slot && relief->facets.indices == facets.indices &&
                           relief->facets.vertices == facets.vertices;
                });
                if (same != before.end())
                    m_reliefs.emplace_back(std::move(*same));
                else {
                    m_reliefs.emplace_back(std::make_unique<Relief>());
                    Relief &relief = *m_reliefs.back();
                    relief.volume  = int(volume);
                    relief.slot    = slot;
                    relief.trafo   = trafos[volume];
                    relief.facets  = std::move(facets);
                }
            }
    }

    for (auto &relief : m_reliefs) {
        const Params &wanted = m_slots[relief->slot];
        if (relief->mapper && relief->mapper->params() == wanted && (relief->mesh || !m_show_relief))
            continue;
        relief->mapper = std::make_unique<Mapper>(relief->facets, wanted);
        if (!m_show_relief) {
            relief->mesh.reset();
            continue;
        }
        if (!relief->mesh)
            relief->mesh = std::make_unique<SurfaceTexture::PreviewMesh>(relief->facets, *relief->mapper, 0.15,
                                                                         1200000 / std::max<size_t>(1, m_reliefs.size()));
        std::vector<Vec3f> positions, normals;
        relief->mesh->displace(*relief->mapper, 0.01f, positions, normals);

        GLModel::Geometry geometry;
        geometry.format = {GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3N3};
        geometry.reserve_vertices(positions.size());
        geometry.reserve_indices(3 * relief->mesh->indices().size());
        for (size_t i = 0; i < positions.size(); ++i)
            geometry.add_vertex(positions[i], normals[i]);
        for (const stl_triangle_vertex_indices &t : relief->mesh->indices())
            geometry.add_triangle(t[0], t[1], t[2]);
        relief->model.reset();
        relief->model.init_from(std::move(geometry));
        // Brighter than the slot, because slopes are shaded.
        const ColorRGBA color = slot_color(relief->slot);
        relief->model.set_color({std::min(1.f, 1.35f * color.r()), std::min(1.f, 1.35f * color.g()), std::min(1.f, 1.35f * color.b()), 1.f});
    }
    m_facets_changed = m_settings_changed = false;
    update_notes();
    // The panel shows the notes, and is drawn after the scene.
    m_parent.request_extra_frame();
}

// The paint is hidden where the relief is shown, or it would cover everything cut into the surface.
void GLGizmoSurfaceTexture::update_paint_colors()
{
    for (size_t volume = 0; volume < m_triangle_selectors.size(); ++volume) {
        std::vector<ColorRGBA> colors{GLVolume::NEUTRAL_COLOR};
        for (int slot = 1; slot <= SurfaceTexture::MaxSlots; ++slot) {
            ColorRGBA color = slot_color(slot);
            if (m_show_relief && !m_stroke &&
                std::any_of(m_reliefs.begin(), m_reliefs.end(), [&](const auto &r) { return r->volume == int(volume) && r->slot == slot && r->mesh; }))
                color.a(0.f);
            colors.emplace_back(color);
        }
        static_cast<TriangleSelectorPatch *>(m_triangle_selectors[volume].get())->set_ebt_colors(colors);
    }
}

void GLGizmoSurfaceTexture::render_reliefs()
{
    GLShaderProgram *shader = wxGetApp().get_shader("gouraud");
    if (shader == nullptr || m_reliefs.empty())
        return;
    shader->start_using();
    const Camera                  &camera   = wxGetApp().plater()->get_camera();
    const Transform3d             &view     = camera.get_view_matrix();
    const ClippingPlaneDataWrapper clipping = get_clipping_plane_data();
    const Matrix3d                 normals  = view.matrix().block(0, 0, 3, 3);
    shader->set_uniform("view_model_matrix", view);
    shader->set_uniform("projection_matrix", camera.get_projection_matrix());
    shader->set_uniform("view_normal_matrix", normals);
    shader->set_uniform("volume_world_matrix", Transform3d(Transform3d::Identity()));
    shader->set_uniform("clipping_plane", clipping.clp_dataf);
    shader->set_uniform("z_range", clipping.z_range);
    shader->set_uniform("slope.actived", false);
    shader->set_uniform("use_color_clip_plane", false);
    shader->set_uniform("print_volume.type", -1);
    glsafe(::glDisable(GL_CULL_FACE));
    for (auto &relief : m_reliefs)
        if (relief->mesh)
            relief->model.render();
    shader->stop_using();
}

void GLGizmoSurfaceTexture::render_painter_gizmo()
{
    const Selection &selection = m_parent.get_selection();

    if (!m_stroke)
        update_reliefs();
    update_paint_colors();

    glsafe(::glEnable(GL_BLEND));
    glsafe(::glEnable(GL_DEPTH_TEST));

    render_triangles(selection);
    // While erasing, the relief would cover the erased part.
    if (m_show_relief && !m_erasing)
        render_reliefs();
    m_c->object_clipper()->render_cut();
    m_c->instances_hider()->render_cut();
    render_cursor();

    glsafe(::glDisable(GL_BLEND));
}

void GLGizmoSurfaceTexture::update_notes()
{
    m_notes.clear();
    bool   down = false, flat = false, top = false;
    double steepest = 0.;
    std::vector<std::string> wraps;
    for (const auto &relief : m_reliefs) {
        if (relief->slot != m_slot || !relief->mapper)
            continue;
        const auto &patches = relief->mapper->triangle_patches();
        down |= std::find(patches.begin(), patches.end(), -1) != patches.end();
        steepest = std::max(steepest, relief->mapper->steepest_overhang());
        for (const Mapper::Patch &patch : relief->mapper->patches())
            if (patch.kind == Mapper::Kind::Top)
                top = true;
            else if (patch.kind == Mapper::Kind::Wall) {
                if (!patch.wrap || !patch.seamless) {
                    flat = true;
                    continue;
                }
                const int   repeats = std::max(std::abs(patch.repeats_u), std::abs(patch.repeats_v));
                std::string text    = GUI::format(_u8L("Closes without a seam: %1% repeats around %2% mm, each %3% mm wide."), repeats,
                                          float_to_string_decimal_point(patch.circumference, 1), float_to_string_decimal_point(patch.size, 2));
                if (wraps.size() < 2 && std::find(wraps.begin(), wraps.end(), text) == wraps.end())
                    wraps.emplace_back(std::move(text));
            }
    }
    for (std::string &text : wraps)
        m_notes.push_back({false, std::move(text)});
    if (top)
        m_notes.push_back({false, _u8L("On top surfaces the relief is cut into the surface, in steps of the layer height.")});
    if (wraps.empty() && flat)
        m_notes.push_back({false, _u8L("This area does not go all the way around, so the pattern ends at its border.")});
    if (steepest > 60.)
        m_notes.push_back({true, GUI::format(_u8L("Steep relief (%1%° overhang). A larger scale, or less displacement or sharpness, prints cleaner."),
                                        int(std::lround(steepest)))});
    if (down)
        m_notes.push_back({true, _u8L("Painted surfaces that face down stay smooth.")});
}

// -------------------------------------------------------------------------------------------------------------------
// Panel
// -------------------------------------------------------------------------------------------------------------------

// Picture of the relief lit from the top left, in neutral grey so that it can be tinted.
const GLTexture *GLGizmoSurfaceTexture::thumbnail(const std::string &key, const Params &params, double repeats)
{
    std::unique_ptr<Thumbnail> &entry = m_thumbnails[key];
    if (entry && entry->params == params)
        return &entry->texture;
    entry         = std::make_unique<Thumbnail>();
    entry->params = params;

    const SurfaceTexture::Tile tile(params);
    const double               range = std::max(1e-6, tile.max_value() - tile.min_value());
    const double               step  = repeats / ThumbnailSize; // repeats per pixel, along the width
    const double               aspect = tile.width() / tile.height();
    const double               angle = params.rotation * PI / 180., ca = std::cos(angle), sa = std::sin(angle);
    auto                       height = [&](int x, int y) {
        const double px = (x - 0.5 * ThumbnailSize) * step, py = (0.5 * ThumbnailSize - y) * step;
        return (tile.sample(0.5 + ca * px + sa * py, 0.5 + (ca * py - sa * px) * aspect) - tile.min_value()) / range;
    };
    std::vector<unsigned char> pixels(size_t(ThumbnailSize) * ThumbnailSize * 4, 255);
    for (int y = 0; y < ThumbnailSize; ++y)
        for (int x = 0; x < ThumbnailSize; ++x) {
            const double h     = height(x, y);
            const Vec3d  n     = Vec3d(height(x - 1, y) - height(x + 1, y), height(x, y - 1) - height(x, y + 1), 0.28).normalized();
            const double light = std::max(0., n.dot(Vec3d(-0.5, -0.5, 0.7071).normalized()));
            const auto   value = (unsigned char) std::clamp(255. * (0.22 + 0.16 * h + 0.68 * light), 0., 255.);
            for (int c = 0; c < 3; ++c)
                pixels[4 * (size_t(y) * ThumbnailSize + x) + c] = value;
        }
    entry->texture.load_from_raw_data(std::move(pixels), ThumbnailSize, ThumbnailSize);
    return &entry->texture;
}

bool GLGizmoSurfaceTexture::draw_tile(const char *id, const GLTexture *texture, float size, bool selected, const ColorRGBA *color)
{
    const bool   clicked = ImGui::InvisibleButton(id, {size, size});
    const bool   hovered = ImGui::IsItemHovered();
    const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    const float  scale = m_parent.get_scale(), rounding = 3.f * scale;
    ImDrawList  *draw  = ImGui::GetWindowDrawList();
    if (texture != nullptr)
        draw->AddImageRounded((ImTextureID) (intptr_t) texture->get_id(), lo, hi, {0, 0}, {1, 1}, color ? to_imgui(*color) : IM_COL32_WHITE, rounding);
    if (selected)
        draw->AddRect({lo.x - 2.f * scale, lo.y - 2.f * scale}, {hi.x + 2.f * scale, hi.y + 2.f * scale}, ImGui::GetColorU32(ImGuiWrapper::COL_ORCA),
                      rounding + 2.f * scale, 0, 2.f * scale);
    else if (hovered)
        draw->AddRect(lo, hi, ImGui::GetColorU32(ImGuiWrapper::COL_ORCA), rounding, 0, 1.5f * scale);
    return clicked;
}

bool GLGizmoSurfaceTexture::draw_segments(const char *id, const std::vector<wxString> &labels, int &selected, float width)
{
    bool         changed = false;
    const float  scale = m_parent.get_scale(), height = ImGui::GetFrameHeight(), rounding = 3.f * scale;
    ImDrawList  *draw  = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImU32  track  = ImGui::GetColorU32(m_is_dark_mode ? ImVec4(1.f, 1.f, 1.f, 0.08f) : ImVec4(0.f, 0.f, 0.f, 0.06f));
    draw->AddRectFilled(origin, {origin.x + width, origin.y + height}, track, rounding);

    // Longer words get more room.
    std::vector<std::string> texts;
    std::vector<float>       sizes;
    float                    total = 0.f;
    for (const wxString &label : labels) {
        texts.emplace_back(into_u8(label));
        sizes.emplace_back(ImGui::CalcTextSize(texts.back().c_str()).x);
        total += sizes.back();
    }
    const float padding = std::max(0.f, (width - total) / labels.size());
    float       x       = origin.x;
    ImGui::PushID(id);
    for (int i = 0; i < int(labels.size()); ++i) {
        const float w = sizes[i] + padding;
        ImGui::SetCursorScreenPos({x, origin.y});
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##segment", {w, height}) && selected != i) {
            selected = i;
            changed  = true;
        }
        const bool hovered = ImGui::IsItemHovered();
        ImGui::PopID();
        if (selected == i)
            draw->AddRectFilled({x, origin.y}, {x + w, origin.y + height}, ImGui::GetColorU32(ImGuiWrapper::COL_ORCA), rounding);
        else if (hovered)
            draw->AddRectFilled({x, origin.y}, {x + w, origin.y + height}, track, rounding);
        draw->AddText({x + 0.5f * padding, origin.y + 0.5f * (height - ImGui::GetFontSize())}, selected == i ? IM_COL32_WHITE : ImGui::GetColorU32(ImGuiCol_Text),
                      texts[i].c_str());
        x += w;
    }
    ImGui::PopID();
    return changed;
}

bool GLGizmoSurfaceTexture::draw_slider(const wxString &label, double &value, double min, double max, const char *format, const wxString &tooltip)
{
    const float       number_width = m_imgui->scaled(4.2f), spacing = m_imgui->scaled(0.6f);
    const float       left  = ImGui::GetCursorPosX();
    const std::string id    = into_u8(label);
    float             shown = float(value);
    bool              changed = false;

    ImGui::AlignTextToFramePadding();
    m_imgui->text(label);
    if (ImGui::IsItemHovered() && !tooltip.empty())
        m_imgui->tooltip(tooltip, m_imgui->scaled(20.f));
    ImGui::SameLine(left + m_label_width);
    ImGui::PushItemWidth(m_content_width - m_label_width - number_width - spacing);
    changed |= m_imgui->bbl_slider_float_style("##slider_" + id, &shown, float(min), float(max), format, 1.0f, true, tooltip);
    m_commit |= ImGui::IsItemDeactivatedAfterEdit();
    ImGui::PopItemWidth();
    ImGui::SameLine(left + m_content_width - number_width);
    ImGui::PushItemWidth(number_width);
    changed |= ImGui::BBLDragFloat(("##input_" + id).c_str(), &shown, float(max - min) / 500.f, 0.0f, 0.0f, format);
    m_commit |= ImGui::IsItemDeactivatedAfterEdit();
    ImGui::PopItemWidth();
    if (changed) {
        value = shown;
        params().clamp();
        m_settings_changed = true;
    }
    return changed;
}

void GLGizmoSurfaceTexture::draw_tools()
{
    const std::array<wchar_t, 4> tools = {ImGui::FillButtonIcon, ImGui::CircleButtonIcon, ImGui::SphereButtonIcon, ImGui::TriangleButtonIcon};
    const std::array<wchar_t, 4> icons = m_is_dark_mode ? std::array<wchar_t, 4>{ImGui::FillButtonDarkIcon, ImGui::CircleButtonDarkIcon,
                                                                                 ImGui::SphereButtonDarkIcon, ImGui::TriangleButtonDarkIcon} :
                                                          tools;
    const std::array<wxString, 4> names = {_L("Fill a surface up to its edges"), _L("Round brush"), _L("Sphere brush"), _L("Single triangles")};
    const float                   left  = ImGui::GetCursorPosX();

    for (size_t i = 0; i < tools.size(); ++i) {
        const bool selected = m_current_tool == tools[i];
        if (i > 0)
            ImGui::SameLine();
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, selected ? 1.f : 0.f);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 1.f, 1.f, 1.f)); // icons have their own colors
        ImGui::PushStyleColor(ImGuiCol_Border, ImGuiWrapper::COL_ORCA);
        ImGui::PushStyleColor(ImGuiCol_Button, selected ? ImVec4(0.f, 0.59f, 0.53f, 0.25f) : ImVec4(0.f, 0.f, 0.f, 0.f));
        const bool clicked = ImGui::Button(into_u8(std::wstring(1, icons[i])).c_str());
        ImGui::PopStyleColor(3);
        ImGui::PopStyleVar();
        if (ImGui::IsItemHovered())
            m_imgui->tooltip(names[i], m_imgui->scaled(20.f));
        if (clicked && !selected) {
            FinishPaintingInteraction();
            m_current_tool = tools[i];
            for (auto &selector : m_triangle_selectors)
                selector->SetPointerPreviewEnabled(m_current_tool == ImGui::TriangleButtonIcon);
        }
    }
    m_tool_type   = m_current_tool == ImGui::FillButtonIcon ? ToolType::SMART_FILL : ToolType::BRUSH;
    m_cursor_type = m_current_tool == ImGui::CircleButtonIcon ? TriangleSelector::CursorType::CIRCLE :
                    m_current_tool == ImGui::SphereButtonIcon ? TriangleSelector::CursorType::SPHERE :
                                                                TriangleSelector::CursorType::POINTER;

    // One click covers the usual mug or vase.
    const wxString walls = _L("Outer walls"), everything = _L("Everything");
    const float    padding = 2.f * ImGui::GetStyle().FramePadding.x, spacing = ImGui::GetStyle().ItemSpacing.x;
    ImGui::SameLine(left + m_content_width - m_imgui->calc_text_size(walls).x - m_imgui->calc_text_size(everything).x - 2.f * padding - spacing);
    if (m_imgui->button(walls, _L("Put the selected texture all the way around the outside. The inside of a mug or vase stays smooth.")))
        fill(true);
    ImGui::SameLine();
    if (m_imgui->button(everything, _L("Put the selected texture on the whole object, except on surfaces that face down")))
        fill(false);

    const bool        fill_tool    = m_current_tool == ImGui::FillButtonIcon;
    const float       number_width = m_imgui->scaled(4.2f), slider_width = m_content_width - m_label_width - number_width - m_imgui->scaled(0.6f);
    const std::string degrees      = std::string("%.f") + I18N::translate_utf8("°", "Degree sign");
    if (fill_tool || m_current_tool != ImGui::TriangleButtonIcon) {
        float      &value = fill_tool ? m_smart_fill_angle : m_cursor_radius;
        const float min = fill_tool ? SmartFillAngleMin : CursorRadiusMin, max = fill_tool ? SmartFillAngleMax : CursorRadiusMax;
        const char *format = fill_tool ? degrees.c_str() : "%.2f";
        ImGui::AlignTextToFramePadding();
        m_imgui->text(fill_tool ? _L("Stop at edges") : _L("Brush size"));
        ImGui::SameLine(left + m_label_width);
        ImGui::PushItemWidth(slider_width);
        bool changed = m_imgui->bbl_slider_float_style("##tool_size", &value, min, max, format, 1.0f, true,
                                                       fill_tool ? _L("The fill stops where the surface bends by more than this angle") : wxString());
        ImGui::PopItemWidth();
        ImGui::SameLine(left + m_content_width - number_width);
        ImGui::PushItemWidth(number_width);
        changed |= ImGui::BBLDragFloat("##tool_size_input", &value, 0.05f, 0.0f, 0.0f, format);
        ImGui::PopItemWidth();
        value = std::clamp(value, min, max);
        if (changed && fill_tool)
            FinishPaintingInteraction();
    }
}

void GLGizmoSurfaceTexture::draw_slots()
{
    const float size = m_imgui->scaled(2.1f), left = ImGui::GetCursorPosX(), step = (m_content_width - size) / 8.f;
    int         column = 0;
    int         clicked = 0;
    for (const auto &[slot, value] : m_slots) {
        if (column > 0)
            ImGui::SameLine(left + column * step);
        ++column;
        const std::string id = "##slot" + std::to_string(slot);
        if (draw_tile(id.c_str(), thumbnail(id, value, value.pattern == "image" ? 1. : 1.5), size, slot == m_slot, &slot_color(slot)))
            clicked = slot;
        if (ImGui::IsItemHovered())
            m_imgui->tooltip(_L("Texture") + wxString::Format(" %d", slot), m_imgui->scaled(20.f));
    }
    if (clicked > 0 && clicked != m_slot) {
        FinishPaintingInteraction();
        m_slot = clicked;
        update_notes();
    }
    auto icon_button = [&](const char *id, bool plus, const wxString &tooltip) {
        const bool   pressed = ImGui::InvisibleButton(id, {size, size});
        const bool   hovered = ImGui::IsItemHovered();
        const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax(), c{0.5f * (lo.x + hi.x), 0.5f * (lo.y + hi.y)};
        const ImU32  color = ImGui::GetColorU32(hovered ? ImGuiWrapper::COL_ORCA : ImGui::GetStyleColorVec4(ImGuiCol_Text));
        const float  r = 0.2f * size, thickness = 1.5f * m_parent.get_scale();
        ImDrawList  *draw = ImGui::GetWindowDrawList();
        draw->AddRect(lo, hi, hovered ? color : ImGui::GetColorU32(ImGuiCol_TextDisabled, 0.6f), 3.f * m_parent.get_scale());
        draw->AddLine({c.x - r, c.y}, {c.x + r, c.y}, color, thickness);
        if (plus)
            draw->AddLine({c.x, c.y - r}, {c.x, c.y + r}, color, thickness);
        if (hovered)
            m_imgui->tooltip(tooltip, m_imgui->scaled(20.f));
        return pressed;
    };
    if (int(m_slots.size()) < SurfaceTexture::MaxSlots) {
        ImGui::SameLine(left + column * step);
        if (icon_button("##add_slot", true, _L("Add another texture"))) {
            FinishPaintingInteraction();
            add_slot();
        }
        ++column;
    }
    ImGui::SameLine(left + 8.f * step);
    if (icon_button("##remove_slot", false, _L("Remove the selected texture and its paint")))
        remove_slot();
}

void GLGizmoSurfaceTexture::draw_gallery(float max_height)
{
    const std::array<const char *, 5> categories = {"", "Geometric", "Flowing", "Woven", "Natural"};
    draw_segments("categories", {_L("All"), _L("Geometric"), _L("Flowing"), _L("Woven"), _L("Natural")}, m_category, m_content_width);

    constexpr int columns = 6;
    const float   scrollbar = ImGui::GetStyle().ScrollbarSize, gap = m_imgui->scaled(0.55f);
    const float   margin = 3.f * m_parent.get_scale(); // room for the frame of the selected tile
    const float   size = (m_content_width - scrollbar - 2.f * margin - (columns - 1) * gap) / columns;

    std::vector<const SurfaceTexture::Pattern *> shown;
    for (const SurfaceTexture::Pattern &pattern : SurfaceTexture::patterns())
        if (m_category == 0 || std::string(pattern.category) == categories[size_t(m_category)])
            shown.emplace_back(&pattern);
    const int   count = 1 + int(m_images.size()) + int(shown.size());
    const int   rows  = (count + columns - 1) / columns;
    const float height = std::min(max_height, rows * (size + gap) - gap + 2.f * margin);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, gap));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.f, 0.f, 0.f, 0.f));
    ImGui::BeginChild("##patterns", {m_content_width, height}, false);

    int  cell     = 0;
    auto place    = [&]() {
        ImGui::SetCursorPos({margin + (cell % columns) * (size + gap), margin + (cell / columns) * (size + gap)});
        ++cell;
    };
    const Params &current = params();
    std::string   chosen;
    std::shared_ptr<const Image> chosen_image;

    place();
    if (ImGui::InvisibleButton("##import", {size, size}))
        // A dialog must not open in the middle of a frame.
        wxGetApp().CallAfter([this]() { import_image(); });
    {
        const bool   hovered = ImGui::IsItemHovered();
        const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
        const ImU32  color = ImGui::GetColorU32(hovered ? ImGuiWrapper::COL_ORCA : ImGui::GetStyleColorVec4(ImGuiCol_Text));
        const float  thickness = 1.5f * m_parent.get_scale();
        ImDrawList  *draw = ImGui::GetWindowDrawList();
        draw->AddRect(lo, hi, hovered ? color : ImGui::GetColorU32(ImGuiCol_TextDisabled, 0.6f), 3.f * m_parent.get_scale());
        auto at = [&](float x, float y) { return ImVec2(lo.x + x * size, lo.y + y * size); };
        // A picture of mountains, with a plus.
        draw->AddRect(at(0.2f, 0.28f), at(0.72f, 0.74f), color, 2.f, 0, thickness);
        draw->AddLine(at(0.22f, 0.68f), at(0.38f, 0.48f), color, thickness);
        draw->AddLine(at(0.38f, 0.48f), at(0.5f, 0.62f), color, thickness);
        draw->AddLine(at(0.5f, 0.62f), at(0.58f, 0.54f), color, thickness);
        draw->AddLine(at(0.58f, 0.54f), at(0.7f, 0.68f), color, thickness);
        draw->AddLine(at(0.72f, 0.2f), at(0.9f, 0.2f), color, thickness);
        draw->AddLine(at(0.81f, 0.11f), at(0.81f, 0.29f), color, thickness);
        if (hovered)
            m_imgui->tooltip(_L("Use your own image. Bright parts are high, dark parts are low."), m_imgui->scaled(20.f));
    }

    // The name and a larger picture of the tile under the mouse.
    auto hint = [&](const GLTexture *texture, const wxString &name) {
        if (!ImGui::IsItemHovered())
            return;
        const float large = m_imgui->scaled(8.f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.f, 8.f));
        ImGui::BeginTooltip();
        ImGui::Image((ImTextureID) (intptr_t) texture->get_id(), {large, large});
        m_imgui->text(name);
        ImGui::EndTooltip();
        ImGui::PopStyleVar();
    };
    for (size_t i = 0; i < m_images.size(); ++i) {
        place();
        Params image_params   = default_params("image");
        image_params.image    = m_images[i];
        const std::string id  = "##image" + std::to_string(i);
        const GLTexture  *picture = thumbnail(id, image_params, 1.);
        if (draw_tile(id.c_str(), picture, size, current.pattern == "image" && current.image && *current.image == *m_images[i], nullptr)) {
            chosen       = "image";
            chosen_image = m_images[i];
        }
        hint(picture, from_u8(m_images[i]->name));
    }
    for (const SurfaceTexture::Pattern *pattern : shown) {
        place();
        const std::string id = std::string("##pattern_") + pattern->id;
        const GLTexture  *picture = thumbnail(id, pattern->defaults, 2.);
        if (draw_tile(id.c_str(), picture, size, current.pattern == pattern->id, nullptr))
            chosen = pattern->id;
        hint(picture, _(wxString::FromUTF8(pattern->name)));
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);

    if (!chosen.empty() && (chosen != current.pattern || chosen_image != current.image))
        set_pattern(chosen, chosen_image);
}

void GLGizmoSurfaceTexture::draw_settings()
{
    Params &p       = params();
    bool    changed = false, final = false;
    const float left = ImGui::GetCursorPosX();

    draw_slider(_L("Scale"), p.size, 1., 60., "%.1f mm", _L("Width of one repeat. Around a closed shape it is adjusted a little so that the pattern closes exactly."));
    draw_slider(_L("Rotation"), p.rotation, -180., 180., "%.0f°", _L("Turns the pattern. Around a closed shape it snaps to the nearest angle at which the pattern closes."));
    draw_slider(_L("Displacement"), p.displacement, 0., 3., "%.2f mm", _L("Depth of the relief, from its lowest to its highest point."));
    draw_slider(_L("Bump"), p.bump, 0., 1., "%.2f mm", _L("Extra depth for the fine detail only: edges and grain."));
    draw_slider(_L("Sharpness"), p.sharpness, 0., 100., "%.0f %%", _L("Low is soft and rounded, 50 % is the pattern as designed, high gives crisp edges."));

    bool own_speed = p.speed > 0.;
    if (m_imgui->bbl_checkbox(_L("Own print speed"), own_speed)) {
        p.speed = own_speed ? 50. : 0.;
        changed = final = true;
    }
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(_L("Speed of the outer wall and top surface where this texture is. Otherwise the speed of the print profile is used."), m_imgui->scaled(20.f));
    if (own_speed)
        draw_slider(_L("Speed"), p.speed, 5., 300., "%.0f mm/s", {});

    int direction = int(p.direction);
    if (draw_segments("direction", {_L("Raise"), _L("Both ways"), _L("Engrave")}, direction, m_content_width)) {
        p.direction = Direction(direction);
        changed = final = true;
    }

    // Further settings
    {
        const bool   pressed = ImGui::InvisibleButton("##more", {m_content_width, ImGui::GetFrameHeight()});
        const bool   hovered = ImGui::IsItemHovered();
        const ImVec2 lo = ImGui::GetItemRectMin();
        const ImU32  color = ImGui::GetColorU32(hovered ? ImGuiWrapper::COL_ORCA : ImGui::GetStyleColorVec4(ImGuiCol_Text));
        const float  top = lo.y + 0.5f * (ImGui::GetFrameHeight() - ImGui::GetFontSize());
        ImGui::RenderArrow(ImGui::GetWindowDrawList(), {lo.x, top}, color, m_show_more ? ImGuiDir_Down : ImGuiDir_Right, 0.8f);
        ImGui::GetWindowDrawList()->AddText({lo.x + m_imgui->scaled(1.3f), top}, color, _u8L("More settings").c_str());
        if (pressed)
            m_show_more = !m_show_more;
    }
    if (m_show_more) {
        draw_slider(_L("Stretch"), p.stretch, 0.25, 4., "%.2f x", _L("Height of one repeat compared to its natural height."));
        draw_slider(_L("Shift sideways"), p.shift_x, -30., 30., "%.1f mm", {});
        draw_slider(_L("Shift up"), p.shift_y, -30., 30., "%.1f mm", {});
        draw_slider(_L("Fade at border"), p.edge_fade, 0., 10., "%.1f mm", _L("The relief fades out over this distance towards the border of the painted area."));

        auto choice = [&](const wxString &label, const char *id, const std::vector<wxString> &labels, int value, const wxString &tooltip) {
            ImGui::AlignTextToFramePadding();
            m_imgui->text(label);
            if (ImGui::IsItemHovered())
                m_imgui->tooltip(tooltip, m_imgui->scaled(20.f));
            ImGui::SameLine(left + m_label_width);
            if (draw_segments(id, labels, value, m_content_width - m_label_width))
                changed = final = true;
            return value;
        };
        p.mapping = Mapping(choice(_L("Projection"), "mapping", {_L("Auto"), _L("Wrap"), _L("Flat")}, int(p.mapping),
                                   _L("Wrap goes around the object and closes on itself. Flat projects straight onto the surface. Auto picks the one that fits.")));
        if (p.pattern == "image")
            p.tiling = ImageTiling(choice(_L("Image edges"), "tiling", {_L("Blend"), _L("Mirror"), _L("Repeat")}, int(p.tiling),
                                          _L("How the repeats of the image join. Use Repeat for images that are made to tile.")));
        if (m_imgui->bbl_checkbox(_L("Swap high and low"), p.invert))
            changed = final = true;
        if (m_imgui->bbl_checkbox(_L("Also on the first layer"), p.first_layer))
            changed = final = true;
    }
    if (changed) {
        m_settings_changed = true;
        m_commit |= final;
    }
}

void GLGizmoSurfaceTexture::draw_notes()
{
    if (!is_painted()) {
        m_imgui->text_wrapped(_L("Click a surface of the object to texture it, or use the buttons at the top. Hold Shift to erase."), m_content_width);
        return;
    }
    for (const Note &note : m_notes) {
        const float  bar = 3.f * m_parent.get_scale();
        const ImVec2 lo  = ImGui::GetCursorScreenPos();
        ImGui::Indent(3.f * bar);
        m_imgui->text_wrapped(note.text, m_content_width - 3.f * bar);
        ImGui::Unindent(3.f * bar);
        ImGui::GetWindowDrawList()->AddRectFilled(lo, {lo.x + bar, ImGui::GetItemRectMax().y},
                                                  ImGui::GetColorU32(note.warning ? ImGuiWrapper::COL_ORANGE_LIGHT : ImGuiWrapper::COL_ORCA), 0.5f * bar);
    }
}

void GLGizmoSurfaceTexture::draw_footer(float x, float y)
{
    const float left         = ImGui::GetCursorPosX();
    const float number_width = m_imgui->scaled(4.2f);
    if (m_c->object_clipper()->get_position() == 0.f) {
        ImGui::AlignTextToFramePadding();
        m_imgui->text(_L("Section view"));
    } else if (m_imgui->button(_L("Reset view")))
        wxGetApp().CallAfter([this]() { m_c->object_clipper()->set_position_by_ratio(-1., false); });
    float position = float(m_c->object_clipper()->get_position());
    ImGui::SameLine(left + m_label_width);
    ImGui::PushItemWidth(m_content_width - m_label_width - number_width - m_imgui->scaled(0.6f));
    bool moved = m_imgui->bbl_slider_float_style("##clp_dist", &position, 0.f, 1.f, "%.2f", 1.0f, true);
    ImGui::PopItemWidth();
    ImGui::SameLine(left + m_content_width - number_width);
    ImGui::PushItemWidth(number_width);
    moved |= ImGui::BBLDragFloat("##clp_dist_input", &position, 0.05f, 0.0f, 0.0f, "%.2f");
    ImGui::PopItemWidth();
    if (moved)
        m_c->object_clipper()->set_position_by_ratio(position, true);

    if (m_imgui->bbl_checkbox(_L("Show relief"), m_show_relief)) {
        m_settings_changed = true;
        m_parent.set_as_dirty();
    }
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(_L("Shows the texture on the object as it will be sliced. Turn it off on a slow computer."), m_imgui->scaled(20.f));
    const wxString reset = _L("Defaults"), erase = _L("Erase all");
    const float    padding = 2.f * ImGui::GetStyle().FramePadding.x;
    ImGui::SameLine(left + m_content_width - m_imgui->calc_text_size(reset).x - m_imgui->calc_text_size(erase).x - 2.f * padding - ImGui::GetStyle().ItemSpacing.x);
    if (m_imgui->button(reset, _L("Set the selected texture back to the settings its pattern starts with"))) {
        Params fresh = default_params(params().pattern);
        fresh.image  = params().image;
        params()     = std::move(fresh);
        m_settings_changed = m_commit = true;
    }
    ImGui::SameLine();
    if (m_imgui->button(erase, _L("Remove all texture paint from the object")))
        erase_all();
}

void GLGizmoSurfaceTexture::on_render_input_window(float x, float y, float bottom_limit)
{
    if (!m_c->selection_info()->model_object() || m_triangle_selectors.empty())
        return;

    const float scale = m_parent.get_scale();
    y = std::max(0.f, std::min(y, bottom_limit - m_window_height));
    GizmoImguiSetNextWIndowPos(x, y, ImGuiCond_Always, 0.0f, 0.0f);

    ImGuiWrapper::push_toolbar_style(scale);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.f * scale, 7.f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 8.f * scale);
    ImGui::SetNextWindowSizeConstraints({0.f, 0.f}, {FLT_MAX, std::max(m_imgui->scaled(15.f), bottom_limit)});
    GizmoImguiBegin(get_name(), ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar);

    m_label_width = 0.f;
    for (const wxString &label : {_L("Stop at edges"), _L("Brush size"), _L("Scale"), _L("Rotation"), _L("Displacement"), _L("Bump"), _L("Sharpness"), _L("Speed"),
                                  _L("Stretch"), _L("Shift sideways"), _L("Shift up"), _L("Fade at border"), _L("Projection"), _L("Image edges"), _L("Section view")})
        m_label_width = std::max(m_label_width, m_imgui->calc_text_size(label).x);
    m_label_width += m_imgui->scaled(1.f);
    m_content_width = std::max(m_imgui->scaled(23.f), m_label_width + m_imgui->scaled(13.f));

    m_commit = false;
    draw_tools();
    ImGui::Separator();
    draw_slots();
    draw_gallery(m_show_more || bottom_limit < m_imgui->scaled(46.f) ? m_imgui->scaled(5.5f) : m_imgui->scaled(9.3f));
    ImGui::Separator();
    draw_settings();
    ImGui::Separator();
    draw_notes();
    ImGui::Separator();
    draw_footer(x, y);

    if (m_settings_changed)
        m_parent.set_as_dirty();
    // The window takes its new size one frame late.
    if (std::abs(m_window_height - ImGui::GetWindowHeight()) > 1.f)
        m_parent.request_extra_frame();
    m_window_height = ImGui::GetWindowHeight();
    GizmoImguiEnd();
    ImGui::PopStyleVar(2);
    ImGuiWrapper::pop_toolbar_style();

    if (m_commit)
        commit_slots(_u8L("Change texture settings"));
}

} // namespace Slic3r::GUI
