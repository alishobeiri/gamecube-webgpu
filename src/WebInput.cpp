// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu: a Dolphin input device ("Web/0/Pad") whose buttons are read from shared memory that
// the page fills in from the keyboard / on-screen buttons.
#include <memory>
#include <string>

#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/ControllerInterface/CoreDevice.h"

#include "shared.h"

namespace
{
const char* const s_names[gcw::PAD_COUNT] = {"A",  "B",  "X",  "Y",  "Z",  "Start", "L",
                                             "R",  "DU", "DD", "DL", "DR", "MU",    "MD",
                                             "ML", "MR", "CU", "CD", "CL", "CR", "LA", "RA"};

class WebPad final : public ciface::Core::Device
{
public:
  class Button final : public Input
  {
  public:
    explicit Button(int index) : m_index(index) {}
    std::string GetName() const override { return s_names[m_index]; }
    ControlState GetState() const override { return gcw::g_shared.pad[m_index]; }

  private:
    int m_index;
  };

  WebPad()
  {
    for (int i = 0; i < gcw::PAD_COUNT; i++)
      AddInput(new Button(i));
  }
  std::string GetName() const override { return "Pad"; }
  std::string GetSource() const override { return "Web"; }
};
}  // namespace

namespace gcw
{
void RegisterWebPad()
{
  for (const std::string& s : g_controller_interface.GetAllDeviceStrings())
  {
    if (s == "Web/0/Pad")
      return;
  }
  g_controller_interface.AddDevice(std::make_shared<WebPad>());
}
}  // namespace gcw
