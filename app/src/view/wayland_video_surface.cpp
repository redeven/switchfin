#ifdef USE_WAYLAND_HDR

#include "view/wayland_video_surface.hpp"
#include <borealis/core/application.hpp>
#include <borealis/core/logger.hpp>
#include <borealis/platforms/glfw/glfw_video.hpp>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include <unistd.h>

#define EGL_NO_X11
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#include "color-management-v1-client-protocol.h"
#include "viewporter-client-protocol.h"

#define GLFW_EXPOSE_NATIVE_WAYLAND
#define GLFW_EXPOSE_NATIVE_EGL
#include <GLFW/glfw3native.h>

namespace {

constexpr double PQ_MAX_LUMA = 10000;

GLFWwindow* getWindow() {
    auto* context = dynamic_cast<brls::GLFWVideoContext*>(brls::Application::getPlatform()->getVideoContext());
    return context ? context->getGLFWWindow() : nullptr;
}

enum class DescriptionState { Pending, Ready, Failed };

template <typename T>
T* bind(wl_registry* registry, uint32_t name, const wl_interface& interface, uint32_t version) {
    return static_cast<T*>(wl_registry_bind(registry, name, &interface, version));
}

bool hasExtension(EGLDisplay display, const char* name) {
    const char* extensions = eglQueryString(display, EGL_EXTENSIONS);
    if (!extensions) return false;
    return fmt::format(" {} ", extensions).find(fmt::format(" {} ", name)) != std::string::npos;
}

EGLint configAttrib(EGLDisplay display, EGLConfig config, EGLint attribute) {
    EGLint value = 0;
    eglGetConfigAttrib(display, config, attribute, &value);
    return value;
}

EGLConfig chooseConfig(EGLDisplay display, EGLint renderable, int depth, EGLint componentType) {
    std::vector<EGLint> attribs = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, renderable, EGL_RED_SIZE,
        depth, EGL_GREEN_SIZE, depth, EGL_BLUE_SIZE, depth};
    if (hasExtension(display, "EGL_EXT_pixel_format_float")) {
        attribs.push_back(EGL_COLOR_COMPONENT_TYPE_EXT);
        attribs.push_back(componentType);
    } else if (componentType != EGL_COLOR_COMPONENT_TYPE_FIXED_EXT) {
        return nullptr;
    }
    attribs.push_back(EGL_NONE);

    EGLint count = 0;
    if (!eglChooseConfig(display, attribs.data(), nullptr, 0, &count) || count == 0) return nullptr;
    std::vector<EGLConfig> configs(count);
    eglChooseConfig(display, attribs.data(), configs.data(), count, &count);
    configs.resize(count);

    // eglChooseConfig returns minimum sizes, deepest first
    auto it = std::find_if(configs.begin(), configs.end(), [display, depth](EGLConfig config) {
        return configAttrib(display, config, EGL_RED_SIZE) == depth && configAttrib(display, config, EGL_SAMPLES) == 0;
    });
    return it == configs.end() ? nullptr : *it;
}

}  // namespace

struct WaylandVideoSurface::Listeners {
    static WaylandVideoSurface* self(void* data) { return static_cast<WaylandVideoSurface*>(data); }

    static const wl_registry_listener* registry() {
        static const wl_registry_listener listener = {
            [](void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version) {
                auto* s = self(data);
                if (!std::strcmp(interface, wl_compositor_interface.name)) {
                    s->compositor =
                        bind<wl_compositor>(registry, name, wl_compositor_interface, std::min(version, 4u));
                } else if (!std::strcmp(interface, wl_subcompositor_interface.name)) {
                    s->subcompositor = bind<wl_subcompositor>(registry, name, wl_subcompositor_interface, 1);
                } else if (!std::strcmp(interface, wp_viewporter_interface.name)) {
                    s->viewporter = bind<wp_viewporter>(registry, name, wp_viewporter_interface, 1);
                } else if (!std::strcmp(interface, wp_color_manager_v1_interface.name)) {
                    // Later versions replace events that older protocol headers don't have
                    s->colorManager = bind<wp_color_manager_v1>(registry, name, wp_color_manager_v1_interface, 1);
                    wp_color_manager_v1_add_listener(s->colorManager, colorManager(), s);
                }
            },
            [](void*, wl_registry*, uint32_t) {},
        };
        return &listener;
    }

