// The Wheelkit runtime's loader and call sites (wheelkit_host.h). Wheelkit's fork; not part of upstream Pinyon Shift.
#include "wheelkit/wheelkit_host.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>

#include <rex/cvar.h>
#include <rex/graphics/wk_three_views.h>
#include <rex/input/device_assignment.h>
#include <rex/input/input.h>
#include <rex/input/input_driver.h>
#include <rex/input/xinputd_ffb.h>
#include <rex/ui/presenter.h>
#include <rex/ui/ui_drawer.h>
#include <rex/ui/vulkan/device.h>
#include <rex/ui/vulkan/instance.h>
#include <rex/ui/vulkan/presenter.h>
#include <rex/ui/window.h>

#include "proxy/dbce_proxy_side_black.hpp"   // the runtime's black side screens (header only)
#include "telemetry/forza_dash.h"
#include "wheelkit.h"

namespace pinyon_shift::wheelkit {

namespace {

#define X(ret, name, args) ret(WK_CALL* p_##name) args = nullptr;
WK_FUNCTIONS(X)
#undef X

// This build's version, by Wheelkit's scheme (games/forza-horizon in the Wheelkit repository), not upstream's.
constexpr const char* kVersion = "0.9.12-alpha";
// The game's force level: what reaches the wheel at Steering strength 50 as a share of what the game asks for
// (forceTune.gain; art of rally at 50 is the reference). 0.4 from the owner's drive of 2026-11-21 23:10 at 0.8 (118 s
// above 12 km/h: p95 0.59, p99 0.76, peak 0.80 against art of rally's 0.284, 0.404, 0.936; "much too strong", issue
// forza-horizon-0006): 0.4 puts that drive's p95 at 0.30 and its p99 at 0.38. It scales the game's centring spring
// (coefficient 63 of 127) and damper alike: the spring goes from 0.40 to 0.20 of the wheel's stiffest.
constexpr float kForceLevel = 0.4f;
// The Xbox 360 wheel's effect units, as FH1 sends them: signed bytes. Its spring and damper arrive with saturations of
// 127 and 25 and coefficients of 63 and 12, and a corner's constant force is a few tens: full scale is 127, not
// DirectInput's 10000 (2026-11-14 gate run).
constexpr float kFullScale = 127.0f;

bool g_on = false, g_panel = false, g_profile = false;
std::atomic<float> g_wheel_throttle{0.0f};   // the profile's throttle as the game got it
bool g_ai_drive = false, g_gearbox_trial = false;
int g_shifting = -1;   // the game's Shifting assist the rig profile implies: 1 Manual, 0 Automatic, -1 leave it   // test switch ai-drive.on: the game's own AI drives the player's car (a save past the opening)
std::function<void()> g_open_game_menu;

void Log(const std::string& line) {
  if (p_wk_log) p_wk_log(line.c_str());
}

// The game's own settings menu stays on Back + Start and the pause menu; F6 is the panel (decision 0066), and its
// Display page opens the game's menu.
constexpr char kPages[] = R"({"settings":{"product":"Forza Horizon","version":"%s","keys":"F6 settings, F8 force feedback off","pages":{
"controls":[{"id":"controls.profile","kind":"status","label":"Wheel profile","text":"No wheel set up"}],
"ffb":[{"id":"ffb.status","kind":"status","text":"Off"},
{"id":"ffb.enabled","kind":"toggle","label":"Force feedback","default":true,"help":"The game's own wheel force. F8 turns it off."},
{"id":"ffb.steering","kind":"percent","label":"Steering strength","default":50,"help":"50%% is the tuned strength; 100%% doubles it."}],
"display":[{"id":"game.menu","kind":"action","label":"Game settings","help":"The game's own settings: graphics, sound, camera, controls."}],
"help":[{"id":"help.runtime","kind":"status","label":"Wheelkit runtime","text":"not loaded"}]}}})";

void WK_CALL LogLine(const char*, void*) {}

// Three views: the rig's vertical field of view for the game's cameras (0: the game's own), and the side screens'
// corrections for ShiftGlue (rex::graphics::SetWkTripleViewsProvider).
std::atomic<double> g_rig_fov_y{0.0};
std::atomic<bool> g_three_views{false};
// A screen without the gameplay camera (menus, the map, the rewind screen and its replay): the frame is the title's
// own 16:9 on the centre screen, so the three views are off for it (issue forza-horizon-0018 in Wheelkit).
std::atomic<bool> g_game_view_narrow{false};
std::mutex g_projection_mutex;
double g_projection[16] = {};
bool g_have_projection = false;
bool TripleViews(const double* centre_projection, double* left, double* right, double* rotations,
                 double* projections) {
  {
    std::lock_guard<std::mutex> lock(g_projection_mutex);
    std::memcpy(g_projection, centre_projection, sizeof g_projection);
    g_have_projection = true;
  }
  wk_triple_views views{};
  views.size = sizeof views;
  if (!p_wk_triples_views || !p_wk_triples_views(centre_projection, &views)) return false;
  std::memcpy(left, views.correction[0], sizeof(double) * 16);
  std::memcpy(right, views.correction[2], sizeof(double) * 16);
  // The sides' rotations and projections: ShiftGlue builds the screen's shadow mask per screen with them.
  if (rotations) {
    std::memcpy(rotations, views.rotation[0], sizeof(double) * 16);
    std::memcpy(rotations + 16, views.rotation[2], sizeof(double) * 16);
  }
  if (projections) {
    std::memcpy(projections, views.projection[0], sizeof(double) * 16);
    std::memcpy(projections + 16, views.projection[2], sizeof(double) * 16);
  }
  return true;
}

