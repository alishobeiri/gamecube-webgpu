// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu: front end for the Dolphin core running in WebAssembly.
//
// Threads: the Emscripten runtime lives in a Web Worker (web/host-worker.js); with
// -sPROXY_TO_PTHREAD, main() below runs on its own thread and plays the part of Dolphin's
// "host/UI thread". Dolphin then creates its usual CPU/emulation threads. The page talks to us
// through gc_command() (queued, never blocks) and through the gcw::Shared block.
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include <emscripten.h>
#include <emscripten/threading.h>

#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/LogManager.h"
#include "Common/MsgHandler.h"
#include "Common/WindowSystemInfo.h"
#include "Core/Boot/Boot.h"
#include "Core/BootManager.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/GCPad.h"
#include "InputCommon/GCPadStatus.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/GCPadEmu.h"
#include "InputCommon/ControllerEmu/ControlGroup/ControlGroup.h"
#include "InputCommon/ControllerEmu/Control/Control.h"
#include "InputCommon/InputConfig.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "Core/Host.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/State.h"
#include "Core/System.h"
#include "UICommon/UICommon.h"
#include "VideoCommon/PerformanceMetrics.h"
#include "VideoCommon/VideoConfig.h"

#include "shared.h"

extern "C" void gcw_notify(const char* kind, const char* text);
namespace State { void RunWebStateOperation(Core::System& system, bool load); }

namespace gcw
{
Shared g_shared;

static uint8_t* s_sw_buffers[2];

void PresentSoftwareFrame(const uint8_t* rgba, uint32_t stride_px, uint32_t x, uint32_t y,
                          uint32_t w, uint32_t h)
{
  w = std::min(w, SW_FB_MAX_W);
  h = std::min(h, SW_FB_MAX_H);
  const uint32_t next = g_shared.sw_seq.load(std::memory_order_relaxed) + 1;
  uint8_t* dst = s_sw_buffers[next & 1];
  for (uint32_t row = 0; row < h; row++)
    std::memcpy(dst + row * w * 4, rgba + ((y + row) * stride_px + x) * 4, w * 4);
  g_shared.sw_w = w;
  g_shared.sw_h = h;
  g_shared.sw_seq.store(next, std::memory_order_release);
  while (g_shared.lockstep.load() && !g_shared.abort_wait.load() && g_shared.sw_ack.load() < next)
    emscripten_futex_wait(&g_shared.sw_ack, g_shared.sw_ack.load(), 4.0);
}
}  // namespace gcw

// ------------------------------------------------------------------ command queue (page -> host)
static std::mutex s_cmd_mutex;
static std::condition_variable s_cmd_cv;
static std::deque<std::string> s_commands;

extern "C" {
EMSCRIPTEN_KEEPALIVE gcw::Shared* gc_shared()
{
  return &gcw::g_shared;
}

// Commands are text: "boot <path>", "stop", "set <key> <value>".
EMSCRIPTEN_KEEPALIVE void gc_command(const char* text)
{
  {
    std::lock_guard lk(s_cmd_mutex);
    s_commands.emplace_back(text);
  }
  s_cmd_cv.notify_one();
}
}

// ------------------------------------------------------------------ Dolphin host interface
std::vector<std::string> Host_GetPreferredLocales()
{
  return {};
}
void Host_PPCSymbolsChanged()
{
}
void Host_PPCBreakpointsChanged()
{
}
bool Host_UIBlocksControllerState()
{
  return false;
}
void Host_Message(HostMessageID)
{
}
void Host_UpdateTitle(const std::string& title)
{
  gcw_notify("title", title.c_str());
}
void Host_UpdateDisasmDialog()
{
}
void Host_JitCacheInvalidation()
{
}
void Host_JitProfileDataWiped()
{
}
void Host_RequestRenderWindowSize(int, int)
{
}
bool Host_RendererHasFocus()
{
  return true;
}
bool Host_RendererHasFullFocus()
{
  return true;
}
bool Host_RendererIsFullscreen()
{
  return false;
}
bool Host_TASInputHasFocus()
{
  return false;
}
void Host_YieldToUI()
{
}
void Host_TitleChanged()
{
}
void Host_UpdateDiscordClientID(const std::string&)
{
}
bool Host_UpdateDiscordPresenceRaw(const std::string&, const std::string&, const std::string&,
                                   const std::string&, const std::string&, const std::string&,
                                   const int64_t, const int64_t, const int, const int)
{
  return false;
}
std::unique_ptr<GBAHostInterface> Host_CreateGBAHost(std::weak_ptr<HW::GBA::Core>)
{
  return nullptr;
}