    static const wp_color_manager_v1_listener* colorManager() {
        static const wp_color_manager_v1_listener listener = [] {
            wp_color_manager_v1_listener l{};
            l.supported_intent = [](void*, wp_color_manager_v1*, uint32_t) {};
            l.supported_feature = [](void* data, wp_color_manager_v1*, uint32_t feature) {
                if (feature == WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC) self(data)->parametric = true;
                if (feature == WP_COLOR_MANAGER_V1_FEATURE_SET_MASTERING_DISPLAY_PRIMARIES)
                    self(data)->masteringMetadata = true;
            };
            l.supported_tf_named = [](void* data, wp_color_manager_v1*, uint32_t transfer) {
                if (transfer == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ) self(data)->transferPq = true;
            };
            l.supported_primaries_named = [](void* data, wp_color_manager_v1*, uint32_t primaries) {
                if (primaries == WP_COLOR_MANAGER_V1_PRIMARIES_BT2020) self(data)->primariesBt2020 = true;
            };
            l.done = [](void*, wp_color_manager_v1*) {};
            return l;
        }();
        return &listener;
    }

    static const wp_color_management_surface_feedback_v1_listener* feedback() {
        static const wp_color_management_surface_feedback_v1_listener listener = [] {
            wp_color_management_surface_feedback_v1_listener l{};
            l.preferred_changed = [](void* data, wp_color_management_surface_feedback_v1*, uint32_t) {
                self(data)->queryPreferredDescription();
            };
            return l;
        }();
        return &listener;
    }

    static const wp_image_description_v1_listener* preferredDescription() {
        static const wp_image_description_v1_listener listener = [] {
            wp_image_description_v1_listener l{};
            l.failed = [](void*, wp_image_description_v1*, uint32_t, const char* message) {
                brls::Logger::warning("WaylandVideoSurface: no preferred description: {}", message);
            };
            l.ready = [](void* data, wp_image_description_v1* description, uint32_t) {
                self(data)->referenceLuma = 0;
                self(data)->targetMaxLuma = 0;
                wp_image_description_info_v1_add_listener(
                    wp_image_description_v1_get_information(description), descriptionInfo(), data);
            };
            return l;
        }();
        return &listener;
    }

    static const wp_image_description_info_v1_listener* descriptionInfo() {
        using Info = wp_image_description_info_v1;
        static const wp_image_description_info_v1_listener listener = [] {
            wp_image_description_info_v1_listener l{};
            l.done = [](void* data, Info* info) {
                auto* s = self(data);
                wp_image_description_info_v1_destroy(info);
                const bool hdr = s->targetMaxLuma > s->referenceLuma;
                brls::Logger::info("WaylandVideoSurface: display peak {} reference {} cd/m² => {}", s->targetMaxLuma,
                    s->referenceLuma, hdr ? "HDR" : "SDR");
                if (hdr != s->displayHdr) s->displayChanged = true;
                s->displayHdr = hdr;
            };
            l.icc_file = [](void*, Info*, int32_t fd, uint32_t) { close(fd); };
            l.primaries = [](void*, Info*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t) {};
            l.primaries_named = [](void*, Info*, uint32_t) {};
            l.tf_power = [](void*, Info*, uint32_t) {};
            l.tf_named = [](void*, Info*, uint32_t) {};
            l.luminances = [](void* data, Info*, uint32_t, uint32_t, uint32_t reference) {
                self(data)->referenceLuma = reference;
            };
            l.target_primaries = [](void*, Info*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t,
                                     int32_t) {};
            l.target_luminance = [](void* data, Info*, uint32_t, uint32_t max) { self(data)->targetMaxLuma = max; };
            l.target_max_cll = [](void*, Info*, uint32_t) {};
            l.target_max_fall = [](void*, Info*, uint32_t) {};
            return l;
        }();
        return &listener;
    }

