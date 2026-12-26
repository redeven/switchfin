#pragma once

#ifdef USE_WAYLAND_HDR

#include <array>
#include <cstdint>
#include <memory>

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

/// HDR10 static metadata, luminances in cd/m². Zero means unknown.
struct HdrMetadata {
    double minLuma = 0;
    double maxLuma = 0;
    double maxCll = 0;
    double maxFall = 0;
    // xy pairs of red, green, blue and white
    std::array<double, 8> primaries{};

    bool operator==(const HdrMetadata& other) const {
        return minLuma == other.minLuma && maxLuma == other.maxLuma && maxCll == other.maxCll &&
               maxFall == other.maxFall && primaries == other.primaries;
    }
};

/// Wayland subsurface below the application window, with its own EGL context.
/// The compositor blends the SDR user interface over it, so the video can use
/// a different color space than the window.
class WaylandVideoSurface {
public:
    /// Makes the EGL context of a surface current during its lifetime.
    /// Does nothing when the surface is null.
    class ContextGuard {
    public:
        explicit ContextGuard(const WaylandVideoSurface* surface);
        ~ContextGuard();
        ContextGuard(const ContextGuard&) = delete;
        ContextGuard& operator=(const ContextGuard&) = delete;

    private:
        bool active = false;
        void* display = nullptr;
        void* drawSurface = nullptr;
        void* readSurface = nullptr;
        void* context = nullptr;
    };

    static bool isWaylandSession();

    /// Must be called before the application window is created.
    static void requestTransparentWindow();

    /// @return nullptr if the window, the driver or the compositor lacks a requirement
    static std::unique_ptr<WaylandVideoSurface> create();

    ~WaylandVideoSurface();

    /// Match the size of the application window.
    void resize();

    /// Show the rendered frame. It appears together with the next window frame.
    void present();

    void hide();

    /// @return true if displayIsHdr() may have changed
    bool dispatchEvents();

    bool displayIsHdr() const { return displayHdr; }

    /// Tag the surface as BT.2020 PQ.
    bool setHdr(const HdrMetadata& metadata);

    void setSdr();

    int getWidth() const { return width; }
    int getHeight() const { return height; }
    /// Bits per color channel
    int getDepth() const { return depth; }

private:
    WaylandVideoSurface() = default;

    struct Listeners;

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
