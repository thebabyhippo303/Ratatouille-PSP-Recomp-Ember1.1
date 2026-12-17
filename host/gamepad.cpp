/* SDL3 is optional at runtime. Button assignments, the stick conversion
 * and per-field sampling use Eye of Providence's Nimbus PSP input engine. */
#include "gamepad.h"
#include <psp_input.hpp>
#include <dlfcn.h>
#include <new>

namespace psp = nimbus::sagas::psp;

struct SDL_Gamepad;
static constexpr uint32_t kInitGamepad = 0x2000;
struct OrGamepad {
  void* lib = nullptr;
  SDL_Gamepad* handle = nullptr;
  bool initialized = false;
  int scan = 0;
  psp::DesktopState desktop;
  psp::Engine engine;
  psp::Bindings bindings;

  bool (*InitSubSystem)(uint32_t) = nullptr;
  void (*QuitSubSystem)(uint32_t) = nullptr;
  void (*PumpEvents)() = nullptr;
  void (*SetGamepadEventsEnabled)(bool) = nullptr;
  void (*SetJoystickEventsEnabled)(bool) = nullptr;
  void (*UpdateGamepads)() = nullptr;
  uint32_t* (*GetGamepads)(int*) = nullptr;
  SDL_Gamepad* (*OpenGamepad)(uint32_t) = nullptr;
  const char* (*GetGamepadName)(SDL_Gamepad*) = nullptr;
  bool (*GamepadConnected)(SDL_Gamepad*) = nullptr;
  bool (*GetGamepadButton)(SDL_Gamepad*, int) = nullptr;
  int16_t (*GetGamepadAxis)(SDL_Gamepad*, int) = nullptr;
  void (*CloseGamepad)(SDL_Gamepad*) = nullptr;
  void (*free)(void*) = nullptr;

  bool init() {
    lib = dlopen("libSDL3.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return false;
#define BIND(fn) if (!(fn = reinterpret_cast<decltype(fn)>(dlsym(lib, "SDL_" #fn)))) return false
    BIND(InitSubSystem);
    BIND(QuitSubSystem);
    BIND(PumpEvents);
    BIND(SetGamepadEventsEnabled);
    BIND(SetJoystickEventsEnabled);
    BIND(UpdateGamepads);
    BIND(GetGamepads);
    BIND(OpenGamepad);
    BIND(GetGamepadName);
    BIND(GamepadConnected);
    BIND(GetGamepadButton);
    BIND(GetGamepadAxis);
    BIND(CloseGamepad);
    BIND(free);
#undef BIND
    initialized = InitSubSystem(kInitGamepad);
    if (!initialized) return false;
    SetGamepadEventsEnabled(false);
    SetJoystickEventsEnabled(false);
    // The upstream macro rows are for other games. Keep the PSP actions only.
    for (size_t i = 0; i < psp::kActions.size(); ++i)
      if (psp::kActions[i].macro >= 0) bindings.pad[i] = -1;
    return true;
  }

  void connect() {
    int n = 0;
    auto ids = GetGamepads(&n);
    if (ids) {
      for (int i = 0; i < n && !handle; ++i) handle = OpenGamepad(ids[i]);
      free(ids);
    }
    scan = 30;
  }

  ~OrGamepad() {
    if (handle) CloseGamepad(handle);
    if (initialized) QuitSubSystem(kInitGamepad);
    if (lib) dlclose(lib);
  }
};

extern "C" OrGamepad* or_pad_open() {
  auto* p = new (std::nothrow) OrGamepad;
  if (p && p->init()) return p;
  delete p;
  return nullptr;
}

extern "C" const char* or_pad_name(OrGamepad* p) {
  return (p && p->handle) ? p->GetGamepadName(p->handle) : nullptr;
}

extern "C" OrButtons or_pad_poll(OrGamepad* p, int focused) {
  if (!p) return {0, 128, 128};
  p->PumpEvents();
  p->UpdateGamepads();
  if (p->handle && !p->GamepadConnected(p->handle)) {
    p->CloseGamepad(p->handle);
    p->handle = nullptr;
    p->scan = 0;
  }
  if (!p->handle && --p->scan <= 0) p->connect();
  if (!focused || !p->handle) {
    p->desktop = {};
    p->engine.reset();
    return {0, 128, 128};
  }
  uint32_t down = 0;
  for (int i = 0; i < 15; ++i)
    if (p->GetGamepadButton(p->handle, i)) down |= 1u << i;
  int axes[6] = {};
  for (int i = 0; i < 6; ++i) axes[i] = p->GetGamepadAxis(p->handle, i);
  // Reject small amounts of drift while retaining fine aiming outside it.
  if (int64_t(axes[0])*axes[0] + int64_t(axes[1])*axes[1] < 4096*4096)
    axes[0] = axes[1] = 0;
  psp::desktop_feed(p->engine, p->desktop, down, axes, nullptr, p->bindings);
  const auto pad = p->engine.next_field();
  return {pad.buttons, pad.lx, pad.ly};
}

extern "C" void or_pad_close(OrGamepad* p) { delete p; }
