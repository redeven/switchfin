#pragma once

#ifdef USE_SDL3_GAMEPAD

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>
#include <borealis/platforms/glfw/glfw_input.hpp>
#include <array>
#include <deque>
#include <vector>

/// Gamepad input from SDL events, so that taps shorter than a frame are not lost
class SdlGamepadSource : public brls::GamepadSource {
public:
    /// Keeps the GLFW gamepad input if SDL cannot be initialized
    static void install();

    ~SdlGamepadSource() override;

    void beginFrame(bool focused) override;
    short getConnectedCount() override;
    void updateState(brls::ControllerState* state, int controller) override;

private:
    using Buttons = std::array<bool, brls::_BUTTON_MAX>;

    struct Pad {
        SDL_JoystickID id;
        SDL_Gamepad* handle;
        Buttons buttons{};
        std::array<float, brls::_AXES_MAX> axes{};
        Buttons changed{};
    };

    SdlGamepadSource();

    void queueEvents();
    /// Applies queued events until one would change the same button twice
    void applyFrameEvents();
    void applyAllEvents();

    bool applyEvent(const SDL_Event& event);
    bool applyButton(Pad& pad, brls::ControllerButton button, bool pressed);
    bool applyAxis(Pad& pad, SDL_GamepadAxis axis, float value);
    void connect(SDL_JoystickID id);
    void disconnect(SDL_JoystickID id);
    Pad* findPad(SDL_JoystickID id);
    void resetChanged();

    std::vector<Pad> pads;
    std::deque<SDL_Event> events;
    bool frameProcessed = false;
};

#endif