    static const wp_image_description_v1_listener* videoDescription() {
        static const wp_image_description_v1_listener listener = [] {
            wp_image_description_v1_listener l{};
            l.failed = [](void* data, wp_image_description_v1*, uint32_t, const char* message) {
                brls::Logger::warning("WaylandVideoSurface: image description rejected: {}", message);
                *static_cast<DescriptionState*>(data) = DescriptionState::Failed;
            };
            l.ready = [](void* data, wp_image_description_v1*, uint32_t) {
                *static_cast<DescriptionState*>(data) = DescriptionState::Ready;
            };
            return l;
        }();
        return &listener;
    }
};

WaylandVideoSurface::ContextGuard::ContextGuard(const WaylandVideoSurface* surface) {
    if (!surface) return;
    display = eglGetCurrentDisplay();
    drawSurface = eglGetCurrentSurface(EGL_DRAW);
    readSurface = eglGetCurrentSurface(EGL_READ);
    context = eglGetCurrentContext();
    active = eglMakeCurrent(surface->eglDisplay, surface->eglSurface, surface->eglSurface, surface->eglContext);
    if (!active) brls::Logger::error("WaylandVideoSurface: eglMakeCurrent failed: {:#x}", eglGetError());
}

WaylandVideoSurface::ContextGuard::~ContextGuard() {
    if (active) eglMakeCurrent(display, drawSurface, readSurface, context);
}

bool WaylandVideoSurface::isWaylandSession() { return glfwGetPlatform() == GLFW_PLATFORM_WAYLAND; }

void WaylandVideoSurface::requestTransparentWindow() {
    if (isWaylandSession()) glfwWindowHint(GLFW_TRANSPARENT_FRAMEBUFFER, GLFW_TRUE);
}

std::unique_ptr<WaylandVideoSurface> WaylandVideoSurface::create() {
    if (!isWaylandSession()) return nullptr;
    std::unique_ptr<WaylandVideoSurface> result(new WaylandVideoSurface());
    if (!result->init()) return nullptr;
    brls::Logger::info("WaylandVideoSurface: using {} bits per channel", result->depth);
    return result;
}

bool WaylandVideoSurface::init() {
    GLFWwindow* window = getWindow();
    if (!window || !glfwGetWindowAttrib(window, GLFW_TRANSPARENT_FRAMEBUFFER)) {
        brls::Logger::warning("WaylandVideoSurface: the window is not transparent");
        return false;
    }
    if (!bindGlobals()) {
        brls::Logger::info("WaylandVideoSurface: the compositor does not support HDR surfaces");
        return false;
    }
    if (!createSurface() || !createContext()) {
        brls::Logger::warning("WaylandVideoSurface: unable to create the surface, EGL error {:#x}", eglGetError());
        return false;
    }
    return true;
}

bool WaylandVideoSurface::bindGlobals() {
    display = glfwGetWaylandDisplay();
    // GLFW dispatches the default queue, so keep our events away from it
    queue = wl_display_create_queue(display);
    auto* wrapper = static_cast<wl_display*>(wl_proxy_create_wrapper(display));
    wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapper), queue);
    registry = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    wl_registry_add_listener(registry, Listeners::registry(), this);

    // The first roundtrip binds the globals, the second one receives their events
    if (wl_display_roundtrip_queue(display, queue) < 0 || wl_display_roundtrip_queue(display, queue) < 0) return false;
    return compositor && subcompositor && viewporter && colorManager && supportsHdr();
}