// ------------------------------------------------------------------ settings
namespace
{
struct Options
{
  std::string backend = "Software Renderer";
  int cpu_core = 0;       // 0 interpreter, 5 cached interpreter, 6 our PowerPC->wasm translator
  bool dual_core = false;
  float speed = 1.0f;     // 0 = unlimited
  int ir = 1;             // internal resolution multiplier (WebGPU backend)
} s_opt;

void ApplyOptions()
{
  Config::SetBase(Config::MAIN_GFX_BACKEND, s_opt.backend);
  Config::SetBase(Config::MAIN_CPU_CORE, static_cast<PowerPC::CPUCore>(s_opt.cpu_core));
  Config::SetBase(Config::MAIN_CPU_THREAD, s_opt.dual_core);
  Config::SetBase(Config::MAIN_EMULATION_SPEED, s_opt.speed);
  Config::SetBase(Config::MAIN_SKIP_IPL, true);
  Config::SetBase(Config::MAIN_DSP_HLE, true);
  Config::SetBase(Config::MAIN_FASTMEM, false);
  Config::SetBase(Config::MAIN_AUDIO_BACKEND, std::string("No Audio Output"));
  Config::SetBase(Config::MAIN_USE_PANIC_HANDLERS, true);
  Config::SetBase(Config::MAIN_ANALYTICS_ENABLED, false);
  Config::SetBase(Config::MAIN_ANALYTICS_PERMISSION_ASKED, true);
  Config::SetBase(Config::GFX_EFB_SCALE, s_opt.ir);
  // The WebGPU backend draws everything with one hand-written "ubershader" pair, so tell Dolphin
  // not to generate per-material shaders.
  Config::SetBase(Config::GFX_SHADER_COMPILATION_MODE, ShaderCompilationMode::SynchronousUberShaders);
  Config::SetBase(Config::GFX_WAIT_FOR_SHADERS_BEFORE_STARTING, false);
  Config::SetBase(Config::GFX_HACK_EFB_ACCESS_ENABLE, false);
  Config::SetBase(Config::GFX_HACK_BBOX_ENABLE, false);
}

void WritePadConfig()
{
  const std::string path = File::GetUserPath(D_CONFIG_IDX) + "GCPadNew.ini";
  File::IOFile f(path, "w");
  static const char ini[] =
      "[GCPad1]\n"
      "Device = Web/0/Pad\n"
      "Buttons/A = A\nButtons/B = B\nButtons/X = X\nButtons/Y = Y\nButtons/Z = Z\n"
      "Buttons/Start = Start\n"
      "Main Stick/Up = MU\nMain Stick/Down = MD\nMain Stick/Left = ML\nMain Stick/Right = MR\n"
      "C-Stick/Up = CU\nC-Stick/Down = CD\nC-Stick/Left = CL\nC-Stick/Right = CR\n"
      "Triggers/L = L\nTriggers/R = R\nTriggers/L-Analog = L\nTriggers/R-Analog = R\n"
      "D-Pad/Up = DU\nD-Pad/Down = DD\nD-Pad/Left = DL\nD-Pad/Right = DR\n";
  f.WriteBytes(ini, sizeof(ini) - 1);
}

// Bind GC controller 1 to the browser pad directly. Dolphin did not pick up a written GCPadNew.ini and
// fell back to its keyboard defaults (A -> "X", B -> "Z", ...), which crossed every button over.
// Re-applied whenever Dolphin reloads its controller settings (e.g. on boot).
void ApplyPadMapping()
{
  struct Bind { PadGroup group; const char* control; const char* input; };
  static const Bind binds[] = {
      {PadGroup::Buttons, "A", "A"},        {PadGroup::Buttons, "B", "B"},
      {PadGroup::Buttons, "X", "X"},        {PadGroup::Buttons, "Y", "Y"},
      {PadGroup::Buttons, "Z", "Z"},        {PadGroup::Buttons, "Start", "Start"},
      {PadGroup::MainStick, "Up", "MU"},    {PadGroup::MainStick, "Down", "MD"},
      {PadGroup::MainStick, "Left", "ML"},  {PadGroup::MainStick, "Right", "MR"},
      {PadGroup::CStick, "Up", "CU"},       {PadGroup::CStick, "Down", "CD"},
      {PadGroup::CStick, "Left", "CL"},     {PadGroup::CStick, "Right", "CR"},
      {PadGroup::DPad, "Up", "DU"},         {PadGroup::DPad, "Down", "DD"},
      {PadGroup::DPad, "Left", "DL"},       {PadGroup::DPad, "Right", "DR"},
      {PadGroup::Triggers, "L", "L"},       {PadGroup::Triggers, "R", "R"},
      {PadGroup::Triggers, "L-Analog", "LA"}, {PadGroup::Triggers, "R-Analog", "RA"},
  };
  bool changed = false;
  for (const Bind& bind : binds)
  {
    for (auto& control : Pad::GetGroup(0, bind.group)->controls)
    {
      if (control->name != bind.control)
        continue;
      const std::string expr = std::string("`Web/0/Pad:") + bind.input + "`";
      if (control->control_ref->GetExpression() != expr)
      {
        control->control_ref->SetExpression(expr);
        changed = true;
      }
    }
  }
  if (changed)
    Pad::GetConfig()->GetController(0)->UpdateReferences(g_controller_interface);
}

bool AlertHandler(const char* caption, const char* text, bool, Common::MsgType)
{
  std::fprintf(stderr, "[dolphin alert] %s: %s\n", caption, text);
  // Real Wii Remotes go through hidapi/libusb, which do not exist here; not worth a pop-up.
  if (!std::strstr(text, "hidapi"))
    gcw_notify("alert", text);
  return true;
}

void StopCore()
{
  auto& system = Core::System::GetInstance();
  if (Core::IsUninitialized(system))
    return;
  Core::Stop(system);
  while (!Core::IsUninitialized(system))
  {
    Core::HostDispatchJobs(system);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  Core::Shutdown(system);
}

void Boot(const std::string& path)
{
  auto& system = Core::System::GetInstance();
  StopCore();
  // A fresh start for the page's frame hand-shake (see shared.h).
  gcw::g_shared.frames_done.store(gcw::g_shared.frames_sent.load());
  gcw::g_shared.sw_ack.store(gcw::g_shared.sw_seq.load());
  gcw::g_shared.abort_wait.store(0);
  ApplyOptions();
  WindowSystemInfo wsi;
  wsi.type = WindowSystemType::Headless;
  auto boot = BootParameters::GenerateFromFile(path);
  if (!boot)
  {
    gcw_notify("error", "Dolphin did not recognise this file.");
    return;
  }
  if (!BootManager::BootCore(system, std::move(boot), wsi))
  {
    gcw_notify("error", "Dolphin could not boot this file.");
    return;
  }
  gcw_notify("booted", path.c_str());
}

void HandleCommand(const std::string& cmd)
{
  if (cmd.rfind("boot ", 0) == 0)
    Boot(cmd.substr(5));
  else if (cmd == "stop")
    StopCore();
  else if (cmd == "web-save-state" || cmd == "web-load-state")
    State::RunWebStateOperation(Core::System::GetInstance(), cmd == "web-load-state");
  else if (cmd.rfind("savestate ", 0) == 0)  // testing: save / load the whole emulator state to a file
    State::SaveAs(Core::System::GetInstance(), cmd.substr(10));
  else if (cmd.rfind("loadstate ", 0) == 0)
    State::LoadAs(Core::System::GetInstance(), cmd.substr(10));
  else if (cmd.rfind("set ", 0) == 0)
  {
    const size_t sp = cmd.find(' ', 4);
    if (sp == std::string::npos)
      return;
    const std::string key = cmd.substr(4, sp - 4), value = cmd.substr(sp + 1);
    if (key == "backend")
      s_opt.backend = value;
    else if (key == "cpu")
      s_opt.cpu_core = std::atoi(value.c_str());
    else if (key == "dualcore")
      s_opt.dual_core = std::atoi(value.c_str()) != 0;
    else if (key == "ir")
      s_opt.ir = std::max(1, std::atoi(value.c_str()));
    else if (key == "speed")
    {
      s_opt.speed = static_cast<float>(std::atof(value.c_str()));
      Config::SetBase(Config::MAIN_EMULATION_SPEED, s_opt.speed);   // takes effect while running
    }
  }
}
}  // namespace

int main()
{
  using namespace gcw;
  s_sw_buffers[0] = new uint8_t[SW_FB_MAX_W * SW_FB_MAX_H * 4]();
  s_sw_buffers[1] = new uint8_t[SW_FB_MAX_W * SW_FB_MAX_H * 4]();
  g_shared.sw_ptr[0] = reinterpret_cast<uint32_t>(s_sw_buffers[0]);
  g_shared.sw_ptr[1] = reinterpret_cast<uint32_t>(s_sw_buffers[1]);
  g_shared.core_state = 100;

  Common::RegisterMsgAlertHandler(AlertHandler);
  UICommon::SetUserDirectory("/user");
  gcw::RegisterWebGPUBackend();
  UICommon::Init();
  {
    auto* lm = Common::Log::LogManager::GetInstance();
    lm->SetConfigLogLevel(Common::Log::LogLevel::LWARNING);
    for (int i = 0; i < static_cast<int>(Common::Log::LogType::NUMBER_OF_LOGS); i++)
      lm->SetEnable(static_cast<Common::Log::LogType>(i), true);
    lm->EnableListener(Common::Log::LogListener::CONSOLE_LISTENER, true);
  }
  ApplyOptions();
  WritePadConfig();
  WindowSystemInfo wsi;
  wsi.type = WindowSystemType::Headless;
  UICommon::InitControllers(wsi);
  RegisterWebPad();

  auto& system = Core::System::GetInstance();
  gcw_notify("ready", "");

  auto last_stats = std::chrono::steady_clock::now();
  for (;;)
  {
    std::string cmd;
    {
      std::unique_lock lk(s_cmd_mutex);
      s_cmd_cv.wait_for(lk, std::chrono::milliseconds(20), [] { return !s_commands.empty(); });
      if (!s_commands.empty())
      {
        cmd = std::move(s_commands.front());
        s_commands.pop_front();
      }
    }
    if (!cmd.empty())
      HandleCommand(cmd);
    Core::HostDispatchJobs(system);

    const auto now = std::chrono::steady_clock::now();
    if (now - last_stats > std::chrono::milliseconds(250))
    {
      last_stats = now;
      RegisterWebPad();
      const bool none = Core::IsUninitialized(system);
      g_shared.core_state = none ? 100u : static_cast<uint32_t>(Core::GetState(system));
      g_shared.fps = none ? 0 : static_cast<float>(system.GetPerfMetrics().GetFPS());
      g_shared.vps = none ? 0 : static_cast<float>(system.GetPerfMetrics().GetVPS());
      g_shared.speed = none ? 0 : static_cast<float>(system.GetPerfMetrics().GetSpeed());
      ApplyPadMapping();
      {
        const GCPadStatus ps = Pad::GetStatus(0);  // what the console will read (shown on the page)
        g_shared.pad_seen_sticks = ps.stickX | (ps.stickY << 8) | (ps.substickX << 16) | (static_cast<u32>(ps.substickY) << 24);
        g_shared.pad_seen_rest = ps.triggerLeft | (ps.triggerRight << 8) | (static_cast<u32>(ps.button) << 16);
      }
      if (!none && Core::GetState(system) == Core::State::Running)
        g_shared.emu_seconds = static_cast<double>(system.GetCoreTiming().GetTicks()) /
                               system.GetSystemTimers().GetTicksPerSecond();
    }
    g_shared.host_alive++;
  }
}

// Profiling: mark the CPU thread as "waiting for the GPU thread" inside Fifo::FifoManager::SyncGPU.
namespace Fifo { class FifoManager; }
extern "C" void __real__ZN4Fifo11FifoManager7SyncGPUENS_13SyncGPUReasonEb(Fifo::FifoManager*, int, bool);
extern "C" void __wrap__ZN4Fifo11FifoManager7SyncGPUENS_13SyncGPUReasonEb(Fifo::FifoManager* self, int reason, bool may_move)
{
  const uint32_t prev = gcw::g_shared.ph_cpu;
  gcw::g_shared.ph_cpu = 3;
  __real__ZN4Fifo11FifoManager7SyncGPUENS_13SyncGPUReasonEb(self, reason, may_move);
  gcw::g_shared.ph_cpu = prev;
}
