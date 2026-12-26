#pragma once

#ifdef USE_GAMESCOPE_HDR

#include "view/hdr_output.hpp"
#include <borealis/core/application.hpp>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

struct gamescope_swapchain;
struct gamescope_swapchain_factory_v2;
struct gbm_device;
struct wl_callback;
struct wl_compositor;
struct wl_display;
struct wl_registry;
struct wl_surface;
struct zwp_linux_dmabuf_v1;

/// Replaces the content of the X11 window with a surface tagged as HDR10, like
/// the Vulkan layer of gamescope does for games. Gamescope does not blend other
/// surfaces over it, so the user interface is composed with the video here.
class GamescopeOutput : public HdrOutput {
public:
    static bool isGamescopeSession();

    static std::unique_ptr<GamescopeOutput> create();

    ~GamescopeOutput() override;

    bool drawVideo(const Render& render) override;
    void hide() override;
    bool pollDisplay() override;
    bool displayIsHdr() const override { return displayHdr; }
    bool setHdr(const HdrMetadata& metadata) override;
    void setSdr() override;

private:
    struct Buffer;
    struct Egl;
    struct Format;
    struct Listeners;

    GamescopeOutput();

    bool init();
    bool bindGlobals();
    bool openDevice();
    bool chooseFormat();
    bool createProgram();

    bool resize();
    bool createBuffer(Buffer& buffer);
    void destroyBuffers();

    /// Take over the content of the window.
    void show();
    void describeContent();
    /// Runs after the UI of the frame was drawn.
    void present();
    void compose(const Buffer& buffer);
    void synchronize(const Buffer& buffer);

    /// Handle events until the condition is met.
    /// @return false on timeout or when the connection is lost
    bool waitFor(const std::function<bool()>& condition, std::chrono::milliseconds timeout);
    std::optional<uint32_t> readRootProperty(const char* name) const;

    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    zwp_linux_dmabuf_v1* dmabuf = nullptr;
    gamescope_swapchain_factory_v2* swapchainFactory = nullptr;

    wl_surface* surface = nullptr;
    gamescope_swapchain* swapchain = nullptr;
    wl_callback* frameCallback = nullptr;
    bool retired = false;

    std::unique_ptr<Egl> egl;
    int deviceFd = -1;
    gbm_device* device = nullptr;
    // DRM modifiers supported by gamescope, by DRM format
    std::map<uint32_t, std::vector<uint64_t>> compositorModifiers;
    const Format* format = nullptr;
    std::vector<uint64_t> modifiers;

    std::vector<Buffer> buffers;
    int windowFramebuffer = 0;
    unsigned videoTexture = 0;
    unsigned videoFramebuffer = 0;
    unsigned uiTexture = 0;
    unsigned uiStencil = 0;
    unsigned uiFramebuffer = 0;
    unsigned vertexArray = 0;
    unsigned program = 0;
    int uiLumaUniform = -1;
    int width = 0;
    int height = 0;

    bool hdr = false;
    HdrMetadata metadata;
    bool frameDrawn = false;

    bool failed = false;
    bool displayHdr = false;
    uint32_t serverId = 0;
    float uiLuma = 0;
    std::chrono::steady_clock::time_point lastPoll{};

    brls::VoidEvent::Subscription frameSubscription;
    bool subscribed = false;
};

#endif