bool WaylandVideoSurface::createSurface() {
    wl_surface* parent = glfwGetWaylandWindow(getWindow());

    surface = wl_compositor_create_surface(compositor);
    wl_region* emptyRegion = wl_compositor_create_region(compositor);
    wl_surface_set_input_region(surface, emptyRegion);
    wl_region_destroy(emptyRegion);

    // Stays in synchronized mode: a video frame is applied with the UI frame drawn over it
    subsurface = wl_subcompositor_get_subsurface(subcompositor, surface, parent);
    wl_subsurface_place_below(subsurface, parent);
    viewport = wp_viewporter_get_viewport(viewporter, surface);
    colorSurface = wp_color_manager_v1_get_surface(colorManager, surface);

    feedback = wp_color_manager_v1_get_surface_feedback(colorManager, parent);
    wp_color_management_surface_feedback_v1_add_listener(feedback, Listeners::feedback(), this);
    queryPreferredDescription();
    return true;
}

bool WaylandVideoSurface::createContext() {
    eglDisplay = glfwGetEGLDisplay();
    if (eglDisplay == EGL_NO_DISPLAY || eglGetCurrentContext() == EGL_NO_CONTEXT) return false;

    const bool gles = eglQueryAPI() == EGL_OPENGL_ES_API;
    const EGLint renderable = gles ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_BIT;

    depth = 10;
    EGLConfig config = chooseConfig(eglDisplay, renderable, depth, EGL_COLOR_COMPONENT_TYPE_FIXED_EXT);
    if (!config) {
        depth = 16;
        config = chooseConfig(eglDisplay, renderable, depth, EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT);
    }
    if (!config) return false;

    std::vector<EGLint> contextAttribs = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, gles ? 0 : 2};
    if (!gles) {
        contextAttribs.push_back(EGL_CONTEXT_OPENGL_PROFILE_MASK);
        contextAttribs.push_back(EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT);
    }
    contextAttribs.push_back(EGL_NONE);
    eglContext = eglCreateContext(eglDisplay, config, EGL_NO_CONTEXT, contextAttribs.data());
    if (eglContext == EGL_NO_CONTEXT) return false;

    glfwGetFramebufferSize(getWindow(), &width, &height);
    eglWindow = wl_egl_window_create(surface, std::max(width, 1), std::max(height, 1));
    if (!eglWindow) return false;

    std::vector<EGLint> surfaceAttribs;
    if (hasExtension(eglDisplay, "EGL_EXT_present_opaque")) surfaceAttribs = {EGL_PRESENT_OPAQUE_EXT, EGL_TRUE};
    surfaceAttribs.push_back(EGL_NONE);
    eglSurface = eglCreateWindowSurface(
        eglDisplay, config, reinterpret_cast<EGLNativeWindowType>(eglWindow), surfaceAttribs.data());
    if (eglSurface == EGL_NO_SURFACE) return false;

    if (!eglMakeCurrent(eglDisplay, eglSurface, eglSurface, eglContext)) return false;
    // The window already paces the main loop, waiting here as well could block it
    eglSwapInterval(eglDisplay, 0);
    glfwMakeContextCurrent(getWindow());
    return true;
}

WaylandVideoSurface::~WaylandVideoSurface() {
    if (eglSurface) eglDestroySurface(eglDisplay, eglSurface);
    if (eglContext) eglDestroyContext(eglDisplay, eglContext);
    if (eglWindow) wl_egl_window_destroy(eglWindow);

    if (preferredDescription) wp_image_description_v1_destroy(preferredDescription);
    if (feedback) wp_color_management_surface_feedback_v1_destroy(feedback);
    if (colorSurface) wp_color_management_surface_v1_destroy(colorSurface);
    if (viewport) wp_viewport_destroy(viewport);
    if (subsurface) wl_subsurface_destroy(subsurface);
    if (surface) wl_surface_destroy(surface);

    if (colorManager) wp_color_manager_v1_destroy(colorManager);
    if (viewporter) wp_viewporter_destroy(viewporter);
    if (subcompositor) wl_subcompositor_destroy(subcompositor);
    if (compositor) wl_compositor_destroy(compositor);
    if (registry) wl_registry_destroy(registry);
    if (queue) wl_event_queue_destroy(queue);
}

