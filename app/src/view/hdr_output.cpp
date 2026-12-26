#ifdef USE_HDR_OUTPUT

#include "view/hdr_output.hpp"
#include "view/gamescope_output.hpp"
#include "view/wayland_video_surface.hpp"
#include <borealis/core/application.hpp>
#include <borealis/platforms/glfw/glfw_video.hpp>
#include <string>

#define EGL_NO_X11
#include <EGL/egl.h>

bool HdrOutput::isAvailable() {
#ifdef USE_GAMESCOPE_HDR
    if (GamescopeOutput::isGamescopeSession()) return true;
#endif
    return WaylandVideoSurface::isWaylandSession();
}

std::unique_ptr<HdrOutput> HdrOutput::create() {
#ifdef USE_GAMESCOPE_HDR
    if (GamescopeOutput::isGamescopeSession()) return GamescopeOutput::create();
#endif
    return WaylandVideoSurface::create();
}

GLFWwindow* HdrOutput::getWindow() {
    auto* context = dynamic_cast<brls::GLFWVideoContext*>(brls::Application::getPlatform()->getVideoContext());
    return context ? context->getGLFWWindow() : nullptr;
}

bool HdrOutput::hasEglExtension(void* display, const char* name) {
    const char* extensions = eglQueryString(display, EGL_EXTENSIONS);
    if (!extensions) return false;
    return fmt::format(" {} ", extensions).find(fmt::format(" {} ", name)) != std::string::npos;
}

#endif
