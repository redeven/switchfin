#ifdef USE_GAMESCOPE_HDR

#include "view/gamescope_output.hpp"
#include <borealis/core/logger.hpp>
#include <borealis/core/video.hpp>
#include <glad/glad.h>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <wayland-client.h>
#include "gamescope-swapchain-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"

#define EGL_NO_X11
#include <EGL/egl.h>
#include <EGL/eglext.h>

#define GLFW_INCLUDE_NONE
#define GLFW_EXPOSE_NATIVE_X11
#include <GLFW/glfw3.h>
#include <GLFW/glfw3native.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>

namespace {

using namespace std::chrono_literals;

// Values of the Vulkan enumerations used by the protocol
constexpr uint32_t VK_FORMAT_A2R10G10B10 = 58;
constexpr uint32_t VK_FORMAT_A2B10G10R10 = 64;
constexpr uint32_t VK_COLOR_SPACE_HDR10 = 1000104008;
constexpr uint32_t VK_COMPOSITE_ALPHA_OPAQUE = 1;
constexpr uint32_t VK_SURFACE_TRANSFORM_IDENTITY = 1;
constexpr uint32_t VK_PRESENT_MODE_FIFO = 2;

constexpr int VIDEO_DEPTH = 10;
constexpr size_t BUFFER_COUNT = 4;
constexpr auto POLL_INTERVAL = 1s;
// Gamescope sends no frame events while the window is not visible
constexpr auto FRAME_TIMEOUT = 100ms;

// Reference white of ITU-R BT.2408 in cd/m²
constexpr float DEFAULT_UI_LUMA = 203;

constexpr std::array<double, 8> BT2020_PRIMARIES = {0.708, 0.292, 0.170, 0.797, 0.131, 0.046, 0.3127, 0.3290};

const char* VERTEX_SHADER = R"(
void main() {
    vec2 position = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(position * 2.0 - 1.0, 0.0, 1.0);
}
)";

const char* FRAGMENT_SHADER = R"(
uniform sampler2D video;
uniform sampler2D ui;
uniform float uiLuma;
out vec4 color;

const mat3 BT709_TO_BT2020 = mat3(
    0.627404, 0.069097, 0.016391,
    0.329283, 0.919540, 0.088013,
    0.043313, 0.011362, 0.895595);

vec3 srgbToLinear(vec3 value) {
    return mix(value / 12.92, pow((value + 0.055) / 1.055, vec3(2.4)), step(0.04045, value));
}

vec3 linearToPq(vec3 luma) {
    vec3 power = pow(luma / 10000.0, vec3(0.1593017578125));
    return pow((0.8359375 + 18.8515625 * power) / (1.0 + 18.6875 * power), vec3(78.84375));
}

void main() {
    // The first row of the buffer is the top of the image, for OpenGL it is the bottom
    ivec2 position = ivec2(gl_FragCoord.xy);
    position.y = textureSize(video, 0).y - 1 - position.y;

    vec3 result = texelFetch(video, position, 0).rgb;
    vec4 premultiplied = texelFetch(ui, position, 0);
    if (premultiplied.a > 0.0) {
        vec3 straight = clamp(premultiplied.rgb / premultiplied.a, 0.0, 1.0);
        vec3 pq = linearToPq(BT709_TO_BT2020 * srgbToLinear(straight) * uiLuma);
        result = mix(result, pq, premultiplied.a);
    }
    color = vec4(result, 1.0);
}
)";

template <typename T>
T* bind(wl_registry* registry, uint32_t name, const wl_interface& interface, uint32_t version) {
    return static_cast<T*>(wl_registry_bind(registry, name, &interface, version));
}

template <typename T>
void load(T& function, const char* name) {
    function = reinterpret_cast<T>(eglGetProcAddress(name));
}

GLuint createTexture(GLint internalFormat, GLenum type, int width, int height) {
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, internalFormat, width, height, 0, GL_RGBA, type, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindTexture(GL_TEXTURE_2D, 0);
    return texture;
}

GLuint createFramebuffer(GLuint texture) {
    GLuint framebuffer = 0;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    return framebuffer;
}

