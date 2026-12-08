#pragma once

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_mouse.h>
#include <glm/glm.hpp>
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/ext/matrix_transform.hpp>

// wasd to move, space and left ctrl for up and down, left shift to go faster, c toggles mouse look
// this is the same for all samples
class FlyCamera {
public:
    struct Options {
        float yaw = -90.f;
        float pitch = -8.f;
        float speed = 4.f;
        float nearPlane = 0.1f;
        float farPlane = 100.f;
        bool reverseDepth = false;
    };
    FlyCamera(SDL_Window* window, const glm::vec3 position, const Options& options) :
        _window(window),
        _position(position),
        _yaw(options.yaw),
        _pitch(options.pitch),
        _speed(options.speed),
        _near(options.nearPlane),
        _far(options.farPlane),
        _reverseDepth(options.reverseDepth) {
        SDL_SetWindowRelativeMouseMode(_window, _mouseLook);
    }

    void handleEvent(const SDL_Event& e) {
        if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_C)
            SDL_SetWindowRelativeMouseMode(_window, _mouseLook = !_mouseLook);
        if (e.type == SDL_EVENT_MOUSE_MOTION && _mouseLook) {
            _yaw += e.motion.xrel * kMouseSensitivity;
            _pitch = glm::clamp(_pitch - e.motion.yrel * kMouseSensitivity, -89.f, 89.f);
        }
    }

    void updateMovement(const float deltaTime) {
        _forward = glm::normalize(glm::vec3(
            cos(glm::radians(_yaw)) * cos(glm::radians(_pitch)),
            sin(glm::radians(_pitch)),
            sin(glm::radians(_yaw)) * cos(glm::radians(_pitch))));
        const glm::vec3 right = glm::normalize(glm::cross(_forward, kUp));

        const bool* state = SDL_GetKeyboardState(nullptr);
        const float speed = (state[SDL_SCANCODE_LSHIFT] ? 3.f * _speed : _speed) * deltaTime;
        if (state[SDL_SCANCODE_W]) _position += _forward * speed;
        if (state[SDL_SCANCODE_S]) _position -= _forward * speed;
        if (state[SDL_SCANCODE_A]) _position -= right * speed;
        if (state[SDL_SCANCODE_D]) _position += right * speed;
        if (state[SDL_SCANCODE_SPACE]) _position += kUp * speed;
        if (state[SDL_SCANCODE_LCTRL]) _position -= kUp * speed;

        updateView();
    }
    void updateWindow(const float aspectRatio) {
        _aspectRatio = aspectRatio;
        updateProjection();
    }

    // for cascading shadowmaps!
    // the w component is always 1, irrelevant
    std::array<glm::vec4, 8> getFrustumCornersWorldSpace() const {
        const auto inv = glm::inverse(_projection * _view);
        std::array<glm::vec4, 8> outFrustumCorners{};
        int i = 0;
        for (unsigned int x = 0; x < 2; ++x) {
            for (unsigned int y = 0; y < 2; ++y) {
                for (unsigned int z = 0; z < 2; ++z) {
                    const glm::vec4 pt =
                        inv * glm::vec4(
                                  2.0f * static_cast<float>(x) - 1.0f,
                                  2.0f * static_cast<float>(y) - 1.0f,
                                  static_cast<float>(z),
                                  1.0f);
                    outFrustumCorners[i] = (pt / pt.w);
                    ++i;
                }
            }
        }
        return outFrustumCorners;
    }

    glm::vec3 position() const { return _position; }
    float nearPlane() const { return _near; }
    float farPlane() const { return _far; }
    bool mouseLook() const { return _mouseLook; }

    // dependent calls
    glm::mat4 view() const { return _view; }
    glm::mat4 projection() const { return _projection; }
private:
    void updateView() {
        _view = glm::lookAt(_position, _position + _forward, kUp);
    }
    void updateProjection() {
        _projection = glm::perspective(glm::radians(kFov), _aspectRatio, _reverseDepth ? _far : _near, _reverseDepth ? _near : _far);
    }


    static constexpr glm::vec3 kUp = { 0.f, 1.f, 0.f };
    static constexpr float kMouseSensitivity = 0.3f;
    static constexpr float kFov = 80.f;

    // just for events NOT for anything related to video
    SDL_Window* _window;

    glm::mat4 _projection{};
    glm::mat4 _view{};
    bool _reverseDepth = false;
    float _aspectRatio{};

    glm::vec3 _position;
    glm::vec3 _forward = { 0.f, 0.f, -1.f };
    float _yaw;
    float _pitch;
    float _speed;
    float _near;
    float _far;
    bool _mouseLook = false;
};
