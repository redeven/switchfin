#pragma once

#ifdef USE_HDR_OUTPUT

#include "view/hdr_output.hpp"
#include <cstdint>

struct wl_compositor;
struct wl_display;
struct wl_egl_window;
struct wl_event_queue;
struct wl_registry;
struct wl_subcompositor;
struct wl_subsurface;
struct wl_surface;
struct wp_color_management_surface_feedback_v1;
struct wp_color_management_surface_v1;
struct wp_color_manager_v1;
struct wp_image_description_v1;
struct wp_viewport;
struct wp_viewporter;

/// Wayland subsurface below the application window, with its own EGL context.
/// The compositor blends the SDR user interface over it, so the video can use
/// a different color space than the window.
class WaylandVideoSurface : public HdrOutput {
public:
    static bool isWaylandSession();

    /// Must be called before the application window is created.
    static void requestTransparentWindow();

    static std::unique_ptr<WaylandVideoSurface> create();

    ~WaylandVideoSurface() override;

    void withContext(const std::function<void()>& task) override;
    bool drawVideo(const Render& render) override;
    void hide() override;
    bool pollDisplay() override;
    bool displayIsHdr() const override { return displayHdr; }
    bool setHdr(const HdrMetadata& metadata) override;
    void setSdr() override;

private:
    WaylandVideoSurface() = default;

    struct Listeners;

    /// Match the size of the application window.
    void resize();
    bool init();
    bool bindGlobals();
    bool createSurface();
    bool createContext();
    void queryPreferredDescription();
    bool applyDescription(const HdrMetadata* metadata);
    bool supportsHdr() const { return parametric && transferPq && primariesBt2020; }

    wl_display* display = nullptr;
    wl_event_queue* queue = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_subcompositor* subcompositor = nullptr;
    wp_viewporter* viewporter = nullptr;
    wp_color_manager_v1* colorManager = nullptr;

    wl_surface* surface = nullptr;
    wl_subsurface* subsurface = nullptr;
    wp_viewport* viewport = nullptr;
    wp_color_management_surface_v1* colorSurface = nullptr;
    wp_color_management_surface_feedback_v1* feedback = nullptr;
    wp_image_description_v1* preferredDescription = nullptr;

    wl_egl_window* eglWindow = nullptr;
    void* eglDisplay = nullptr;
    void* eglSurface = nullptr;
    void* eglContext = nullptr;

    int width = 0;
    int height = 0;
    int depth = 0;
    bool visible = false;

    bool parametric = false;
    bool transferPq = false;
    bool primariesBt2020 = false;
    bool masteringMetadata = false;

    uint32_t referenceLuma = 0;
    uint32_t targetMaxLuma = 0;
    bool displayHdr = false;
    bool displayChanged = false;
};

#endif