std::wstring ExeFolder() {
  wchar_t exe[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  while (n && exe[n - 1] != L'\\') n--;
  return std::wstring(exe, n);
}

std::string Utf8(const std::wstring& w) {
  char out[MAX_PATH * 3] = {};
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out, sizeof out, nullptr, nullptr);
  return out;
}

// ---- the profile's wheel as player 1's Xbox 360 racing wheel, and the game's wheel-force effects ----------------

using rex::X_RESULT;
using rex::X_STATUS;
using rex::input::DeviceId;
constexpr DeviceId kWheel = static_cast<DeviceId>(0x574B5748);  // WKWH

struct GameEffect {
  rex::input::xinputd_ffb::Effect effect;
  bool running = false;
};

class WheelDriver final : public rex::input::InputDriver, public rex::input::xinputd_ffb::Sink {
 public:
  WheelDriver() : InputDriver(nullptr, 0) {
    wk_input s{};
    s.size = sizeof s;
    p_wk_input_poll(&s);
    shifter_ = (s.bound & WK_BOUND_GEARS) && s.transmission == WK_TRANSMISSION_H_PATTERN;
    char line[160];
    std::snprintf(line, sizeof line, "forza-horizon: the wheel's capabilities: %s (profile bound 0x%X, transmission %d)",
                  shifter_ ? "an H shifter" : "no H shifter", s.bound, s.transmission);
    Log(line);
  }
  ~WheelDriver() override {
    if (rex::input::xinputd_ffb::GetSink() == this) rex::input::xinputd_ffb::SetSink(nullptr);
  }

  X_STATUS Setup() override { return X_STATUS_SUCCESS; }
  void OnWindowAvailable(rex::ui::Window* window) override {
    // After SDL's driver, which registers itself for the game's wheel force: the runtime takes it (one force path).
    rex::input::xinputd_ffb::SetSink(this);
    if (window) p_wk_set_window(window->GetNativeWindowHandle());
    Log("forza-horizon: the runtime has the game's wheel force (XInputdFF effects)");
  }
  void EnumerateDevices(std::vector<rex::input::DeviceInfo>& out) override {
    rex::input::DeviceInfo info;
    info.id = kWheel;
    info.name = "Wheelkit wheel";
    info.family = rex::input::PadFamily::kXbox;
    out.push_back(std::move(info));
  }

  X_RESULT GetDeviceCapabilities(DeviceId id, uint32_t, rex::input::X_INPUT_CAPABILITIES* c) override {
    if (id != kWheel) return X_ERROR_DEVICE_NOT_CONNECTED;
    if (c) {
      // As upstream's SDL wheel: FH1 takes its wheel path for a wheel that reports force feedback, reads
      // sThumbLX == 900 as its linear 900-degree steering, and with thumb_rx other than 0 or 1 reads the H shifter's
      // gear from the raw thumb_rx (pinyon-shift PR #605).
      *c = {};
      c->type = 0x01;
      c->sub_type = 0x02;  // XINPUT_DEVSUBTYPE_WHEEL
      c->flags = uint16_t(rex::input::X_INPUT_CAPS_FFB_SUPPORTED);
      c->gamepad.buttons = 0xF3FF;
      c->gamepad.left_trigger = 0xFF;
      c->gamepad.right_trigger = 0xFF;
      c->gamepad.thumb_lx = int16_t(900);
      c->gamepad.thumb_ly = static_cast<int16_t>(0xFFFFu);
      c->gamepad.thumb_rx = shifter_ ? static_cast<int16_t>(0xFFFFu) : int16_t(0);
      c->gamepad.thumb_ry = static_cast<int16_t>(0xFFFFu);
      c->vibration.left_motor_speed = 0xFFFFu;
      c->vibration.right_motor_speed = 0xFFFFu;
    }
    return X_ERROR_SUCCESS;
  }