bool framebufferComplete() { return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE; }

GLuint compileShader(GLenum type, const char* source) {
    const char* header = eglQueryAPI() == EGL_OPENGL_ES_API
                             ? "#version 300 es\nprecision highp float;\nprecision highp int;\n"
                             : "#version 150 core\n";
    const char* sources[] = {header, source};
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 2, sources, nullptr);
    glCompileShader(shader);
    return shader;
}

}  // namespace

struct GamescopeOutput::Format {
    uint32_t drm;
    uint32_t vulkan;
};

struct GamescopeOutput::Buffer {
    gbm_bo* bo = nullptr;
    int fd = -1;
    wl_buffer* handle = nullptr;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint renderbuffer = 0;
    GLuint framebuffer = 0;
    bool busy = false;
};

struct GamescopeOutput::Egl {
    EGLDisplay display = EGL_NO_DISPLAY;
    PFNEGLQUERYDISPLAYATTRIBEXTPROC queryDisplayAttrib = nullptr;
    PFNEGLQUERYDEVICESTRINGEXTPROC queryDeviceString = nullptr;
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC queryDmaBufModifiers = nullptr;
    PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
    PFNEGLCREATESYNCKHRPROC createSync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroySync = nullptr;
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dupNativeFence = nullptr;
    void (*imageTargetRenderbufferStorage)(GLenum target, void* image) = nullptr;

    bool init() {
        if (eglGetCurrentContext() == EGL_NO_CONTEXT) return false;
        display = eglGetCurrentDisplay();
        if (!hasEglExtension(display, "EGL_EXT_image_dma_buf_import_modifiers")) return false;

        load(queryDisplayAttrib, "eglQueryDisplayAttribEXT");
        load(queryDeviceString, "eglQueryDeviceStringEXT");
        load(queryDmaBufModifiers, "eglQueryDmaBufModifiersEXT");
        load(createImage, "eglCreateImageKHR");
        load(destroyImage, "eglDestroyImageKHR");
        load(imageTargetRenderbufferStorage, "glEGLImageTargetRenderbufferStorageOES");
        if (hasEglExtension(display, "EGL_ANDROID_native_fence_sync")) {
            load(createSync, "eglCreateSyncKHR");
            load(destroySync, "eglDestroySyncKHR");
            load(dupNativeFence, "eglDupNativeFenceFDANDROID");
        }
        return queryDisplayAttrib && queryDeviceString && queryDmaBufModifiers && createImage && destroyImage &&
               imageTargetRenderbufferStorage;
    }

    std::vector<uint64_t> renderableModifiers(uint32_t drmFormat) const {
        EGLint count = 0;
        if (!queryDmaBufModifiers(display, drmFormat, 0, nullptr, nullptr, &count) || count <= 0) return {};
        std::vector<EGLuint64KHR> all(count);
        std::vector<EGLBoolean> externalOnly(count);
        queryDmaBufModifiers(display, drmFormat, count, all.data(), externalOnly.data(), &count);

        std::vector<uint64_t> result;
        for (EGLint i = 0; i < count; i++)
            if (!externalOnly[i]) result.push_back(all[i]);
        return result;
    }
};

struct GamescopeOutput::Listeners {
    static GamescopeOutput* self(void* data) { return static_cast<GamescopeOutput*>(data); }

    static const wl_registry_listener* registry() {
        static const wl_registry_listener listener = {
            [](void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version) {
                auto* s = self(data);
                if (!std::strcmp(interface, wl_compositor_interface.name) && version >= 4) {
                    s->compositor = bind<wl_compositor>(registry, name, wl_compositor_interface, 4);
                } else if (!std::strcmp(interface, zwp_linux_dmabuf_v1_interface.name) && version >= 3) {
                    // Version 4 replaces the modifier events with a more complex mechanism
                    s->dmabuf = bind<zwp_linux_dmabuf_v1>(registry, name, zwp_linux_dmabuf_v1_interface, 3);
                    zwp_linux_dmabuf_v1_add_listener(s->dmabuf, dmabuf(), s);
                } else if (!std::strcmp(interface, gamescope_swapchain_factory_v2_interface.name)) {
                    s->swapchainFactory = bind<gamescope_swapchain_factory_v2>(
                        registry, name, gamescope_swapchain_factory_v2_interface, 1);
                }
            },
            [](void*, wl_registry*, uint32_t) {},
        };
        return &listener;
    }

