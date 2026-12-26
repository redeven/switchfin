#ifdef USE_SDL3_GAMEPAD

#include "utils/sdl_gamepad.hpp"
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_init.h>
#include <borealis/core/application.hpp>
#include <borealis/core/logger.hpp>
#include <borealis/platforms/desktop/desktop_platform.hpp>
#include <algorithm>
#include <cstdlib>
#include <filesystem>

static constexpr float TRIGGER_THRESHOLD = 0.1f;
static constexpr float STICK_THRESHOLD = 0.5f;

static brls::ControllerButton mapButton(Uint8 button) {
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH:
        return brls::BUTTON_A;
    case SDL_GAMEPAD_BUTTON_EAST:
        return brls::BUTTON_B;
    case SDL_GAMEPAD_BUTTON_WEST:
        return brls::BUTTON_X;
    case SDL_GAMEPAD_BUTTON_NORTH:
        return brls::BUTTON_Y;
    case SDL_GAMEPAD_BUTTON_BACK:
        return brls::BUTTON_BACK;
    case SDL_GAMEPAD_BUTTON_GUIDE:
        return brls::BUTTON_GUIDE;
    case SDL_GAMEPAD_BUTTON_START:
        return brls::BUTTON_START;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK:
        return brls::BUTTON_LSB;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK:
        return brls::BUTTON_RSB;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER:
        return brls::BUTTON_LB;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER:
        return brls::BUTTON_RB;
    case SDL_GAMEPAD_BUTTON_DPAD_UP:
        return brls::BUTTON_UP;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN:
        return brls::BUTTON_DOWN;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT:
        return brls::BUTTON_LEFT;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:
        return brls::BUTTON_RIGHT;
    default:
        return brls::_BUTTON_MAX;
    }
}

static float normalizeAxis(SDL_GamepadAxis axis, Sint16 value) {
    const float normalized = std::max(value / 32767.0f, -1.0f);
    // Borealis expects the GLFW range, where a released trigger is -1
    const bool isTrigger = axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
    return isTrigger ? normalized * 2.0f - 1.0f : normalized;
}

void SdlGamepadSource::install() {
    auto* input = dynamic_cast<brls::GLFWInputManager*>(brls::Application::getPlatform()->getInputManager());
    if (!input) return;

    // SDL would otherwise turn SIGINT and SIGTERM into events that nobody handles
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    // The HIDAPI drivers would compete with Steam for the controller of the Steam Deck
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    // Outside of Steam, SDL hides the only gamepad that Steam Input exposes. It reads this from the environment only
    setenv("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD", "1", 0);

    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        brls::Logger::error("sdl: gamepad init failed, using GLFW: {}", SDL_GetError());
        return;
    }
    input->setGamepadSource(std::unique_ptr<SdlGamepadSource>(new SdlGamepadSource()));
}

SdlGamepadSource::SdlGamepadSource() {
    const std::string& mappings = brls::DesktopPlatform::GAMEPAD_DB;
    std::error_code ec;
    if (std::filesystem::exists(mappings, ec) && SDL_AddGamepadMappingsFromFile(mappings.c_str()) < 0)
        brls::Logger::warning("sdl: cannot load {}: {}", mappings, SDL_GetError());

    brls::Application::getRunLoopEvent()->subscribe([this]() {
        // Drop taps made while the input is blocked, so that they do not fire later
        if (!this->frameProcessed) this->applyAllEvents();
        this->frameProcessed = false;
    });
}

SdlGamepadSource::~SdlGamepadSource() {
    for (auto& pad : this->pads) SDL_CloseGamepad(pad.handle);
    SDL_Quit();
}

void SdlGamepadSource::beginFrame(bool focused) {
    this->frameProcessed = true;
    if (focused)
        this->applyFrameEvents();
    else
        this->applyAllEvents();
}

short SdlGamepadSource::getConnectedCount() { return static_cast<short>(this->pads.size()); }

void SdlGamepadSource::updateState(brls::ControllerState* state, int controller) {
    if (controller < 0 || controller >= static_cast<int>(this->pads.size())) return;

    const Pad& pad = this->pads[controller];
    std::copy(pad.buttons.begin(), pad.buttons.end(), state->buttons);
    std::copy(pad.axes.begin(), pad.axes.end(), state->axes);

    const auto& axes = pad.axes;
    state->buttons[brls::BUTTON_NAV_UP] = pad.buttons[brls::BUTTON_UP] || axes[brls::LEFT_Y] < -STICK_THRESHOLD ||
                                          axes[brls::RIGHT_Y] < -STICK_THRESHOLD;
    state->buttons[brls::BUTTON_NAV_RIGHT] = pad.buttons[brls::BUTTON_RIGHT] || axes[brls::LEFT_X] > STICK_THRESHOLD ||
                                             axes[brls::RIGHT_X] > STICK_THRESHOLD;
    state->buttons[brls::BUTTON_NAV_DOWN] = pad.buttons[brls::BUTTON_DOWN] || axes[brls::LEFT_Y] > STICK_THRESHOLD ||
                                            axes[brls::RIGHT_Y] > STICK_THRESHOLD;
    state->buttons[brls::BUTTON_NAV_LEFT] = pad.buttons[brls::BUTTON_LEFT] || axes[brls::LEFT_X] < -STICK_THRESHOLD ||
                                            axes[brls::RIGHT_X] < -STICK_THRESHOLD;
}