  X_RESULT GetDeviceState(DeviceId id, rex::input::X_INPUT_STATE* out) override {
    if (id != kWheel) return X_ERROR_DEVICE_NOT_CONNECTED;
    std::lock_guard lock(mutex_);
    Poll();
    if (out) {
      out->packet_number = packet_;
      out->gamepad = pad_;
    }
    return X_ERROR_SUCCESS;
  }
  X_RESULT SetDeviceVibration(DeviceId id, rex::input::X_INPUT_VIBRATION* v) override {
    if (id != kWheel) return X_ERROR_DEVICE_NOT_CONNECTED;
    if (v) SetRumble(v->left_motor_speed, v->right_motor_speed);
    return X_ERROR_SUCCESS;
  }
  X_RESULT GetDeviceKeystroke(DeviceId id, uint32_t, rex::input::X_INPUT_KEYSTROKE*) override {
    return id == kWheel ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // The game's wheel-force calls (guest threads).
  bool HasForceFeedback() override { return true; }
  void SetEffect(const rex::input::xinputd_ffb::Effect& e) override {
    std::lock_guard lock(mutex_);
    effects_[e.id].effect = e;
    if (created_.insert(e.type).second)
      Log("forza-horizon: the game created its " + std::string(rex::input::xinputd_ffb::EffectTypeName(e.type)) +
          " effect: " + rex::input::xinputd_ffb::DescribeEffect(e));
  }
  void UpdateEffect(const rex::input::xinputd_ffb::Effect& e, uint32_t) override {
    std::lock_guard lock(mutex_);
    effects_[e.id].effect = e;
  }
  void EffectOperation(uint32_t id, uint32_t op) override {
    std::lock_guard lock(mutex_);
    auto it = effects_.find(id);
    if (it != effects_.end()) it->second.running = op != 3;
  }
  void DeviceControl(uint32_t command) override {
    std::lock_guard lock(mutex_);
    using namespace rex::input::xinputd_ffb;
    if (command == kStopAll || command == kDisableActuators)
      for (auto& [id, g] : effects_) g.running = false;
    else if (command == kReset)
      effects_.clear();
  }
  void SetDeviceGain(uint32_t gain) override {
    std::lock_guard lock(mutex_);
    device_gain_ = gain <= 255 ? float(gain) / 255.0f : std::min(float(gain), kFullScale) / kFullScale;
  }
  void SetRumble(uint16_t left, uint16_t right) override {
    rumble_.store(float(std::max(left, right)) / 65535.0f, std::memory_order_relaxed);
  }

 private:
  // The newest snapshot into the pad (at most every 4 ms), and the force for the game's running effects.
  void Poll() {
    const auto now = std::chrono::steady_clock::now();
    if (now - last_poll_ < std::chrono::milliseconds(4)) return;
    last_poll_ = now;
    wk_input s{};
    s.size = sizeof s;
    if (!p_wk_input_poll(&s)) return;
    if (rex::input::xinputd_ffb::GetSink() != this && window_seen_) rex::input::xinputd_ffb::SetSink(this);
    rex::input::X_INPUT_GAMEPAD pad{};
    if ((s.flags & (WK_INPUT_PROFILE | WK_INPUT_INJECTED)) && !(s.flags & WK_INPUT_PANEL)) {
      using namespace rex::input;
      auto held = [&](int action) { return s.held[action] != 0; };
      uint16_t buttons = 0;
      // FH1's wheel layout 1 (upstream's launcher, BindingModel.cs): RB shift up, LB down, B handbrake, A clutch
      // button and confirm in menus, Y rewind, BACK the view, START pause, LS horn, RS look back, the D-pad. The right
      // stick carries the clutch and the H shifter's gear in this layout, so there is no free look to put My rig's look on.
      if (held(WK_ACTION_CONFIRM)) buttons |= X_INPUT_GAMEPAD_A;
      if (held(WK_ACTION_BACK) || held(WK_ACTION_HANDBRAKE) || s.handbrake > 0.5f) buttons |= X_INPUT_GAMEPAD_B;
      if (held(WK_ACTION_START)) buttons |= X_INPUT_GAMEPAD_START;
      if (held(WK_ACTION_CAMERA)) buttons |= X_INPUT_GAMEPAD_BACK;
      if (held(WK_ACTION_SHIFT_UP)) buttons |= X_INPUT_GAMEPAD_RIGHT_SHOULDER;
      if (held(WK_ACTION_SHIFT_DOWN)) buttons |= X_INPUT_GAMEPAD_LEFT_SHOULDER;
      // Y is the game's rewind: My rig's Rewind (FH1 has no reset of its own; until 0.9.10 Reset car pressed it).
      if (p_wk_input_action(WK_ACTION_REWIND, nullptr)) {
        buttons |= X_INPUT_GAMEPAD_Y;
        if (!rewind_logged_) rewind_logged_ = true, Log("forza-horizon: Rewind (My rig) reached the pad's Y, the game's rewind");
      }
      if (held(WK_ACTION_HORN)) buttons |= X_INPUT_GAMEPAD_LEFT_THUMB;
      if (held(WK_ACTION_LOOK_BACK)) buttons |= X_INPUT_GAMEPAD_RIGHT_THUMB;
      if (held(WK_ACTION_NAV_UP)) buttons |= X_INPUT_GAMEPAD_DPAD_UP;
      if (held(WK_ACTION_NAV_DOWN)) buttons |= X_INPUT_GAMEPAD_DPAD_DOWN;
      if (held(WK_ACTION_NAV_LEFT)) buttons |= X_INPUT_GAMEPAD_DPAD_LEFT;
      if (held(WK_ACTION_NAV_RIGHT)) buttons |= X_INPUT_GAMEPAD_DPAD_RIGHT;
      // My rig's Pad A to Pad Y: straight to the pad's face buttons, for the prompts no other control reaches (X).
      if (held(WK_ACTION_PAD_A)) buttons |= X_INPUT_GAMEPAD_A;
      if (held(WK_ACTION_PAD_B)) buttons |= X_INPUT_GAMEPAD_B;
      if (held(WK_ACTION_PAD_X)) buttons |= X_INPUT_GAMEPAD_X;
      if (held(WK_ACTION_PAD_Y)) buttons |= X_INPUT_GAMEPAD_Y;
      pad.buttons = buttons;
      pad.thumb_lx = int16_t(std::lround(std::clamp(s.steer, -1.0f, 1.0f) * 32767.0f));
      pad.right_trigger = uint8_t(std::lround(std::clamp(s.throttle, 0.0f, 1.0f) * 255.0f));
      g_wheel_throttle.store(s.throttle, std::memory_order_relaxed);
      pad.left_trigger = uint8_t(std::lround(std::clamp(s.brake, 0.0f, 1.0f) * 255.0f));
      pad.thumb_ry = int16_t(std::lround(std::clamp(s.clutch, 0.0f, 1.0f) * 32767.0f));
      // The H shifter's gear: -1 reverse, 0 neutral, 1 and up the gear.
      pad.thumb_rx = shifter_ ? int16_t(std::clamp(s.gear, -1, 7)) : int16_t(0);
      if (!moved_ && (s.steer != 0 || s.throttle > 0 || s.brake > 0 || buttons)) {
        moved_ = true;
        Log("forza-horizon: the profile's input reached player 1's racing wheel");
      }
    }
    if (std::memcmp(&pad, &pad_, sizeof pad) != 0) {
      pad_ = pad;
      ++packet_;
    }
    Force(now, s.steer);
  }

  // The game's running effects, every poll: the constant force as the force, the spring and the damper as the
  // wheel's own effects, the rumble as a cue. Friction and inertia have no entry in the runtime: logged, not sent.
  void Force(std::chrono::steady_clock::time_point now, float steer) {
    using namespace rex::input::xinputd_ffb;
    float force = 0, spring = 0, damper = 0, friction = 0, inertia = 0;
    for (const auto& [id, g] : effects_) {
      if (!g.running) continue;
      const Effect& e = g.effect;
      const float gain = float(std::min<uint32_t>(e.gain, 255)) / 255.0f * device_gain_;
      const float coefficient = float(std::max(e.positive_coefficient, e.negative_coefficient)) / kFullScale * gain;
      switch (e.type) {
        // Positive pushes the rim toward positive steer, as the runtime's: in an injected corner the game's constant
        // force opposed the steering as it is (2026-11-14 gate run; negated it pushed along the steering).
        case kConstant: force += float(e.magnitude) / kFullScale * gain; break;
        case kSpring: spring = std::max(spring, coefficient); break;
        case kDamper: damper = std::max(damper, coefficient); break;
        case kFriction: friction = std::max(friction, coefficient); break;
        case kInertia: inertia = std::max(inertia, coefficient); break;
        default: break;
      }
    }
    force = std::clamp(force, -1.0f, 1.0f);
    p_wk_ffb_set_force(force);
    p_wk_ffb_set_spring(std::clamp(spring, 0.0f, 1.0f));
    // Friction resists the rim's motion as the damper does: the runtime has one damper, so the stronger of the two.
    p_wk_ffb_set_damper(std::clamp(std::max(damper, friction), 0.0f, 1.0f));
    const float rumble = rumble_.load(std::memory_order_relaxed);
    if (rumble > 0.02f && now - last_cue_ >= std::chrono::milliseconds(50)) {
      last_cue_ = now;
      p_wk_ffb_cue(WK_CUE_RUMBLE, std::min(rumble, 1.0f) * 0.3f, 100);
    }
    // The log: the range of what the game asked for, every 5 s for the first ten minutes (the units are traced here)
    low_ = std::min(low_, force), high_ = std::max(high_, force);
    top_spring_ = std::max(top_spring_, spring), top_damper_ = std::max(top_damper_, damper);
    top_friction_ = std::max(top_friction_, friction), top_inertia_ = std::max(top_inertia_, inertia);
    if (now - last_force_log_ >= std::chrono::seconds(5) && force_logs_ < 120) {
      last_force_log_ = now;
      if (high_ > low_ || top_spring_ > 0 || top_damper_ > 0) {
        ++force_logs_;
        char line[260];
        std::snprintf(line, sizeof line,
                      "forza-horizon: the game's force in the last 5 s: constant %.3f to %.3f, spring %.3f, damper %.3f, "
                      "friction %.3f, inertia %.3f, rumble %.2f, steer %.2f",
                      low_, high_, top_spring_, top_damper_, top_friction_, top_inertia_, rumble, steer);
        Log(line);
      }
      low_ = high_ = top_spring_ = top_damper_ = top_friction_ = top_inertia_ = 0;
    }
  }

  std::mutex mutex_;
  bool shifter_ = false, moved_ = false, window_seen_ = true, rewind_logged_ = false;
  uint32_t packet_ = 0;
  rex::input::X_INPUT_GAMEPAD pad_{};
  std::chrono::steady_clock::time_point last_poll_{}, last_cue_{}, last_force_log_{};
  std::map<uint32_t, GameEffect> effects_;
  std::set<uint32_t> created_;
  float device_gain_ = 1.0f;
  std::atomic<float> rumble_{0.0f};
  float low_ = 0, high_ = 0, top_spring_ = 0, top_damper_ = 0, top_friction_ = 0, top_inertia_ = 0;
  int force_logs_ = 0;
};

// ---- the F6 panel on the presenter's Vulkan frames -----------------------------------------------------------------

class PanelDrawer final : public rex::ui::UIDrawer {
 public:
  PanelDrawer(const rex::ui::vulkan::VulkanDevice& device, rex::ui::Window& window)
      : device_(device), window_(window) {}
  void Draw(rex::ui::UIDrawContext& context) override {
    auto& vk = static_cast<rex::ui::vulkan::VulkanUIDrawContext&>(context);
    const auto* device = &device_;
    const unsigned long long pass = reinterpret_cast<unsigned long long>(vk.render_pass());
    if (attached_ && (pass != render_pass_ || unsigned(vk.render_pass_format()) != format_)) {
      p_wk_panel_vk_detach();
      attached_ = false;
    }
    if (!attached_) {
      if (failed_) return;
      wk_panel_vk_host host{};
      host.size = sizeof host;
      host.window = window_.GetNativeWindowHandle();
      host.instance = device->vulkan_instance()->instance();
      host.physical_device = device->physical_device();
      host.device = device->device();
      host.queue_family = device->queue_family_graphics_compute();
      {
        auto queue = device->AcquireQueue(host.queue_family, 0);
        host.queue = queue.queue();
      }
      host.image_count = 3;
      host.color_format = unsigned(vk.render_pass_format());
      host.render_pass = pass;
      attached_ = p_wk_panel_vk_attach(&host) != 0;
      if (!attached_) {
        failed_ = true;
        Log(std::string("forza-horizon: the F6 panel could not attach to the game's Vulkan frames: ") + p_wk_last_error());
        return;
      }
      render_pass_ = pass;
      format_ = host.color_format;
    }
    Events();
    // The panel may upload its font through the queue: the presenter's other users hold the same lock.
    auto queue = device->AcquireQueue(device->queue_family_graphics_compute(), 0);
    p_wk_panel_vk_frame(vk.draw_command_buffer(), 0, int(vk.render_target_width()), int(vk.render_target_height()));
  }

