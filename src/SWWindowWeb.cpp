// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu: replaces Dolphin's VideoBackends/Software/SWOGLWindow.cpp (which shows the software
// renderer's picture through OpenGL). Same class, but the finished frame is handed to the page.
#include "VideoBackends/Software/SWOGLWindow.h"

#include "Common/GL/GLContext.h"
#include "VideoBackends/Software/SWTexture.h"
#include "VideoCommon/AbstractTexture.h"

#include "shared.h"

namespace
{
class FakeContext final : public GLContext
{
public:
  FakeContext()
  {
    m_backbuffer_width = 640;
    m_backbuffer_height = 480;
  }
  bool IsHeadless() const override { return false; }
};
}  // namespace

SWOGLWindow::SWOGLWindow() = default;
SWOGLWindow::~SWOGLWindow() = default;

std::unique_ptr<SWOGLWindow> SWOGLWindow::Create(const WindowSystemInfo& wsi)
{
  auto window = std::unique_ptr<SWOGLWindow>(new SWOGLWindow());
  if (!window->Initialize(wsi))
    return nullptr;
  return window;
}

bool SWOGLWindow::IsHeadless() const
{
  return false;
}

bool SWOGLWindow::Initialize(const WindowSystemInfo&)
{
  m_gl_context = std::make_unique<FakeContext>();
  return true;
}

void SWOGLWindow::ShowImage(const AbstractTexture* image,
                            const MathUtil::Rectangle<int>& xfb_region)
{
  const SW::SWTexture* tex = static_cast<const SW::SWTexture*>(image);
  const u32 tw = tex->GetConfig().width, th = tex->GetConfig().height;
  int x = std::max(xfb_region.left, 0), y = std::max(xfb_region.top, 0);
  int w = std::min<int>(xfb_region.GetWidth(), tw - x), h = std::min<int>(xfb_region.GetHeight(), th - y);
  if (w <= 0 || h <= 0)
  {
    x = y = 0;
    w = tw;
    h = th;
  }
  gcw::PresentSoftwareFrame(tex->GetData(0, 0), tw, x, y, w, h);
}
