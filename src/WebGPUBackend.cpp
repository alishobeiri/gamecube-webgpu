// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu: a Dolphin video backend whose drawing is done by the page with WebGPU.
//
// This file is the emulator-side half. It plugs into Dolphin's VideoCommon the same way the Null
// and Software backends do, but instead of drawing it writes a compact description of every
// operation (textures, shader constants, vertices, draw state, clears, EFB copies, presentation)
// into a ring buffer inside the shared WebAssembly memory. web/gpu.js on the page reads the ring
// and replays it with WebGPU. Nothing is ever read back from the GPU.
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include <emscripten/threading.h>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Core/System.h"
#include "VideoBackends/Null/NullBoundingBox.h"
#include "VideoBackends/Null/PerfQuery.h"
#include "VideoCommon/AbstractFramebuffer.h"
#include "VideoCommon/AbstractGfx.h"
#include "VideoCommon/AbstractPipeline.h"
#include "VideoCommon/AbstractShader.h"
#include "VideoCommon/AbstractStagingTexture.h"
#include "VideoCommon/AbstractTexture.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/ConstantManager.h"
#include "VideoCommon/EFBInterface.h"
#include "VideoCommon/FramebufferManager.h"
#include "VideoCommon/GeometryShaderManager.h"
#include "VideoCommon/NativeVertexFormat.h"
#include "VideoCommon/PixelShaderManager.h"
#include "VideoCommon/Present.h"
#include "VideoCommon/TextureCacheBase.h"
#include "VideoCommon/VertexLoaderManager.h"
#include "VideoCommon/VertexManagerBase.h"
#include "VideoCommon/VertexShaderManager.h"
#include "VideoCommon/VideoBackendBase.h"
#include "VideoCommon/VideoCommon.h"
#include "VideoCommon/VideoConfig.h"

#include "shared.h"

namespace gcw
{
// ------------------------------------------------------------------ command ring
// Keep the opcode numbers in sync with web/gpu.js.
enum Op : u32
{
  OP_INIT = 1,
  OP_TEX_CREATE,
  OP_TEX_LOAD,
  OP_TEX_DESTROY,
  OP_TEX_COPY,
  OP_VS_CONST,
  OP_PS_CONST,
  OP_DRAW,
  OP_VIEWPORT,
  OP_SCISSOR,
  OP_CLEAR,
  OP_EFB_COPY,
  OP_PRESENT,
  OP_WRAP = 0xFFFFFFFFu,
};

constexpr u32 RING_WORDS = 12u * 1024u * 1024u;  // 48 MB
static u32 s_ring[RING_WORDS];
static std::recursive_mutex s_ring_mutex;

static u32* Reserve(u32 n)
{
  // One writer. Commands are never split: if one does not fit before the end of the ring, a WRAP
  // marker is written and the command starts again at word 0.
  u32 w = g_shared.cmd_w.load(std::memory_order_relaxed);
  for (;;)
  {
    const u32 r = g_shared.cmd_r.load(std::memory_order_acquire);
    if (w >= r)
    {
      if (w + n + 1 <= RING_WORDS)
        return &s_ring[w];
      if (n + 1 < r)
      {
        s_ring[w] = OP_WRAP;
        w = 0;
        g_shared.cmd_w.store(0, std::memory_order_release);
        return &s_ring[0];
      }
    }
    else if (w + n + 1 < r)
    {
      return &s_ring[w];
    }
    // Full: the page is behind. Wait for it (it wakes us when it advances cmd_r).
    const u32 prev = g_shared.ph_gpu;
    g_shared.ph_gpu = 3;
    emscripten_futex_wake(&g_shared.cmd_w, 1);
    emscripten_futex_wait(&g_shared.cmd_r, r, 4.0);
    g_shared.ph_gpu = prev;
  }
}

class Cmd
{
public:
  Cmd(Op op, u32 payload_words) : m_lock(s_ring_mutex)
  {
    m_n = payload_words + 2;
    m_p = Reserve(m_n);
    m_p[0] = op;
    m_p[1] = m_n;
  }
  ~Cmd()
  {
    const u32 w = static_cast<u32>(m_p - s_ring) + m_n;
    g_shared.cmd_w.store(w, std::memory_order_release);
    emscripten_futex_wake(&g_shared.cmd_w, 1);
  }
  void U(u32 v) { m_p[m_cur++] = v; }
  void I(s32 v) { m_p[m_cur++] = static_cast<u32>(v); }
  void F(float v) { std::memcpy(&m_p[m_cur++], &v, 4); }
  void Bytes(const void* data, size_t size)
  {
    const u32 words = static_cast<u32>((size + 3) / 4);
    if (words)
      m_p[m_cur + words - 1] = 0;
    std::memcpy(&m_p[m_cur], data, size);
    m_cur += words;
  }

private:
  std::unique_lock<std::recursive_mutex> m_lock;
  u32* m_p;
  u32 m_n;
  u32 m_cur = 2;
};
static u32 Words(size_t bytes)
{
  return static_cast<u32>((bytes + 3) / 4);
}

// ------------------------------------------------------------------ textures
static std::atomic<u32> s_next_texture_id{1};

class WebTexture final : public AbstractTexture
{
public:
  explicit WebTexture(const TextureConfig& config)
      : AbstractTexture(config), m_id(s_next_texture_id.fetch_add(1))
  {
    Cmd c(OP_TEX_CREATE, 6);
    c.U(m_id);
    c.U(config.width);
    c.U(config.height);
    c.U(config.levels);
    c.U(static_cast<u32>(config.format));
    c.U(config.flags);
  }
  ~WebTexture() override
  {
    Cmd c(OP_TEX_DESTROY, 1);
    c.U(m_id);
  }
  u32 Id() const { return m_id; }