 private:
  void Events() {
    wk_panel_event e{};
    e.size = sizeof e;
    while (p_wk_panel_poll_event(&e)) {
      if (e.type == WK_PANEL_ACTION && std::string(e.id) == "game.menu" && g_open_game_menu) {
        p_wk_panel_set_open(0);
        window_.app_context().CallInUIThreadDeferred([] { g_open_game_menu(); });
      }
    }
    if (tick_++ % 30 == 0) {
      wk_ffb_status st{};
      st.size = sizeof st;
      if (p_wk_ffb_get_status(&st))
        p_wk_panel_set_text("ffb.status", st.text, st.state == WK_FFB_ON ? WK_TONE_GOOD : WK_TONE_NORMAL);
      wk_input s{};
      s.size = sizeof s;
      if (p_wk_input_poll(&s)) {
        const int now = !(s.flags & WK_INPUT_PROFILE) ? 0 : (s.flags & WK_INPUT_DEVICES) ? 2 : 1;
        if (now != shown_) {
          shown_ = now;
          std::string text = now == 0 ? "No wheel set up: Wheelkit sets it from your rig profile when you press Play on "
                                        "Forza Horizon (the keyboard and gamepad work)"
                                      : std::string(p_wk_input_profile()) + (now == 1 ? ": its wheel is not connected" : "");
          p_wk_panel_set_text("controls.profile", text.c_str(), now == 2 ? WK_TONE_GOOD : WK_TONE_WARNING);
          Log("forza-horizon: wheel profile: " + text);
        }
      }
    }
  }