    static const zwp_linux_dmabuf_v1_listener* dmabuf() {
        static const zwp_linux_dmabuf_v1_listener listener = {
            [](void*, zwp_linux_dmabuf_v1*, uint32_t) {},
            [](void* data, zwp_linux_dmabuf_v1*, uint32_t format, uint32_t high, uint32_t low) {
                self(data)->compositorModifiers[format].push_back(uint64_t(high) << 32 | low);
            },
        };
        return &listener;
    }

    static const wl_buffer_listener* buffer() {
        static const wl_buffer_listener listener = {
            [](void* data, wl_buffer*) { static_cast<Buffer*>(data)->busy = false; },
        };
        return &listener;
    }

    static const wl_callback_listener* frame() {
        static const wl_callback_listener listener = {
            [](void* data, wl_callback* callback, uint32_t) {
                self(data)->frameCallback = nullptr;
                wl_callback_destroy(callback);
            },
        };
        return &listener;
    }

    static const gamescope_swapchain_listener* swapchain() {
        static const gamescope_swapchain_listener listener = [] {
            gamescope_swapchain_listener l{};
            l.past_present_timing = [](void*, gamescope_swapchain*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                        uint32_t, uint32_t, uint32_t, uint32_t) {};
            l.refresh_cycle = [](void*, gamescope_swapchain*, uint32_t, uint32_t) {};
            l.retired = [](void* data, gamescope_swapchain*) { self(data)->retired = true; };
            return l;
        }();
        return &listener;
    }
};

bool GamescopeOutput::isGamescopeSession() {
    return std::getenv("GAMESCOPE_WAYLAND_DISPLAY") && glfwGetPlatform() == GLFW_PLATFORM_X11;
}

GamescopeOutput::GamescopeOutput() : egl(new Egl()) {}

std::unique_ptr<GamescopeOutput> GamescopeOutput::create() {
    if (!isGamescopeSession()) return nullptr;
    std::unique_ptr<GamescopeOutput> result(new GamescopeOutput());
    if (!result->init()) return nullptr;
    brls::Logger::info("GamescopeOutput: ready, display is {}", result->displayHdr ? "HDR" : "SDR");
    return result;
}

bool GamescopeOutput::init() {
    if (!getWindow() || !egl->init()) {
        brls::Logger::warning("GamescopeOutput: the window has no EGL context with dma-buf support");
        return false;
    }
    if (!bindGlobals()) {
        brls::Logger::warning("GamescopeOutput: gamescope does not support HDR swapchains");
        return false;
    }
    if (!openDevice() || !chooseFormat()) {
        brls::Logger::warning("GamescopeOutput: no 10-bit buffer format in common with gamescope");
        return false;
    }
    if (!createProgram()) return false;

    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &windowFramebuffer);
    frameSubscription = brls::Application::getRunLoopEvent()->subscribe([this]() { this->present(); });
    subscribed = true;
    pollDisplay();
    return true;
}

bool GamescopeOutput::bindGlobals() {
    display = wl_display_connect(std::getenv("GAMESCOPE_WAYLAND_DISPLAY"));
    if (!display) return false;
    registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, Listeners::registry(), this);

    // The first roundtrip binds the globals, the second one receives their events
    if (wl_display_roundtrip(display) < 0 || wl_display_roundtrip(display) < 0) return false;
    return compositor && dmabuf && swapchainFactory;
}

bool GamescopeOutput::openDevice() {
    EGLAttrib eglDevice = 0;
    if (!egl->queryDisplayAttrib(egl->display, EGL_DEVICE_EXT, &eglDevice)) return false;
    const char* path =
        egl->queryDeviceString(reinterpret_cast<EGLDeviceEXT>(eglDevice), EGL_DRM_RENDER_NODE_FILE_EXT);
    if (!path) return false;
    deviceFd = open(path, O_RDWR | O_CLOEXEC);
    if (deviceFd < 0) return false;
    device = gbm_create_device(deviceFd);
    return device != nullptr;
}

