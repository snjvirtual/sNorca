#ifndef slic3r_GLGizmoSurfaceTexture_hpp_
#define slic3r_GLGizmoSurfaceTexture_hpp_

#include "GLGizmoPainterBase.hpp"

#include "libslic3r/Feature/SurfaceTexture/SurfaceTexture.hpp"
#include "slic3r/GUI/GLTexture.hpp"
#include "slic3r/GUI/I18N.hpp"

namespace Slic3r::GUI {

// Paints relief textures on a model. An object has up to SurfaceTexture::MaxSlots textures, each with its own settings.
// The relief is shown on the model while it is edited, computed by the same code as in the slicer.
class GLGizmoSurfaceTexture : public GLGizmoPainterBase
{
public:
    GLGizmoSurfaceTexture(GLCanvas3D &parent, const std::string &icon_filename, unsigned int sprite_id);

    void render_painter_gizmo() override;
    bool gizmo_event(SLAGizmoEventType action, const Vec2d &mouse_position, bool shift_down, bool alt_down, bool control_down) override;

protected:
    void        on_render_input_window(float x, float y, float bottom_limit) override;
    std::string on_get_name() const override;

    wxString handle_snapshot_action_name(bool shift_down, Button button_down) const override;

    std::string get_gizmo_entering_text() const override { return _u8L("Entering Surface textures"); }
    std::string get_gizmo_leaving_text() const override { return _u8L("Leaving Surface textures"); }
    std::string get_action_snapshot_name() const override { return _u8L("Surface texture editing"); }

    EnforcerBlockerType get_left_button_state_type() const override { return EnforcerBlockerType(m_slot); }
    EnforcerBlockerType get_right_button_state_type() const override { return EnforcerBlockerType::NONE; }

private:
    bool             on_init() override;
    void             update_model_object() override;
    void             update_from_model_object(bool first_update) override;
    void             on_opening() override {}
    void             on_shutdown() override;
    PainterGizmoType get_painter_type() const override { return PainterGizmoType::SURFACE_TEXTURE; }

    // Settings
    SurfaceTexture::Params &params() { return m_slots[m_slot]; }
    bool                    is_painted() const;
    // Stores the settings in the object, as one step for undo.
    void                    commit_slots(const std::string &snapshot_name);
    bool                    write_slots();
    void                    set_pattern(const std::string &id, std::shared_ptr<const SurfaceTexture::Image> image = nullptr);
    void                    add_slot();
    void                    remove_slot();
    void                    import_image();
    void                    fill(bool walls_only);
    void                    erase_all();

    // Preview
    struct Relief
    {
        int                                          volume; // index into m_triangle_selectors
        int                                          slot;
        Transform3d                                  trafo;
        indexed_triangle_set                         facets;
        std::unique_ptr<SurfaceTexture::Mapper>      mapper;
        std::unique_ptr<SurfaceTexture::PreviewMesh> mesh;
        GLModel                                      model;
    };
    Transform3d volume_matrix(const ModelVolume &volume) const;
    void        update_reliefs();
    void        update_paint_colors();
    void        render_reliefs();
    void        update_notes();

    // Panel
    const GLTexture *thumbnail(const std::string &key, const SurfaceTexture::Params &params, double repeats);
    bool             draw_segments(const char *id, const std::vector<wxString> &labels, int &selected, float width);
    bool             draw_slider(const wxString &label, double &value, double min, double max, const char *format, const wxString &tooltip);
    bool             draw_tile(const char *id, const GLTexture *texture, float size, bool selected, const ColorRGBA *color);
    void             draw_tools();
    void             draw_slots();
    void             draw_gallery(float max_height);
    void             draw_settings();
    void             draw_notes();
    void             draw_footer(float x, float y);

    SurfaceTexture::Slots m_slots;
    int                   m_slot{1};
    std::vector<std::shared_ptr<const SurfaceTexture::Image>> m_images;

    std::vector<std::unique_ptr<Relief>> m_reliefs;
    bool                                 m_show_relief{true};
    bool                                 m_facets_changed{true};
    bool                                 m_settings_changed{true};
    bool                                 m_stroke{false};
    bool                                 m_erasing{false};

    struct Note { bool warning; std::string text; };
    std::vector<Note> m_notes;

    struct Thumbnail { SurfaceTexture::Params params; GLTexture texture; };
    std::map<std::string, std::unique_ptr<Thumbnail>> m_thumbnails;

    wchar_t     m_current_tool = 0;
    int         m_category{0};
    bool        m_show_more{false};
    bool        m_commit{false};      // a setting got its final value
    float       m_label_width{0.f};
    float       m_content_width{0.f};
    float       m_window_height{0.f};
};

} // namespace Slic3r::GUI

#endif // slic3r_GLGizmoSurfaceTexture_hpp_