  const rex::ui::vulkan::VulkanDevice& device_;
  rex::ui::Window& window_;
  bool attached_ = false, failed_ = false;
  unsigned long long render_pass_ = 0;
  unsigned format_ = 0;
  unsigned tick_ = 0;
  int shown_ = -1;
};

std::unique_ptr<PanelDrawer> g_drawer;
rex::ui::Presenter* g_presenter = nullptr;

// The heading from the pose hook: radians, clockwise seen from above (the runtime's yaw).
std::atomic<float> g_heading{0.0f}, g_px{0.0f}, g_py{0.0f}, g_pz{0.0f};
std::atomic<bool> g_have_pose{false};
std::atomic<bool> g_driving{false};

// The game's own views, in its camera controller's modes 0 to 4, in the order the Camera button (Back) cycles them
// (captures of each, 2026-11-14). The runtime never replaces one; it names the view on screen and keeps its framing.
// Which start on the seat's lens (Realistic) on three screens: the views from the driver's seat, cockpit and bumper;
// the chase views and the hood (bonnet) view start on the game's own lens (decision 0073, STD-046). The game's chase
// and hood cameras look down by a pitch set for their own lens; on the seat's narrower lens the same pitch put the
// horizon high and the car at the bottom edge (issue forza-horizon-0011). F7 switches the view on screen.
const wk_camera_view kViews[] = {{"ChaseNear", "Chase near", 0}, {"ChaseFar", "Chase far", 0}, {"Cockpit", "Cockpit", 1},
                                 {"Hood", "Hood", 0}, {"Bumper", "Bumper", 1}};
// The lens of the view on screen, from the runtime's cameras each tick: -1 no listed view (menus, the opening's
// cutscenes, replays: the seat's lens, as before 0.9.6), 0 Game, 1 Realistic; and its zoom (degrees, + wider).
std::atomic<int> g_view_lens{-1};
std::atomic<float> g_view_zoom{0.0f};

}  // namespace