void SdlGamepadSource::queueEvents() {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        switch (event.type) {
        case SDL_EVENT_GAMEPAD_ADDED:
            // Events of a gamepad only arrive once it is open
            this->connect(event.gdevice.which);
            break;
        case SDL_EVENT_GAMEPAD_REMOVED:
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            this->events.push_back(event);
            break;
        default:
            break;
        }
    }
}

void SdlGamepadSource::applyFrameEvents() {
    this->queueEvents();
    this->resetChanged();
    while (!this->events.empty() && this->applyEvent(this->events.front())) this->events.pop_front();
}

void SdlGamepadSource::applyAllEvents() {
    this->queueEvents();
    for (auto& event : this->events) {
        this->resetChanged();
        this->applyEvent(event);
    }
    this->events.clear();
}

bool SdlGamepadSource::applyEvent(const SDL_Event& event) {
    if (event.type == SDL_EVENT_GAMEPAD_REMOVED) {
        this->disconnect(event.gdevice.which);
        return true;
    }

    if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
        Pad* pad = this->findPad(event.gaxis.which);
        if (!pad) return true;
        const auto axis = static_cast<SDL_GamepadAxis>(event.gaxis.axis);
        return this->applyAxis(*pad, axis, normalizeAxis(axis, event.gaxis.value));
    }

    Pad* pad = this->findPad(event.gbutton.which);
    const auto button = mapButton(event.gbutton.button);
    if (!pad || button == brls::_BUTTON_MAX) return true;
    return this->applyButton(*pad, button, event.gbutton.down);
}

bool SdlGamepadSource::applyButton(Pad& pad, brls::ControllerButton button, bool pressed) {
    if (pad.buttons[button] == pressed) return true;
    if (pad.changed[button]) return false;
    pad.buttons[button] = pressed;
    pad.changed[button] = true;
    return true;
}

bool SdlGamepadSource::applyAxis(Pad& pad, SDL_GamepadAxis axis, float value) {
    switch (axis) {
    case SDL_GAMEPAD_AXIS_LEFTX:
        pad.axes[brls::LEFT_X] = value;
        return true;
    case SDL_GAMEPAD_AXIS_LEFTY:
        pad.axes[brls::LEFT_Y] = value;
        return true;
    case SDL_GAMEPAD_AXIS_RIGHTX:
        pad.axes[brls::RIGHT_X] = value;
        return true;
    case SDL_GAMEPAD_AXIS_RIGHTY:
        pad.axes[brls::RIGHT_Y] = value;
        return true;
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER:
        if (!this->applyButton(pad, brls::BUTTON_LT, value > TRIGGER_THRESHOLD)) return false;
        pad.axes[brls::LEFT_Z] = value;
        return true;
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER:
        if (!this->applyButton(pad, brls::BUTTON_RT, value > TRIGGER_THRESHOLD)) return false;
        pad.axes[brls::RIGHT_Z] = value;
        return true;
    default:
        return true;
    }
}

void SdlGamepadSource::connect(SDL_JoystickID id) {
    SDL_Gamepad* handle = SDL_OpenGamepad(id);
    if (!handle) {
        brls::Logger::error("sdl: cannot open gamepad {}: {}", id, SDL_GetError());
        return;
    }
    const char* name = SDL_GetGamepadName(handle);
    brls::Logger::info("sdl: gamepad {} connected: \"{}\"", id, name ? name : "");

    Pad pad{id, handle};
    pad.axes[brls::LEFT_Z] = -1.0f;
    pad.axes[brls::RIGHT_Z] = -1.0f;
    this->pads.push_back(pad);
}

void SdlGamepadSource::disconnect(SDL_JoystickID id) {
    Pad* pad = this->findPad(id);
    if (!pad) return;
    brls::Logger::info("sdl: gamepad {} disconnected", id);
    SDL_CloseGamepad(pad->handle);
    this->pads.erase(this->pads.begin() + (pad - this->pads.data()));
}

SdlGamepadSource::Pad* SdlGamepadSource::findPad(SDL_JoystickID id) {
    auto it = std::find_if(this->pads.begin(), this->pads.end(), [id](const Pad& pad) { return pad.id == id; });
    return it == this->pads.end() ? nullptr : &*it;
}

void SdlGamepadSource::resetChanged() {
    for (auto& pad : this->pads) pad.changed.fill(false);
}

#endif