  void CopyRectangleFromTexture(const AbstractTexture* src,
                                const MathUtil::Rectangle<int>& src_rect, u32 src_layer,
                                u32 src_level, const MathUtil::Rectangle<int>& dst_rect,
                                u32 dst_layer, u32 dst_level) override
  {
    Cmd c(OP_TEX_COPY, 12);
    c.U(m_id);
    c.U(static_cast<const WebTexture*>(src)->Id());
    c.I(src_rect.left);
    c.I(src_rect.top);
    c.I(src_rect.GetWidth());
    c.I(src_rect.GetHeight());
    c.U(src_level);
    c.I(dst_rect.left);
    c.I(dst_rect.top);
    c.I(dst_rect.GetWidth());
    c.I(dst_rect.GetHeight());
    c.U(dst_level);
  }
  void ResolveFromTexture(const AbstractTexture* src, const MathUtil::Rectangle<int>& rect,
                          u32 layer, u32 level) override
  {
  }
  void Load(u32 level, u32 width, u32 height, u32 row_length, const u8* buffer, size_t buffer_size,
            u32 layer) override
  {
    const u32 prev_ph = g_shared.ph_gpu;
    g_shared.ph_gpu = 2;
    struct Restore { u32 p; ~Restore() { g_shared.ph_gpu = p; } } restore{prev_ph};
    if (m_config.format != AbstractTextureFormat::RGBA8 || layer != 0 || width == 0 || height == 0)
      return;
    // Big uploads are cut into bands of rows so a single command never gets near the ring size.
    const u32 max_rows = std::max<u32>(1, (4u * 1024u * 1024u) / (row_length * 4));
    for (u32 y = 0; y < height; y += max_rows)
    {
      const u32 rows = std::min(max_rows, height - y);
      const size_t offset = static_cast<size_t>(y) * row_length * 4;
      const size_t size = (static_cast<size_t>(rows - 1) * row_length + width) * 4;
      if (offset + size > buffer_size)
        break;
      Cmd c(OP_TEX_LOAD, 7 + Words(size));
      c.U(m_id);
      c.U(level);
      c.U(width);
      c.U(rows);
      c.U(row_length);
      c.U(y);
      c.U(static_cast<u32>(size));
      c.Bytes(buffer + offset, size);
    }
  }

private:
  u32 m_id;
};

class WebStagingTexture final : public AbstractStagingTexture
{
public:
  WebStagingTexture(StagingTextureType type, const TextureConfig& config)
      : AbstractStagingTexture(type, config)
  {
    m_buf.resize(m_texel_size * config.width * config.height);
    m_map_pointer = reinterpret_cast<char*>(m_buf.data());
    m_map_stride = m_texel_size * config.width;
  }
  void CopyFromTexture(const AbstractTexture* src, const MathUtil::Rectangle<int>& src_rect,
                       u32 src_layer, u32 src_level,
                       const MathUtil::Rectangle<int>& dst_rect) override
  {
    m_needs_flush = true;
  }
  void CopyToTexture(const MathUtil::Rectangle<int>& src_rect, AbstractTexture* dst,
                     const MathUtil::Rectangle<int>& dst_rect, u32 dst_layer,
                     u32 dst_level) override
  {
    m_needs_flush = true;
  }
  bool Map() override { return true; }
  void Unmap() override {}
  void Flush() override { m_needs_flush = false; }

private:
  std::vector<u8> m_buf;
};

class WebFramebuffer final : public AbstractFramebuffer
{
public:
  WebFramebuffer(AbstractTexture* color, AbstractTexture* depth,
                 std::vector<AbstractTexture*> additional, AbstractTextureFormat color_format,
                 AbstractTextureFormat depth_format, u32 width, u32 height, u32 layers, u32 samples)
      : AbstractFramebuffer(color, depth, std::move(additional), color_format, depth_format, width,
                            height, layers, samples)
  {
  }
};

class WebShader final : public AbstractShader
{
public:
  explicit WebShader(ShaderStage stage) : AbstractShader(stage) {}
};
class WebPipeline final : public AbstractPipeline
{
};

// ------------------------------------------------------------------ gfx
class WebGfx final : public AbstractGfx
{
public:
  bool IsHeadless() const override { return false; }
  bool SupportsUtilityDrawing() const override { return false; }