bool Start() {
  // Three-view spike: the linked-console client copies run without the runtime (only the front copy reads the wheel).
  if (GetEnvironmentVariableW(L"WHEELKIT_FH_OFF", nullptr, 0) > 0) return false;
  const std::wstring dir = ExeFolder();
  HMODULE m = LoadLibraryW((dir + L"wheelkit.dll").c_str());
  if (!m) return false;
  bool all = true;
#define X(ret, name, args)                                                     \
  p_##name = reinterpret_cast<ret(WK_CALL*) args>(GetProcAddress(m, #name)); \
  all = all && p_##name;
  WK_FUNCTIONS(X)
#undef X
  if (!all || p_wk_abi_version() != WK_ABI_VERSION) return false;
  const std::string settings = Utf8(dir + L"wheelkit.ini");
  wk_identity id{};
  id.size = sizeof id;
  id.game_id = "forza-horizon";
  id.game_name = "Forza Horizon";
  id.game_version = kVersion;
  id.settings_file = settings.c_str();
  id.log = LogLine;
  if (!p_wk_start(&id)) return false;
  g_on = true;
  // Three screens in the rig profile: three views, by default (decision 0077 B). Before the window exists: one
  // window over the three screens, the game's wider view (Hor+) whose middle third is the centre screen, menus and
  // the map at 16:9 on the centre screen (the app letterboxes them), and the scene at 3x so each screen gets a full
  // picture. A player's own resolution scale is kept.
  {
    wk_triples screens{};
    screens.size = sizeof screens;
    if (p_wk_triples_get(&screens) && screens.span && screens.width > screens.center_width) {
      // A flag the GPU plugin registers later takes its value from REX_<NAME> when it registers.
      auto set = [](const char* name, const std::string& value) {
        if (rex::cvar::SetFlagByName(name, value)) return;
        std::string variable = "REX_";
        for (const char* c = name; *c; ++c) variable += char(std::toupper(static_cast<unsigned char>(*c)));
        SetEnvironmentVariableA(variable.c_str(), value.c_str());
      };
      set("wk_three_views", "true");
      set("pinyon_shift_hor_plus", "true");
      set("present_letterbox", "false");
      set("fullscreen", "false");
      set("window_width", std::to_string(screens.width));
      set("window_height", std::to_string(screens.height));
      // The guest's video mode stays the title's own 16:9 (the resolution preset, else 1280x720). Taken from the
      // window it became 4095x1440, and the title, the menus and the opening movies, letterboxed to that, spilled
      // 768 pixels onto each side screen before the race (issue forza-horizon-0003, G6's flicker).
      set("video_mode_from_window", "false");
      // The scene drawn once over the whole height, not in the title's predicated tiles (upstream's own untiled path,
      // the default on Android and macOS): a tile draws only the objects the title found in its rows of the flat
      // picture, cut at the tile's edge, and on a turned side screen an object moves up or down across that edge, so
      // the far mountains were cut by a straight line 208 guest rows down with the rest of them below it (issue
      // forza-horizon-0007).
      set("fh1_untile_predicated_tiling", "true");
      // Upstream's native scene culling (on by default on Linux only): the render thread's per-pass culling of the
      // scene's models and of the procedural models (grass, trees, crowds) in host code. It tests the same frustum
      // planes as the title's own code, which the culling frustum override below widens for the side screens, so the
      // outer ends stay drawn; same-load gate runs: 61 against 54 frames a second, seams continuous (issue
      // forza-horizon-0010).
      set("pinyon_shift_native_scene_cull", "true");
      for (const char* scale : {"draw_resolution_scale_x", "draw_resolution_scale_y"}) {
        const std::string value = rex::cvar::GetFlagByName(scale);
        if (value.empty() || value == "1") set(scale, "3");
      }
      Log("forza-horizon: three views on the rig's three screens (the game's wider view, one window over them)");
    }
  }
  p_wk_ffb_set_level(kForceLevel);
  g_profile = std::string(p_wk_input_profile()).size() > 0 || (p_wk_switches() & WK_SWITCH_INJECT);
  char pages[sizeof kPages + 32];
  const int length = std::snprintf(pages, sizeof pages, kPages, kVersion);
  g_panel = p_wk_panel_configure(pages, size_t(length)) != 0;
  if (g_panel) p_wk_panel_set_text("help.runtime", p_wk_runtime_version(), WK_TONE_NORMAL);
  p_wk_cameras_configure(kViews, int(std::size(kViews)));
  if (g_profile) {
    wk_input s{};
    s.size = sizeof s;
    p_wk_input_poll(&s);
    g_shifting = s.transmission == WK_TRANSMISSION_H_PATTERN || s.transmission == WK_TRANSMISSION_SEQUENTIAL ? 1
                 : s.transmission == WK_TRANSMISSION_AUTOMATIC                                                 ? 0
                                                                                                               : -1;
    Log(std::string("forza-horizon: the game's gearbox follows the rig profile: ") +
        (g_shifting == 1 ? "Manual" : g_shifting == 0 ? "Automatic" : "left as the game has it"));
  }
  {
    wchar_t local[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) {
      g_ai_drive = GetFileAttributesW((std::wstring(local) + L"\\Wheelkit\\forza-horizon\\ai-drive.on").c_str()) !=
                   INVALID_FILE_ATTRIBUTES;
      if (g_ai_drive) Log("forza-horizon: test switch ai-drive.on: the game's own AI drives the player's car");
      g_gearbox_trial = GetFileAttributesW((std::wstring(local) + L"\\Wheelkit\\forza-horizon\\gearbox-trial.on").c_str()) !=
                        INVALID_FILE_ATTRIBUTES;
      if (g_gearbox_trial) Log("forza-horizon: test switch gearbox-trial.on");
    }
  }
  Log(g_profile ? "forza-horizon: the runtime has the wheel: player 1 is the rig profile's racing wheel"
                : "forza-horizon: no rig profile: the game's own controls");
  return true;
}

bool On() { return g_on; }

std::string SdlIgnoreList() {
  if (!g_on) return "";
  // Each binding line names its device's product GUID, {PPPPVVVV-0000-0000-0000-504944564944}.
  std::set<std::string> ids;
  for (int a = 0; a < WK_ACTION_COUNT; ++a) {
    const char* name = p_wk_action_name(a);
    char line[512];
    if (!name || !*name || !p_wk_settings_get("Controls", name, line, sizeof line)) continue;
    const char* prod = std::strstr(line, "prod={");
    if (!prod || std::strlen(prod) < 14) continue;
    const std::string pv(prod + 6, 8);
    ids.insert("0x" + pv.substr(4, 4) + "/0x" + pv.substr(0, 4));
  }
  std::string list;
  for (const auto& id : ids) list += (list.empty() ? "" : ",") + id;
  if (!list.empty()) Log("forza-horizon: SDL in the game leaves the profile's devices alone: " + list);
  return list;
}

namespace {
// Player 1 is the rig profile's wheel, read once by Wheelkit: no other pad (SDL, XInput, a virtual pad, a wheel SDL
// was not told to leave alone) is merged into it, or its axes would steer the car beside the wheel's (a fenced run
// was steered by the real wheel at -0.83 with Wheelkit's steering at 0). Keyboard and mouse emulation stay.
class WheelOnlyAssignment final : public rex::input::DeviceAssignment {
 public:
  void OnDevicesChanged(const std::vector<rex::input::DeviceInfo>& devices) override {
    user0_.clear();
    std::string left_out;
    for (const auto& device : devices) {
      if (device.id == kWheel || device.synthetic) {
        user0_.push_back(device.id);
      } else {
        char text[160];
        std::snprintf(text, sizeof text, "%s%s (%04x:%04x)", left_out.empty() ? "" : ", ", device.name.c_str(),
                      device.vendor_id, device.product_id);
        left_out += text;
      }
    }
    if (left_out != logged_) {
      logged_ = left_out;
      Log("forza-horizon: player 1 is the rig profile's wheel alone; other pads left out: " +
          (left_out.empty() ? std::string("none") : left_out));
    }
  }
  void DevicesForUser(uint32_t user_index, std::vector<rex::input::DeviceId>& out) const override {
    out.clear();
    if (user_index == 0) out = user0_;
  }