bool GamescopeOutput::chooseFormat() {
    static const Format formats[] = {
        {DRM_FORMAT_XBGR2101010, VK_FORMAT_A2B10G10R10},
        {DRM_FORMAT_XRGB2101010, VK_FORMAT_A2R10G10B10},
    };
    for (const Format& candidate : formats) {
        const auto& supported = compositorModifiers[candidate.drm];
        modifiers = egl->renderableModifiers(candidate.drm);
        modifiers.erase(std::remove_if(modifiers.begin(), modifiers.end(),
                            [&supported](uint64_t modifier) {
                                return modifier == DRM_FORMAT_MOD_INVALID ||
                                       std::find(supported.begin(), supported.end(), modifier) == supported.end();
                            }),
            modifiers.end());
        if (modifiers.empty()) continue;
        format = &candidate;
        return true;
    }
    return false;
}

bool GamescopeOutput::createProgram() {
    const GLuint vertex = compileShader(GL_VERTEX_SHADER, VERTEX_SHADER);
    const GLuint fragment = compileShader(GL_FRAGMENT_SHADER, FRAGMENT_SHADER);
    program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);

    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[1024] = {};
        glGetProgramInfoLog(program, sizeof(log), nullptr, log);
        brls::Logger::error("GamescopeOutput: unable to link the shader: {}", log);
        return false;
    }

    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "video"), 0);
    glUniform1i(glGetUniformLocation(program, "ui"), 1);
    uiLumaUniform = glGetUniformLocation(program, "uiLuma");
    glUseProgram(0);
    glGenVertexArrays(1, &vertexArray);
    return true;
}

GamescopeOutput::~GamescopeOutput() {
    if (subscribed) brls::Application::getRunLoopEvent()->unsubscribe(frameSubscription);
    hide();
    destroyBuffers();
    if (vertexArray) glDeleteVertexArrays(1, &vertexArray);
    if (program) glDeleteProgram(program);

    if (device) gbm_device_destroy(device);
    if (deviceFd >= 0) close(deviceFd);

    if (swapchainFactory) gamescope_swapchain_factory_v2_destroy(swapchainFactory);
    if (dmabuf) zwp_linux_dmabuf_v1_destroy(dmabuf);
    if (compositor) wl_compositor_destroy(compositor);
    if (registry) wl_registry_destroy(registry);
    if (display) wl_display_disconnect(display);
}

bool GamescopeOutput::resize() {
    int newWidth, newHeight;
    glfwGetFramebufferSize(getWindow(), &newWidth, &newHeight);
    if (newWidth <= 0 || newHeight <= 0) return false;
    if (newWidth == width && newHeight == height) return true;

    destroyBuffers();
    width = newWidth;
    height = newHeight;

    videoTexture = createTexture(GL_RGB10_A2, GL_UNSIGNED_INT_2_10_10_10_REV, width, height);
    videoFramebuffer = createFramebuffer(videoTexture);
    bool complete = framebufferComplete();

    uiTexture = createTexture(GL_RGBA8, GL_UNSIGNED_BYTE, width, height);
    uiFramebuffer = createFramebuffer(uiTexture);
    glGenRenderbuffers(1, &uiStencil);
    glBindRenderbuffer(GL_RENDERBUFFER, uiStencil);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, uiStencil);
    complete = framebufferComplete() && complete;

    // The release events point to the elements, so the vector must not grow later
    buffers.resize(BUFFER_COUNT);
    for (Buffer& buffer : buffers) complete = complete && createBuffer(buffer);

    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, windowFramebuffer);
    if (!complete) {
        brls::Logger::error(
            "GamescopeOutput: unable to create {}x{} buffers, EGL error {:#x}", width, height, eglGetError());
        destroyBuffers();
        failed = true;
    }
    return complete;
}