  std::unique_ptr<AbstractTexture> CreateTexture(const TextureConfig& config,
                                                 std::string_view name) override
  {
    return std::make_unique<WebTexture>(config);
  }
  std::unique_ptr<AbstractStagingTexture>
  CreateStagingTexture(StagingTextureType type, const TextureConfig& config) override
  {
    return std::make_unique<WebStagingTexture>(type, config);
  }
  std::unique_ptr<AbstractFramebuffer>
  CreateFramebuffer(AbstractTexture* color, AbstractTexture* depth,
                    std::vector<AbstractTexture*> additional) override
  {
    if (!AbstractFramebuffer::ValidateConfig(color, depth, additional))
      return nullptr;
    const AbstractTexture* either = color ? color : depth;
    return std::make_unique<WebFramebuffer>(
        color, depth, std::move(additional),
        color ? color->GetFormat() : AbstractTextureFormat::Undefined,
        depth ? depth->GetFormat() : AbstractTextureFormat::Undefined, either->GetWidth(),
        either->GetHeight(), either->GetLayers(), either->GetSamples());
  }
  std::unique_ptr<AbstractShader> CreateShaderFromSource(ShaderStage stage, std::string_view source,
                                                         VideoCommon::ShaderIncluder* includer,
                                                         std::string_view name) override
  {
    return std::make_unique<WebShader>(stage);
  }
  std::unique_ptr<AbstractShader> CreateShaderFromBinary(ShaderStage stage, const void* data,
                                                         size_t length,
                                                         std::string_view name) override
  {
    return std::make_unique<WebShader>(stage);
  }
  std::unique_ptr<NativeVertexFormat>
  CreateNativeVertexFormat(const PortableVertexDeclaration& vtx_decl) override
  {
    return std::make_unique<NativeVertexFormat>(vtx_decl);
  }
  std::unique_ptr<AbstractPipeline> CreatePipeline(const AbstractPipelineConfig& config,
                                                   const void* cache_data,
                                                   size_t cache_data_length) override
  {
    return std::make_unique<WebPipeline>();
  }
  SurfaceInfo GetSurfaceInfo() const override
  {
    return {640, 480, 1.0f, AbstractTextureFormat::RGBA8};
  }