 private:
  std::vector<rex::input::DeviceId> user0_;
  std::string logged_ = "-";
};
}  // namespace

std::unique_ptr<rex::input::DeviceAssignment> CreateAssignment() {
  if (!g_on || !g_profile) return nullptr;
  return std::make_unique<WheelOnlyAssignment>();
}

std::unique_ptr<rex::input::InputDriver> CreateDriver() {
  if (!g_on || !g_profile) return nullptr;
  return std::make_unique<WheelDriver>();
}

void Attach(rex::ui::Presenter* presenter, const rex::ui::vulkan::VulkanDevice* device, rex::ui::Window* window,
            std::function<void()> open_game_menu) {
  if (!g_on || !window) return;
  p_wk_set_window(window->GetNativeWindowHandle());
  g_open_game_menu = std::move(open_game_menu);
  // The game draws one view: on the rig's three screens it stays on the centre screen and the side screens are black,
  // menus included (never a stretched or stray picture).
  wk_triples screens{};
  screens.size = sizeof screens;
  const bool spanned = p_wk_triples_get(&screens) && screens.span && screens.width > screens.center_width;
  if (spanned && rex::cvar::GetFlagByName("wk_three_views") == "true") {
    // Three views (ShiftGlue draws each scene draw into the three thirds of the widened frame): one borderless
    // window over the three screens.
    HWND hwnd = static_cast<HWND>(window->GetNativeWindowHandle());
    if (hwnd) {
      SetWindowLongPtrW(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
      SetWindowPos(hwnd, HWND_TOP, screens.x, screens.y, screens.width, screens.height,
                   SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    // ShiftGlue's GPU plugin takes the provider through its one export for it.
    bool provided = false;
    if (HMODULE gpu = GetModuleHandleW(L"rexgpu-fh1.dll")) {
      if (auto set = reinterpret_cast<WkSetTripleViewsProviderFunction>(
              GetProcAddress(gpu, WK_SET_TRIPLE_VIEWS_PROVIDER_EXPORT))) {
        set(TripleViews);
        provided = true;
      }
    }
    if (!provided) Log("forza-horizon: three views: the GPU plugin takes no rig views (the sides meet at the view's edge)");
    if (screens.rig && screens.realistic_fov_y > 0.0) g_rig_fov_y.store(screens.realistic_fov_y);
    g_three_views.store(true);
    char line[400];
    std::snprintf(line, sizeof line,
                  "forza-horizon: three views: one window over the three screens (%dx%d at %d,%d); the rig: %s, sides "
                  "%.1f and %.1f degrees, bezel %.1f mm, eye %.0f mm, vertical field of view %.1f degrees",
                  screens.width, screens.height, screens.x, screens.y, screens.rig ? "measured" : "not measured",
                  screens.left_degrees, screens.right_degrees, screens.bezel_mm, screens.eye_distance_mm,
                  screens.realistic_fov_y * 57.29577951308232);
    Log(line);
  } else if (spanned) {
    dbce::proxy::sideblack::Options o;
    o.sides[0] = RECT{screens.x, screens.y, screens.x + screens.center_x, screens.y + screens.height};
    o.sides[1] = RECT{screens.x + screens.center_x + screens.center_width, screens.y, screens.x + screens.width,
                      screens.y + screens.height};
    o.log = [](const char* line) { Log(line); };
    dbce::proxy::sideblack::Start(o);
    Log("forza-horizon: three screens: the game on the centre screen, the side screens black");
  }
  if (!g_panel || !presenter || !device) {
    Log("forza-horizon: no F6 panel (the presenter is not Vulkan)");
    return;
  }
  g_presenter = presenter;
  g_drawer = std::make_unique<PanelDrawer>(*device, *window);
  presenter->AddUIDrawerFromUIThread(g_drawer.get(), 64);   // above the game's own menus (32)
  Log("forza-horizon: the F6 panel draws on the game's Vulkan frames");
}

bool ViewFovY(double game_fov_y, double& fov_y) {
  const double seat = g_on ? g_rig_fov_y.load(std::memory_order_relaxed) : 0.0;
  if (seat <= 0.0 || g_game_view_narrow.load(std::memory_order_relaxed)) return false;
  constexpr double kDegree = 3.14159265358979323846 / 180.0;
  const int lens = g_view_lens.load(std::memory_order_relaxed);
  const double zoom = double(g_view_zoom.load(std::memory_order_relaxed)) * kDegree;
  fov_y = std::clamp((lens == 0 ? game_fov_y : seat) + zoom, 10.0 * kDegree, 150.0 * kDegree);
  // One line per change of the lens or the zoom, with the first camera that asks (the game asks for several cameras a
  // frame, each with its own field of view).
  static std::atomic<int> logged{-1000000};
  const int key = (lens + 1) * 10000 + int(std::lround(double(g_view_zoom.load(std::memory_order_relaxed)) * 10.0));
  if (logged.exchange(key, std::memory_order_relaxed) != key) {
    char line[200];
    std::snprintf(line, sizeof line,
                  "forza-horizon: the cameras' lens: %s, %.1f degrees tall (the game's own %.1f, the seat's %.1f)",
                  lens == 0 ? "Game" : lens == 1 ? "Realistic" : "the seat's (no listed view)", fov_y / kDegree,
                  game_fov_y / kDegree, seat / kDegree);
    Log(line);
  }
  return true;
}
bool ThreeViews() {
  return g_three_views.load(std::memory_order_relaxed) && !g_game_view_narrow.load(std::memory_order_relaxed);
}

void GameView(bool wide) {
  if (!g_on || !g_three_views.load(std::memory_order_relaxed)) return;
  if (g_game_view_narrow.exchange(!wide, std::memory_order_relaxed) == !wide) return;
  // ShiftGlue draws every scene draw into the three thirds while wk_three_views is on: on the rewind screen (its own
  // camera, not the gameplay one) the centre screen showed the three thirds squeezed into one 16:9 picture, bent at
  // the thirds, at the seat's lens, and the side screens were black (issue forza-horizon-0018 in Wheelkit).
  rex::cvar::SetFlagByName("wk_three_views", wide ? "true" : "false");
  Log(wide ? "forza-horizon: the gameplay camera is back: three views"
           : "forza-horizon: a screen without the gameplay camera (menus, the map, the rewind screen, a replay): the "
             "game's own view and lens on the centre screen, three views off");
}

bool Telemetry(const telemetry::CarSample& sample) {
  if (!g_on) return false;
  // The three views drawn this frame, for the proof lines (the runtime counts views while they are asked for; ShiftGlue
  // keeps its corrections and asks only when the lens changes).
  if (ThreeViews()) {
    double projection[16];
    bool have = false;
    {
      std::lock_guard<std::mutex> lock(g_projection_mutex);
      have = g_have_projection;
      std::memcpy(projection, g_projection, sizeof projection);
    }
    wk_triple_views views{};
    views.size = sizeof views;
    if (have) p_wk_triples_views(projection, &views);
  }
  wk_car car{};
  car.size = sizeof car;
  car.race_on = sample.driving ? 1 : 0;
  car.speed = sample.speed_mps;
  car.rpm = sample.rpm, car.rpm_max = sample.redline_rpm, car.rpm_idle = sample.idle_rpm;
  car.gear = sample.gear;
  car.throttle = sample.throttle, car.brake = sample.brake, car.clutch = sample.clutch;
  car.handbrake = sample.handbrake, car.steer = sample.steer;
  car.velocity[2] = sample.velocity_forward_mps;
  g_driving.store(sample.driving, std::memory_order_relaxed);
  if (sample.driving && g_have_pose.load(std::memory_order_relaxed)) {
    car.yaw = g_heading.load(std::memory_order_relaxed);
    car.position[0] = g_px.load(std::memory_order_relaxed);
    car.position[1] = g_py.load(std::memory_order_relaxed);
    car.position[2] = g_pz.load(std::memory_order_relaxed);
  }
  p_wk_telemetry_frame(&car);
  // The car takes the wheel's throttle: the player drives (the opening's scripted intro has handed the car over).
  static auto answered = std::chrono::steady_clock::time_point{};
  const float wheel = g_wheel_throttle.load(std::memory_order_relaxed);
  if (sample.driving && wheel > 0.5f && sample.throttle > 0.5f &&
      std::chrono::steady_clock::now() - answered > std::chrono::seconds(2)) {
    answered = std::chrono::steady_clock::now();
    char line[160];
    std::snprintf(line, sizeof line, "forza-horizon: the car answers the wheel (throttle %.2f, the car's %.2f)", wheel,
                  sample.throttle);
    Log(line);
  }
  static int frames = 0;
  if (sample.driving && frames++ % 120 == 0 && frames < 120 * 300) {
    char line[260];
    std::snprintf(line, sizeof line,
                  "forza-horizon: the car: %.1f m/s, gear %d, %.0f rpm, throttle %.2f, brake %.2f, steer %.2f, heading %.1f",
                  car.speed, car.gear, car.rpm, car.throttle, car.brake, car.steer, car.yaw * 57.29578f);
    Log(line);
  }
  return true;
}

bool AiDrive() { return g_on && g_ai_drive; }
bool GearboxTrial() { return g_on && g_gearbox_trial; }
int WantedShifting() { return g_on ? g_shifting : -1; }
void Note(const std::string& line) { if (g_on) Log(line); }

void Camera(int mode) {
  if (!g_on) return;
  static int shown = -2;
  if (mode != shown) {
    shown = mode;
    Log("forza-horizon: the game's view is mode " + std::to_string(mode));
  }
  wk_camera cam{};
  cam.size = sizeof cam;
  const bool driving = g_driving.load(std::memory_order_relaxed);
  const int view = driving && mode >= 0 && mode < int(std::size(kViews)) ? mode : -1;
  // With three views the lens is a choice per view (framing 1: F7, the numpad's zoom, saved per view).
  const bool framing = g_three_views.load(std::memory_order_relaxed);
  const bool filled = p_wk_cameras_frame(view, nullptr, framing ? 1 : 0, &cam) != 0;
  g_view_lens.store(view < 0 || !framing || !filled ? -1 : cam.realistic ? 1 : 0, std::memory_order_relaxed);
  g_view_zoom.store(view < 0 || !filled ? 0.0f : cam.fov_offset_degrees, std::memory_order_relaxed);
}

void Body(const float* v) {
  if (!g_on) return;
  // +2832 is the car's velocity in the world (x, y up, z) and +2880 its position: the heading is the direction of
  // travel, held while the car is nearly still (the title's pose hook also fires for other cars, so it is not used).
  const float vx = v[0], vz = v[2];
  if (!std::isfinite(vx) || !std::isfinite(vz)) return;
  if (vx * vx + vz * vz > 4.0f) {
    g_heading.store(std::atan2(vx, vz), std::memory_order_relaxed);
    g_have_pose.store(true, std::memory_order_relaxed);
  }
  g_px.store(v[9], std::memory_order_relaxed), g_py.store(v[10], std::memory_order_relaxed);
  g_pz.store(v[11], std::memory_order_relaxed);
}
void Stop() {
  if (!g_on) return;
  if (g_presenter && g_drawer) g_presenter->RemoveUIDrawerFromUIThread(g_drawer.get());
  p_wk_stop();   // detaches the panel while the device still exists
  g_drawer.reset();
  g_on = g_panel = false;
}

}  // namespace pinyon_shift::wheelkit