bool GamescopeOutput::createBuffer(Buffer& buffer) {
    buffer.bo = gbm_bo_create_with_modifiers2(
        device, width, height, format->drm, modifiers.data(), modifiers.size(), GBM_BO_USE_RENDERING);
    if (!buffer.bo) return false;
    buffer.fd = gbm_bo_get_fd(buffer.bo);
    if (buffer.fd < 0) return false;

    struct PlaneAttributes {
        EGLint fd, offset, pitch, modifierLow, modifierHigh;
    };
    static const PlaneAttributes planeAttributes[] = {
        {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE0_PITCH_EXT,
            EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
        {EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
            EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
        {EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT,
            EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT},
        {EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT,
            EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT},
    };

    const uint64_t modifier = gbm_bo_get_modifier(buffer.bo);
    const auto modifierHigh = static_cast<uint32_t>(modifier >> 32);
    const auto modifierLow = static_cast<uint32_t>(modifier);
    std::vector<EGLint> attributes = {EGL_WIDTH, width, EGL_HEIGHT, height, EGL_LINUX_DRM_FOURCC_EXT,
        static_cast<EGLint>(format->drm)};

    auto* params = zwp_linux_dmabuf_v1_create_params(dmabuf);
    const int planes = std::min(gbm_bo_get_plane_count(buffer.bo), 4);
    for (int i = 0; i < planes; i++) {
        const uint32_t offset = gbm_bo_get_offset(buffer.bo, i);
        const uint32_t stride = gbm_bo_get_stride_for_plane(buffer.bo, i);
        // All planes of a single-plane color format live in the same dma-buf
        zwp_linux_buffer_params_v1_add(params, buffer.fd, i, offset, stride, modifierHigh, modifierLow);
        const PlaneAttributes& names = planeAttributes[i];
        attributes.insert(attributes.end(),
            {names.fd, buffer.fd, names.offset, static_cast<EGLint>(offset), names.pitch, static_cast<EGLint>(stride),
                names.modifierLow, static_cast<EGLint>(modifierLow), names.modifierHigh,
                static_cast<EGLint>(modifierHigh)});
    }
    attributes.push_back(EGL_NONE);

    buffer.handle = zwp_linux_buffer_params_v1_create_immed(params, width, height, format->drm, 0);
    zwp_linux_buffer_params_v1_destroy(params);
    wl_buffer_add_listener(buffer.handle, Listeners::buffer(), &buffer);

    buffer.image =
        egl->createImage(egl->display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.data());
    if (buffer.image == EGL_NO_IMAGE_KHR) return false;

    glGenRenderbuffers(1, &buffer.renderbuffer);
    glBindRenderbuffer(GL_RENDERBUFFER, buffer.renderbuffer);
    egl->imageTargetRenderbufferStorage(GL_RENDERBUFFER, buffer.image);
    glGenFramebuffers(1, &buffer.framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, buffer.framebuffer);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, buffer.renderbuffer);
    return framebufferComplete();
}

void GamescopeOutput::destroyBuffers() {
    for (Buffer& buffer : buffers) {
        if (buffer.framebuffer) glDeleteFramebuffers(1, &buffer.framebuffer);
        if (buffer.renderbuffer) glDeleteRenderbuffers(1, &buffer.renderbuffer);
        if (buffer.image != EGL_NO_IMAGE_KHR) egl->destroyImage(egl->display, buffer.image);
        if (buffer.handle) wl_buffer_destroy(buffer.handle);
        if (buffer.fd >= 0) close(buffer.fd);
        if (buffer.bo) gbm_bo_destroy(buffer.bo);
    }
    buffers.clear();

    const GLuint framebuffers[] = {videoFramebuffer, uiFramebuffer};
    const GLuint textures[] = {videoTexture, uiTexture};
    glDeleteFramebuffers(2, framebuffers);
    glDeleteTextures(2, textures);
    glDeleteRenderbuffers(1, &uiStencil);
    videoFramebuffer = uiFramebuffer = videoTexture = uiTexture = uiStencil = 0;
    width = height = 0;
}

void GamescopeOutput::show() {
    retired = false;
    surface = wl_compositor_create_surface(compositor);
    swapchain = gamescope_swapchain_factory_v2_create_swapchain(swapchainFactory, surface);
    gamescope_swapchain_add_listener(swapchain, Listeners::swapchain(), this);
    describeContent();

    // Frames are paced by the events of the new surface instead
    glfwSwapInterval(0);
    // The window stays visible until the first HDR frame arrives
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
}

void GamescopeOutput::describeContent() {
    gamescope_swapchain_swapchain_feedback(swapchain, BUFFER_COUNT, format->vulkan, VK_COLOR_SPACE_HDR10,
        VK_COMPOSITE_ALPHA_OPAQUE, VK_SURFACE_TRANSFORM_IDENTITY, 1, "Switchfin");

    // Gamescope rejects metadata without light levels
    if (metadata.maxCll < 1 || metadata.maxFall < 1) return;
    const auto& given = metadata.primaries;
    const bool valid = std::all_of(given.begin(), given.end(), [](double v) { return v > 0; });
    const auto& p = valid ? given : BT2020_PRIMARIES;
    auto scale = [](double value, double factor) {
        return static_cast<uint32_t>(std::lround(std::clamp(value * factor, 0.0, 65535.0)));
    };
    auto chroma = [&p, &scale](size_t i) { return scale(p[i], 50000); };
    gamescope_swapchain_set_hdr_metadata(swapchain, chroma(0), chroma(1), chroma(2), chroma(3), chroma(4), chroma(5),
        chroma(6), chroma(7), scale(metadata.maxLuma, 1), scale(metadata.minLuma, 10000), scale(metadata.maxCll, 1),
        scale(metadata.maxFall, 1));
}

void GamescopeOutput::hide() {
    if (frameDrawn) {
        glBindFramebuffer(GL_FRAMEBUFFER, windowFramebuffer);
        frameDrawn = false;
    }
    if (!swapchain) return;

    if (frameCallback) wl_callback_destroy(frameCallback);
    gamescope_swapchain_destroy(swapchain);
    wl_surface_destroy(surface);
    frameCallback = nullptr;
    swapchain = nullptr;
    surface = nullptr;
    // Gamescope drops window frames that arrive before this is processed. It keeps
    // showing the last HDR frame until the next window frame.
    wl_display_roundtrip(display);
    glfwSwapInterval(brls::VideoContext::swapInterval);
}

bool GamescopeOutput::drawVideo(const Render& render) {
    if (!hdr || failed || !resize()) return false;
    if (!swapchain) show();

    render(videoFramebuffer, width, height, VIDEO_DEPTH);

    // borealis draws the UI into the bound framebuffer at the end of the frame
    glBindFramebuffer(GL_FRAMEBUFFER, uiFramebuffer);
    glViewport(0, 0, width, height);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    frameDrawn = true;
    return true;
}

void GamescopeOutput::present() {
    if (!frameDrawn || retired) {
        hide();
        return;
    }
    frameDrawn = false;

    waitFor([this]() { return !frameCallback; }, FRAME_TIMEOUT);
    auto buffer = buffers.end();
    const bool available = waitFor(
        [this, &buffer]() {
            buffer = std::find_if(buffers.begin(), buffers.end(), [](const Buffer& b) { return !b.busy; });
            return buffer != buffers.end();
        },
        FRAME_TIMEOUT);
    if (available) {
        compose(*buffer);
        synchronize(*buffer);

        gamescope_swapchain_override_window_content(
            swapchain, serverId, static_cast<uint32_t>(glfwGetX11Window(getWindow())));
        gamescope_swapchain_set_present_mode(swapchain, VK_PRESENT_MODE_FIFO);
        if (!frameCallback) {
            frameCallback = wl_surface_frame(surface);
            wl_callback_add_listener(frameCallback, Listeners::frame(), this);
        }
        wl_surface_attach(surface, buffer->handle, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, width, height);
        wl_surface_commit(surface);
        wl_display_flush(display);
        buffer->busy = true;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, windowFramebuffer);
}

void GamescopeOutput::compose(const Buffer& buffer) {
    glBindFramebuffer(GL_FRAMEBUFFER, buffer.framebuffer);
    glViewport(0, 0, width, height);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    glUseProgram(program);
    glUniform1f(uiLumaUniform, uiLuma);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, uiTexture);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, videoTexture);
    glBindVertexArray(vertexArray);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    glUseProgram(0);
}

