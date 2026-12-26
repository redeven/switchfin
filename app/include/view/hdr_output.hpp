#pragma once

#ifdef USE_HDR_OUTPUT

#include <array>
#include <functional>
#include <memory>

struct GLFWwindow;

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

/// Shows videos in HDR below the SDR user interface.
class HdrOutput {
public:
    /// Renders a video frame, depth is in bits per color channel
    using Render = std::function<void(int framebuffer, int width, int height, int depth)>;

    /// @return true if the windowing system can have an HDR output
    static bool isAvailable();

    /// @return nullptr if the window, the driver or the compositor lacks a requirement
    static std::unique_ptr<HdrOutput> create();

    virtual ~HdrOutput() = default;

    /// Run a task in the GL context that is current when the video is rendered.
    virtual void withContext(const std::function<void()>& task) { task(); }

    /// Must be called before the UI of the frame is drawn.
    /// @return false if the video has to be drawn into the window instead
    virtual bool drawVideo(const Render& render) = 0;

    /// Stop showing the video until the next drawVideo().
    virtual void hide() = 0;

    /// @return true if displayIsHdr() changed
    virtual bool pollDisplay() = 0;

    virtual bool displayIsHdr() const = 0;

    /// Tag the video as BT.2020 PQ.
    virtual bool setHdr(const HdrMetadata& metadata) = 0;

    virtual void setSdr() = 0;

protected:
    static GLFWwindow* getWindow();
    static bool hasEglExtension(void* display, const char* name);
};

#endif