void WaylandVideoSurface::resize() {
    int framebufferWidth, framebufferHeight, windowWidth, windowHeight;
    glfwGetFramebufferSize(getWindow(), &framebufferWidth, &framebufferHeight);
    glfwGetWindowSize(getWindow(), &windowWidth, &windowHeight);
    if (framebufferWidth <= 0 || framebufferHeight <= 0 || windowWidth <= 0 || windowHeight <= 0) return;

    if (framebufferWidth != width || framebufferHeight != height) {
        width = framebufferWidth;
        height = framebufferHeight;
        wl_egl_window_resize(eglWindow, width, height, 0, 0);
    }
    wp_viewport_set_destination(viewport, windowWidth, windowHeight);
}

void WaylandVideoSurface::present() {
    eglSwapBuffers(eglDisplay, eglSurface);
    visible = true;
}

void WaylandVideoSurface::hide() {
    if (!visible) return;
    wl_surface_attach(surface, nullptr, 0, 0);
    wl_surface_commit(surface);
    visible = false;
}

bool WaylandVideoSurface::dispatchEvents() {
    wl_display_dispatch_queue_pending(display, queue);
    return std::exchange(displayChanged, false);
}

void WaylandVideoSurface::queryPreferredDescription() {
    if (preferredDescription) wp_image_description_v1_destroy(preferredDescription);
    preferredDescription = wp_color_management_surface_feedback_v1_get_preferred_parametric(feedback);
    wp_image_description_v1_add_listener(preferredDescription, Listeners::preferredDescription(), this);
}

bool WaylandVideoSurface::setHdr(const HdrMetadata& metadata) {
    return applyDescription(&metadata) || applyDescription(nullptr);
}

void WaylandVideoSurface::setSdr() { wp_color_management_surface_v1_unset_image_description(colorSurface); }

bool WaylandVideoSurface::applyDescription(const HdrMetadata* metadata) {
    auto* creator = wp_color_manager_v1_create_parametric_creator(colorManager);
    wp_image_description_creator_params_v1_set_tf_named(creator, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
    wp_image_description_creator_params_v1_set_primaries_named(creator, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);

    if (metadata) {
        double minLuma = 0, maxLuma = PQ_MAX_LUMA;
        if (masteringMetadata) {
            // The protocol only carries whole cd/m² for the maximum
            const double max = std::round(metadata->maxLuma);
            if (max > metadata->minLuma && max <= PQ_MAX_LUMA) {
                minLuma = metadata->minLuma;
                maxLuma = max;
                wp_image_description_creator_params_v1_set_mastering_luminance(
                    creator, std::lround(minLuma * 10000), std::lround(maxLuma));
            }
            const auto& p = metadata->primaries;
            if (std::all_of(p.begin(), p.end(), [](double v) { return v > 0; })) {
                auto scale = [&p](size_t i) { return static_cast<int32_t>(std::lround(p[i] * 1000000)); };
                wp_image_description_creator_params_v1_set_mastering_display_primaries(
                    creator, scale(0), scale(1), scale(2), scale(3), scale(4), scale(5), scale(6), scale(7));
            }
        }

        // Version 1 of the protocol rejects light levels outside of the mastering range
        auto inRange = [minLuma, maxLuma](double luma) { return luma > minLuma && luma <= maxLuma; };
        const double maxCll = std::round(metadata->maxCll), maxFall = std::round(metadata->maxFall);
        const bool cllValid = inRange(maxCll);
        if (cllValid) wp_image_description_creator_params_v1_set_max_cll(creator, std::lround(maxCll));
        if (inRange(maxFall) && (!cllValid || maxFall <= maxCll))
            wp_image_description_creator_params_v1_set_max_fall(creator, std::lround(maxFall));
    }

    auto state = DescriptionState::Pending;
    wp_image_description_v1* description = wp_image_description_creator_params_v1_create(creator);
    wp_image_description_v1_add_listener(description, Listeners::videoDescription(), &state);
    while (state == DescriptionState::Pending) {
        if (wl_display_dispatch_queue(display, queue) < 0) break;
    }
    if (state == DescriptionState::Ready) {
        wp_color_management_surface_v1_set_image_description(
            colorSurface, description, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    }
    wp_image_description_v1_destroy(description);
    return state == DescriptionState::Ready;
}

#endif