  void SetTexture(u32 index, const AbstractTexture* texture) override
  {
    if (index < 8)
      m_textures[index] = texture ? static_cast<const WebTexture*>(texture)->Id() : 0;
  }
  void SetSamplerState(u32 index, const SamplerState& state) override
  {
    if (index < 8)
    {
      m_tm0[index] = state.tm0.hex;
      m_tm1[index] = state.tm1.hex;
    }
  }
  void UnbindTexture(const AbstractTexture* texture) override
  {
    const u32 id = static_cast<const WebTexture*>(texture)->Id();
    for (u32& t : m_textures)
      if (t == id)
        t = 0;
  }
  void SetViewport(float x, float y, float width, float height, float near_depth,
                   float far_depth) override
  {
    Cmd c(OP_VIEWPORT, 6);
    c.F(x);
    c.F(y);
    c.F(width);
    c.F(height);
    c.F(near_depth);
    c.F(far_depth);
  }
  void SetScissorRect(const MathUtil::Rectangle<int>& rc) override
  {
    Cmd c(OP_SCISSOR, 4);
    c.I(rc.left);
    c.I(rc.top);
    c.I(rc.right);
    c.I(rc.bottom);
  }
  void ClearRegion(const MathUtil::Rectangle<int>& rc, bool color_enable, bool alpha_enable,
                   bool z_enable, u32 color, u32 z) override
  {
    Cmd c(OP_CLEAR, 9);
    c.I(rc.left);
    c.I(rc.top);
    c.I(rc.right);
    c.I(rc.bottom);
    c.U(color_enable);
    c.U(alpha_enable);
    c.U(z_enable);
    c.U(color);
    c.U(z & 0xFFFFFF);
  }
  void ShowImage(const AbstractTexture* texture, const MathUtil::Rectangle<int>& rc) override
  {
    {
      Cmd c(OP_PRESENT, 7);
      c.U(static_cast<const WebTexture*>(texture)->Id());
      c.I(rc.left);
      c.I(rc.top);
      c.I(rc.right);
      c.I(rc.bottom);
      c.U(texture->GetWidth());
      c.U(texture->GetHeight());
    }
    // Do not get more than two pictures ahead of what the page has actually shown.
    const u32 sent = g_shared.frames_sent.fetch_add(1) + 1;
    g_shared.ph_gpu = 4;
    for (int tries = 0; tries < 500 || g_shared.lockstep.load(); tries++)
    {
      const u32 done = g_shared.frames_done.load(std::memory_order_acquire);
      if (static_cast<s32>(sent - done) <= (g_shared.lockstep.load() ? 0 : 2) ||
          g_shared.abort_wait.load())
        break;
      emscripten_futex_wait(&g_shared.frames_done, done, 4.0);
    }
    g_shared.ph_gpu = 0;
  }

  u32 m_textures[8] = {};
  u32 m_tm0[8] = {};
  u32 m_tm1[8] = {};
};

class WebEFBInterface final : public EFBInterfaceBase
{
  // Reading pixels back from the GPU would have to block on the page; not supported.
  void ReinterpretPixelData(FramebufferManager*, EFBReinterpretType) override {}
  void PokeColor(FramebufferManager*, u16, u16, u32) override {}
  void PokeDepth(FramebufferManager*, u16, u16, u32) override {}
  u32 PeekColorInternal(FramebufferManager*, u16, u16) override { return 0; }
  u32 PeekDepthInternal(FramebufferManager*, u16, u16) override { return 0; }
};

// ------------------------------------------------------------------ texture cache (EFB copies)
class WebTextureCache final : public TextureCacheBase
{
protected:
  void CopyEFB(AbstractStagingTexture* dst, FramebufferManager*, const EFBCopyParams& params,
               u32 native_width, u32 bytes_per_row, u32 num_blocks_y, u32 memory_stride,
               const MathUtil::Rectangle<int>& src_rect, bool scale_by_half, bool linear_filter,
               float y_scale, float gamma, bool clamp_top, bool clamp_bottom,
               const std::array<u32, 3>& filter_coefficients) override
  {
    // EFB copy to emulated RAM needs a GPU read-back: not supported (copies to textures are).
  }