void GamescopeOutput::synchronize(const Buffer& buffer) {
    dma_buf_import_sync_file request{};
    request.flags = DMA_BUF_SYNC_WRITE;
    request.fd = -1;
    if (egl->createSync && egl->destroySync && egl->dupNativeFence) {
        EGLSyncKHR sync = egl->createSync(egl->display, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
        // The fence only gets a file descriptor once it was flushed
        glFlush();
        if (sync != EGL_NO_SYNC_KHR) {
            request.fd = egl->dupNativeFence(egl->display, sync);
            egl->destroySync(egl->display, sync);
        }
    }

    const bool attached = request.fd >= 0 && ioctl(buffer.fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &request) == 0;
    if (request.fd >= 0) close(request.fd);
    if (!attached) glFinish();
}

bool GamescopeOutput::setHdr(const HdrMetadata& value) {
    if (failed || !resize()) return false;
    metadata = value;
    hdr = true;
    if (swapchain) describeContent();
    return true;
}

void GamescopeOutput::setSdr() {
    hdr = false;
    hide();
}

bool GamescopeOutput::pollDisplay() {
    waitFor([]() { return true; }, 0ms);
    if (!failed && wl_display_get_error(display)) {
        brls::Logger::error("GamescopeOutput: lost the connection: {}", std::strerror(wl_display_get_error(display)));
        failed = true;
    }

    const auto now = std::chrono::steady_clock::now();
    const bool justFailed = failed && displayHdr;
    if (!justFailed && now - lastPoll < POLL_INTERVAL) return false;
    lastPoll = now;

    const auto server = readRootProperty("GAMESCOPE_XWAYLAND_SERVER_ID");
    serverId = server.value_or(0);

    // The property holds the bits of a float
    const uint32_t lumaBits = readRootProperty("GAMESCOPE_SDR_ON_HDR_CONTENT_BRIGHTNESS").value_or(0);
    std::memcpy(&uiLuma, &lumaBits, sizeof(uiLuma));
    if (!std::isfinite(uiLuma) || uiLuma <= 0) uiLuma = DEFAULT_UI_LUMA;

    const bool active = !failed && server && readRootProperty("GAMESCOPE_HDR_OUTPUT_FEEDBACK").value_or(0);
    return std::exchange(displayHdr, active) != active;
}

bool GamescopeOutput::waitFor(const std::function<bool()>& condition, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        while (wl_display_prepare_read(display) != 0) {
            if (wl_display_dispatch_pending(display) < 0) return false;
        }
        const bool done = condition();
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        wl_display_flush(display);

        pollfd events{wl_display_get_fd(display), POLLIN, 0};
        const int count = poll(&events, 1, done ? 0 : std::max<int>(remaining.count(), 0));
        if (count <= 0) {
            wl_display_cancel_read(display);
            if (count < 0 && errno == EINTR) continue;
            return done;
        }
        if (wl_display_read_events(display) < 0 || wl_display_dispatch_pending(display) < 0) return false;
    }
}

std::optional<uint32_t> GamescopeOutput::readRootProperty(const char* name) const {
    Display* x11 = glfwGetX11Display();
    const Atom property = XInternAtom(x11, name, True);
    if (property == None) return std::nullopt;

    Atom type = None;
    int itemFormat = 0;
    unsigned long count = 0, remaining = 0;
    unsigned char* data = nullptr;
    const int status = XGetWindowProperty(x11, DefaultRootWindow(x11), property, 0, 1, False, XA_CARDINAL, &type,
        &itemFormat, &count, &remaining, &data);

    std::optional<uint32_t> result;
    // Xlib returns 32-bit items as long
    if (status == Success && type == XA_CARDINAL && itemFormat == 32 && count == 1)
        result = static_cast<uint32_t>(*reinterpret_cast<unsigned long*>(data));
    if (data) XFree(data);
    return result;
}

#endif