  void CopyEFBToCacheEntry(RcTcacheEntry& entry, bool is_depth_copy,
                           const MathUtil::Rectangle<int>& src_rect, bool scale_by_half,
                           bool linear_filter, EFBCopyFormat dst_format, bool is_intensity,
                           float gamma, bool clamp_top, bool clamp_bottom,
                           const std::array<u32, 3>& filter_coefficients) override
  {
    Cmd c(OP_EFB_COPY, 16);
    c.U(static_cast<const WebTexture*>(entry->texture.get())->Id());
    c.U(is_depth_copy);
    c.I(src_rect.left);
    c.I(src_rect.top);
    c.I(src_rect.right);
    c.I(src_rect.bottom);
    c.U(scale_by_half);
    c.U(linear_filter);
    c.U(static_cast<u32>(dst_format));
    c.U(is_intensity);
    c.F(gamma);
    c.U((clamp_top ? 1 : 0) | (clamp_bottom ? 2 : 0));
    c.U(filter_coefficients[0]);
    c.U(filter_coefficients[1]);
    c.U(filter_coefficients[2]);
    c.U(bpmem.zcontrol.pixel_format == PixelFormat::RGBA6_Z24);
  }
};

// ------------------------------------------------------------------ vertex manager (draws)
class WebVertexManager final : public VertexManagerBase
{
protected:
  void CommitBuffer(u32 num_vertices, u32 vertex_stride, u32 num_indices, u32* out_base_vertex,
                    u32* out_base_index) override
  {
    m_num_vertices = num_vertices;
    *out_base_vertex = 0;
    *out_base_index = 0;
  }

  void UploadUniforms() override
  {
    auto& system = Core::System::GetInstance();
    auto& vsm = system.GetVertexShaderManager();
    auto& psm = system.GetPixelShaderManager();
    if (vsm.dirty || m_force_constants)
    {
      Cmd c(OP_VS_CONST, 1 + Words(sizeof(VertexShaderConstants)));
      c.U(sizeof(VertexShaderConstants));
      c.Bytes(&vsm.constants, sizeof(VertexShaderConstants));
      vsm.dirty = false;
    }
    if (psm.dirty || m_force_constants)
    {
      Cmd c(OP_PS_CONST, 1 + Words(sizeof(PixelShaderConstants)));
      c.U(sizeof(PixelShaderConstants));
      c.Bytes(&psm.constants, sizeof(PixelShaderConstants));
      psm.dirty = false;
    }
    system.GetGeometryShaderManager().dirty = false;
    m_force_constants = false;
  }

  void DrawCurrentBatch(u32 base_index, u32 num_indices, u32 base_vertex) override
  {
    struct Mark { Mark() { g_shared.ph_gpu = 1; } ~Mark() { g_shared.ph_gpu = 0; } } mark;
    const PortableVertexDeclaration& decl =
        VertexLoaderManager::GetCurrentVertexFormat()->GetVertexDeclaration();
    const u32 stride = static_cast<u32>(decl.stride);
    const size_t vbytes = static_cast<size_t>(m_num_vertices) * stride;
    const size_t ibytes = static_cast<size_t>(num_indices) * 2;
    if (num_indices == 0 || m_num_vertices == 0)
      return;
    const auto* gfx = static_cast<const WebGfx*>(g_gfx.get());

    Cmd c(OP_DRAW, 9 + 15 + 24 + Words(vbytes) + Words(ibytes));
    c.U(static_cast<u32>(m_current_primitive_type));
    c.U(m_current_uber_pipeline_config.rasterization_state.hex);
    c.U(m_current_uber_pipeline_config.depth_state.hex);
    c.U(m_current_uber_pipeline_config.blending_state.hex);
    c.U(m_current_uber_pipeline_config.ps_uid.GetUidData()->per_pixel_depth);
    c.U(stride);
    c.U(m_num_vertices);
    c.U(num_indices);
    c.U(static_cast<u32>(UsedTextures().m_val));
    // 15 attributes, each: bit0 enable, bit1 integer, bits 4-7 type, 8-11 components, 16+ offset
    const auto attr = [&c](const AttributeFormat& a) {
      c.U((a.enable ? 1u : 0u) | (a.integer ? 2u : 0u) | (static_cast<u32>(a.type) << 4) |
          (static_cast<u32>(a.components) << 8) | (static_cast<u32>(a.offset) << 16));
    };
    attr(decl.position);
    attr(decl.posmtx);
    for (const auto& a : decl.normals)
      attr(a);
    for (const auto& a : decl.colors)
      attr(a);
    for (const auto& a : decl.texcoords)
      attr(a);
    for (u32 t : gfx->m_textures)
      c.U(t);
    for (u32 t : gfx->m_tm0)
      c.U(t);
    for (u32 t : gfx->m_tm1)
      c.U(t);
    c.Bytes(m_base_buffer_pointer, vbytes);
    c.Bytes(m_cpu_index_buffer.data(), ibytes);
  }

private:
  u32 m_num_vertices = 0;
  bool m_force_constants = true;
};

// ------------------------------------------------------------------ backend
class WebGPUVideoBackend final : public VideoBackendBase
{
public:
  static constexpr const char* CONFIG_NAME = "WebGPU";
  std::string GetConfigName() const override { return CONFIG_NAME; }
  std::string GetDisplayName() const override { return "WebGPU (browser)"; }

  void InitBackendInfo(const WindowSystemInfo& wsi) override
  {
    g_backend_info = {};
    g_backend_info.api_type = APIType::Nothing;
    g_backend_info.MaxTextureSize = 8192;
    g_backend_info.bUsesLowerLeftOrigin = false;
    g_backend_info.bSupportsDualSourceBlend = (g_shared.gpu_caps & 1) != 0;
    g_backend_info.bSupportsPrimitiveRestart = false;  // plain triangle lists
    g_backend_info.bSupportsEarlyZ = true;
    g_backend_info.bSupportsBindingLayout = true;
    g_backend_info.bSupportsClipControl = true;       // depth 0..1
    g_backend_info.bSupportsDepthClamp = false;
    g_backend_info.bSupportsReversedDepthRange = false;
    g_backend_info.bSupportsLogicOp = false;          // WebGPU has no logic ops
    g_backend_info.bSupportsCopyToVram = true;        // EFB copies stay on the GPU
    g_backend_info.bSupportsBitfield = true;
    g_backend_info.bSupportsDynamicSamplerIndexing = false;
    g_backend_info.bSupportsPartialMultisampleResolve = true;
    g_backend_info.Adapters.clear();
    g_backend_info.AAModes = {1};
  }

  bool Initialize(const WindowSystemInfo& wsi) override
  {
    g_shared.cmd_ptr = static_cast<u32>(reinterpret_cast<uintptr_t>(&s_ring[0]));
    g_shared.cmd_words = RING_WORDS;
    // The picture buffers are created from the active settings, so bring those up to date first
    // (otherwise the internal resolution multiplier chosen on the page is ignored).
    g_Config.Refresh();
    UpdateActiveConfig();
    if (!InitializeShared(std::make_unique<WebGfx>(), std::make_unique<WebVertexManager>(),
                          std::make_unique<Null::PerfQuery>(),
                          std::make_unique<Null::NullBoundingBox>(),
                          std::make_unique<WebEFBInterface>(), std::make_unique<WebTextureCache>()))
    {
      return false;
    }
    Cmd c(OP_INIT, 5);
    c.U(g_framebuffer_manager->GetEFBWidth());
    c.U(g_framebuffer_manager->GetEFBHeight());
    c.U(g_framebuffer_manager->GetEFBScale());
    c.U(sizeof(VertexShaderConstants));
    c.U(sizeof(PixelShaderConstants));
    return true;
  }

  void Shutdown() override { ShutdownShared(); }
};

void RegisterWebGPUBackend()
{
  g_shared.cmd_ptr = static_cast<u32>(reinterpret_cast<uintptr_t>(&s_ring[0]));
  g_shared.cmd_words = RING_WORDS;
  // Dolphin's list of backends is fixed at build time; adding ours at run time avoids patching it.
  auto& backends = const_cast<std::vector<std::unique_ptr<VideoBackendBase>>&>(
      VideoBackendBase::GetAvailableBackends());
  for (const auto& b : backends)
    if (b->GetConfigName() == WebGPUVideoBackend::CONFIG_NAME)
      return;
  backends.push_back(std::make_unique<WebGPUVideoBackend>());
}
}  // namespace gcw
