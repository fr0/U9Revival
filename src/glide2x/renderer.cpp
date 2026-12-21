#include "glide2x/shader_cache.h"
#include "glide2x/renderer.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

#include "core/config.h"
#include "core/crash_log.h"
#include "core/log.h"
#include "core/hotkey.h"
#include "glide2x/camera_patch.h"
#include "glide2x/d3d_account.h"
#include "glide2x/frame_trace.h"
#include "glide2x/pop_trace.h"
#include "glide2x/quest_log.h"
#include "glide2x/quick_save.h"
#include "glide2x/rest_trace.h"
#include "glide2x/combat_load.h"
#include "glide2x/shield.h"
#include "glide2x/shaders.h"
#include "glide2x/window_input.h"

namespace u9r::glide {
namespace {

constexpr UINT kVbBytes = 4u << 20;

struct Res {
  int w, h;
};
// GrScreenResolution_t, GR_RESOLUTION_320x200 = 0 ... 2048x2048 = 0x17.
constexpr Res kResolutions[] = {{320, 200},   {320, 240},   {400, 256},   {512, 384},   {640, 200},   {640, 350},
                                {640, 400},   {640, 480},   {800, 600},   {960, 720},   {856, 480},   {512, 256},
                                {1024, 768},  {1280, 1024}, {1600, 1200}, {400, 300},   {1152, 864},  {1280, 960},
                                {1600, 1024}, {1792, 1344}, {1856, 1392}, {1920, 1440}, {2048, 1536}, {2048, 2048}};

D3D11_BLEND blend_factor(int f, bool src, bool alpha) {
  switch (f) {
    case GR_BLEND_ZERO: return D3D11_BLEND_ZERO;
    case GR_BLEND_SRC_ALPHA: return D3D11_BLEND_SRC_ALPHA;
    case GR_BLEND_SRC_COLOR:
      if (src) return alpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_DEST_COLOR;
      return alpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
    case GR_BLEND_DST_ALPHA: return D3D11_BLEND_DEST_ALPHA;
    case GR_BLEND_ONE: return D3D11_BLEND_ONE;
    case GR_BLEND_ONE_MINUS_SRC_ALPHA: return D3D11_BLEND_INV_SRC_ALPHA;
    case GR_BLEND_ONE_MINUS_SRC_COLOR:
      if (src) return alpha ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_INV_DEST_COLOR;
      return alpha ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_INV_SRC_COLOR;
    case GR_BLEND_ONE_MINUS_DST_ALPHA: return D3D11_BLEND_INV_DEST_ALPHA;
    case GR_BLEND_ALPHA_SATURATE:
      // As destination factor this is PREFOG_COLOR; the post-fog color is the closest we have.
      if (src) return D3D11_BLEND_SRC_ALPHA_SAT;
      return alpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
    default: return D3D11_BLEND_ONE;
  }
}

// W-buffer depth is stored as 1/w (reversed: larger is nearer), so the comparison flips.
int reverse_cmp(int f) {
  switch (f) {
    case GR_CMP_LESS: return GR_CMP_GREATER;
    case GR_CMP_LEQUAL: return GR_CMP_GEQUAL;
    case GR_CMP_GREATER: return GR_CMP_LESS;
    case GR_CMP_GEQUAL: return GR_CMP_LEQUAL;
    default: return f;
  }
}

bool plausible(const GrVertex& v) {
  auto in = [](float f, float lo, float hi) { return std::isfinite(f) && f >= lo && f <= hi; };
  return in(v.x, -8192, 8192) && in(v.y, -8192, 8192) && in(v.oow, 1e-7f, 64.0f) && in(v.r, -1, 256) &&
         in(v.g, -1, 256) && in(v.b, -1, 256) && in(v.a, -1, 256);
}

Microsoft::WRL::ComPtr<ID3DBlob> compile(const char* src, size_t len, const char* entry, const char* target,
                                         const D3D_SHADER_MACRO* defines = nullptr) {
  Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
  HRESULT hr = u9r::shader_cache::compile(src, len, "u9r", defines, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                          &code, &errors);
  if (FAILED(hr)) {
    U9R_LOG("d3d11: shader %s failed: %s", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
    return nullptr;
  }
  return code;
}

}  // namespace

// u9.exe's foreground window is its OFC frame (OFCBlackWindowClass), not the window Glide renders to,
// so hotkeys check the owning process like screenshot_poll does.
bool key_down_in_game(int code) { return hotkey_held(code); }

// The world map is a modal gump (vtable 0x7539b0, ctors 0x5cff50 / 0x5d00f0) that, unlike the books
// (journal class), takes no capture: the camera keeps its normal branch, so the paused world is drawn
// as usual around and behind it. Its ctor sets [0x13259c8], and 0x5cfce0 then submits only the modal
// gump's sprite (the HUD bars still show: their sprites stay in the camera layer lists, user shot
// 2026-11-30). journal_live.cpp routes them to the blurred background layer by sprite node.
bool map_open() {
  const auto* modal = *reinterpret_cast<const uintptr_t* const*>(uintptr_t(0x1325a58));
  return modal && *modal == 0x7539b0;
}

// Never destroyed: releasing D3D/DXGI objects from DLL_PROCESS_DETACH (under the loader lock)
// can deadlock and leave u9.exe running after exit. grGlideShutdown releases the GPU resources.
void* g_renderdoc_trigger = nullptr;  // RenderDoc TriggerCapture ([Debug] RenderDoc).
void renderdoc_capture() {
  if (g_renderdoc_trigger) reinterpret_cast<void(__cdecl*)()>(g_renderdoc_trigger)();
}

Renderer& renderer() {
  static Renderer* r = new Renderer;
  return *r;
}

bool Renderer::init_device() {
  if (device_) return true;
  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifdef _DEBUG
  flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
  // [Debug] RenderDoc: its 32-bit hook must be loaded before the device exists; captures with its
  // default key (Print Screen) go to %TEMP%\RenderDoc.
  if (config().renderdoc && !GetModuleHandleW(L"renderdoc.dll")) {
    const HMODULE rd = LoadLibraryW(LR"(C:\Program Files\RenderDoc\x86\renderdoc.dll)");
    // In-application API (renderdoc_app.h, RENDERDOC_API_1_1_2 = 10102): entry 11 is
    // SetCaptureFilePathTemplate, entry 15 TriggerCapture (both __cdecl). Print Screen did not reach
    // RenderDoc's own key polling in game, so the screenshot key triggers a capture too.
    using GetApiFn = int(__cdecl*)(int, void**);
    const auto get_api = rd ? reinterpret_cast<GetApiFn>(GetProcAddress(rd, "RENDERDOC_GetAPI")) : nullptr;
    void** api = nullptr;
    if (get_api && get_api(10102, reinterpret_cast<void**>(&api)) && api) {
      reinterpret_cast<void(__cdecl*)(const char*)>(api[11])(U9R_SOURCE_DIR "/re/captures/u9");
      g_renderdoc_trigger = api[15];
    }
    U9R_LOG("renderdoc: %s", g_renderdoc_trigger ? "loaded (the screenshot key also captures, into re/captures)"
                                                 : "x86 renderdoc.dll or its API not found");
  }
  D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, &level, 1, D3D11_SDK_VERSION,
                                 &device_, nullptr, &ctx_);
  if (FAILED(hr)) {
    U9R_LOG("d3d11: D3D11CreateDevice failed (0x%08lx)", hr);
    return false;
  }
  Com<IDXGIDevice> dxgi_device;
  Com<IDXGIAdapter> adapter;
  device_.As(&dxgi_device);
  dxgi_device->GetAdapter(&adapter);
  adapter->GetParent(IID_PPV_ARGS(&factory_));
  DXGI_ADAPTER_DESC ad{};
  adapter->GetDesc(&ad);
  U9R_LOG("d3d11: device on %ls", ad.Description);
  if (config().memory_map) d3d_account::install(device_.Get());

  auto vs = compile(kShaderSource, sizeof(kShaderSource) - 1, "vs_main", "vs_5_0");
  auto ps = compile(kShaderSource, sizeof(kShaderSource) - 1, "ps_main", "ps_5_0");
  const D3D_SHADER_MACRO per_sample[] = {{"PER_SAMPLE", "1"}, {nullptr, nullptr}};
  auto pss = compile(kShaderSource, sizeof(kShaderSource) - 1, "ps_main", "ps_5_0", per_sample);
  auto psb = compile(kShaderSource, sizeof(kShaderSource) - 1, "ps_backdrop", "ps_5_0");
  auto vsw = compile(kShaderSource, sizeof(kShaderSource) - 1, "vs_water", "vs_5_0");
  if (vsw) device_->CreateVertexShader(vsw->GetBufferPointer(), vsw->GetBufferSize(), nullptr, &vs_water_);
  auto vsr = compile(kShaderSource, sizeof(kShaderSource) - 1, "vs_res", "vs_5_0");
  if (vsr) {
    const D3D11_INPUT_ELEMENT_DESC le[] = {{"LIST", 0, DXGI_FORMAT_R32G32_UINT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    if (SUCCEEDED(device_->CreateInputLayout(le, 1, vsr->GetBufferPointer(), vsr->GetBufferSize(), &res_layout_)))
      device_->CreateVertexShader(vsr->GetBufferPointer(), vsr->GetBufferSize(), nullptr, &vs_res_);
  }
  auto vsp = compile(kPresentSource, sizeof(kPresentSource) - 1, "vs_present", "vs_5_0");
  auto psp = compile(kPresentSource, sizeof(kPresentSource) - 1, "ps_present", "ps_5_0");
  auto psl = compile(kPresentSource, sizeof(kPresentSource) - 1, "ps_lfb", "ps_5_0");
  auto psd = compile(kPresentSource, sizeof(kPresentSource) - 1, "ps_downsample", "ps_5_0");
  auto psc = compile(kPresentSource, sizeof(kPresentSource) - 1, "ps_copy", "ps_5_0");
  auto psk = compile(kPresentSource, sizeof(kPresentSource) - 1, "ps_lfb_pick", "ps_5_0");
  if (auto psu = compile(kPresentSource, sizeof(kPresentSource) - 1, "ps_upscale", "ps_5_0"))
    device_->CreatePixelShader(psu->GetBufferPointer(), psu->GetBufferSize(), nullptr, &ps_upscale_);
  if (!vs || !ps || !pss || !psb || !vsp || !psp || !psl || !psd || !psc || !psk) return false;
  device_->CreatePixelShader(psk->GetBufferPointer(), psk->GetBufferSize(), nullptr, &ps_lfb_pick_);
  device_->CreatePixelShader(pss->GetBufferPointer(), pss->GetBufferSize(), nullptr, &ps_sample_);
  device_->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps_backdrop_);
  device_->CreatePixelShader(psd->GetBufferPointer(), psd->GetBufferSize(), nullptr, &ps_downsample_);
  device_->CreatePixelShader(psc->GetBufferPointer(), psc->GetBufferSize(), nullptr, &ps_copy_);
  if (auto pssh = compile(kPresentSource, sizeof(kPresentSource) - 1, "ps_sharpen", "ps_5_0"))
    device_->CreatePixelShader(pssh->GetBufferPointer(), pssh->GetBufferSize(), nullptr, &ps_sharpen_);
  device_->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vs_);
  device_->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &ps_);
  device_->CreateVertexShader(vsp->GetBufferPointer(), vsp->GetBufferSize(), nullptr, &vs_present_);
  device_->CreatePixelShader(psp->GetBufferPointer(), psp->GetBufferSize(), nullptr, &ps_present_);
  device_->CreatePixelShader(psl->GetBufferPointer(), psl->GetBufferSize(), nullptr, &ps_lfb_);

  const D3D11_INPUT_ELEMENT_DESC layout[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Vertex, pos), D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Vertex, color), D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Vertex, st), D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, offsetof(Vertex, oow), D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 2, DXGI_FORMAT_R32_FLOAT, 0, offsetof(Vertex, fade), D3D11_INPUT_PER_VERTEX_DATA, 0},
  };
  device_->CreateInputLayout(layout, UINT(std::size(layout)), vs->GetBufferPointer(), vs->GetBufferSize(), &layout_);

  auto make_buffer = [&](UINT size, UINT bind, Com<ID3D11Buffer>& out) {
    D3D11_BUFFER_DESC d{size, D3D11_USAGE_DYNAMIC, bind, D3D11_CPU_ACCESS_WRITE, 0, 0};
    return SUCCEEDED(device_->CreateBuffer(&d, nullptr, &out));
  };
  fog_set_ = false;
  tex_arrays_on_ = config().texture_arrays;
  if (!make_buffer(kVbBytes, D3D11_BIND_VERTEX_BUFFER, vb_) ||
      !make_buffer(sizeof(DrawConstants), D3D11_BIND_CONSTANT_BUFFER, cb_draw_) ||
      !make_buffer(24 * 16, D3D11_BIND_CONSTANT_BUFFER, cb_fog_) ||
      !make_buffer(16, D3D11_BIND_CONSTANT_BUFFER, cb_present_) ||
      !make_buffer(16, D3D11_BIND_CONSTANT_BUFFER, cb_backdrop_) ||
      !make_buffer(16, D3D11_BIND_CONSTANT_BUFFER, cb_lfb_pick_) ||
      !make_buffer(sizeof(ip_cb_), D3D11_BIND_CONSTANT_BUFFER, cb_interp_)) {
    U9R_LOG("d3d11: buffer creation failed");
    return false;
  }
  {
    // Dynamic buffers start undefined; interpolation must read as off on every normal draw.
    D3D11_MAPPED_SUBRESOURCE m;
    std::memset(ip_cb_, 0, sizeof(ip_cb_));
    ip_interp_on_ = false;
    if (SUCCEEDED(ctx_->Map(cb_interp_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
      std::memcpy(m.pData, ip_cb_, sizeof(ip_cb_));
      ctx_->Unmap(cb_interp_.Get(), 0);
    }
  }

  D3D11_RASTERIZER_DESC rd{};
  rd.FillMode = D3D11_FILL_SOLID;
  rd.CullMode = D3D11_CULL_NONE;  // u9.exe never calls grCullMode
  rd.DepthClipEnable = FALSE;     // Glide has no near/far clipping; depth is clamped instead.
  device_->CreateRasterizerState(&rd, &raster_);

  D3D11_SAMPLER_DESC sd{};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  device_->CreateSamplerState(&sd, &point_clamp_);
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  device_->CreateSamplerState(&sd, &linear_clamp_);
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
  device_->CreateSamplerState(&sd, &linear_wrap_);

  D3D11_BLEND_DESC bd{};
  bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  device_->CreateBlendState(&bd, &opaque_);
  bd.RenderTarget[0].RenderTargetWriteMask = 0;
  device_->CreateBlendState(&bd, &depth_only_);
  auto& pm = bd.RenderTarget[0];
  pm.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  pm.BlendEnable = TRUE;
  pm.SrcBlend = pm.SrcBlendAlpha = D3D11_BLEND_ONE;
  pm.DestBlend = pm.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
  pm.BlendOp = pm.BlendOpAlpha = D3D11_BLEND_OP_ADD;
  device_->CreateBlendState(&bd, &premultiplied_);
  D3D11_DEPTH_STENCIL_DESC dd{};
  device_->CreateDepthStencilState(&dd, &no_depth_);

  texmem_.init(device_.Get());
  overlay_ready_ = overlay_.init(device_.Get());
  overlay_mode_ = config().overlay ? 1 : 0;
  if (!post_init()) U9R_LOG("d3d11: post-processing unavailable");
  if (!taa_init()) U9R_LOG("d3d11: temporal AA unavailable");
  uint8_t zero_fog[64] = {};
  fog_table(zero_fog);
  return true;
}

bool Renderer::create_targets(HWND hwnd) {
  release_targets();
  hwnd_ = hwnd;

  if (config().borderless) {
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
    SetWindowLongPtrW(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & ~(WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE | WS_EX_WINDOWEDGE));
    const RECT& m = mi.rcMonitor;
    SetWindowPos(hwnd, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
  }
  RECT rc{};
  GetClientRect(hwnd, &rc);
  UINT win_w = std::max<LONG>(rc.right - rc.left, 1), win_h = std::max<LONG>(rc.bottom - rc.top, 1);

  DXGI_SWAP_CHAIN_DESC1 sc{};
  sc.Width = win_w;
  sc.Height = win_h;
  sc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sc.SampleDesc.Count = 1;
  sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sc.BufferCount = 2;
  sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  Com<IDXGIFactory5> factory5;
  BOOL tearing = FALSE;
  if (SUCCEEDED(factory_.As(&factory5)) &&
      SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))) &&
      tearing) {
    sc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
  }
  allow_tearing_ = tearing != FALSE;
  Com<IDXGISwapChain1> sc1;
  HRESULT hr = factory_->CreateSwapChainForHwnd(device_.Get(), hwnd, &sc, nullptr, nullptr, &sc1);
  if (SUCCEEDED(hr)) hr = sc1.As(&swapchain_);
  if (FAILED(hr)) {
    U9R_LOG("d3d11: CreateSwapChainForHwnd failed (0x%08lx)", hr);
    return false;
  }
  factory_->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
  Com<ID3D11Texture2D> bb;
  swapchain_->GetBuffer(0, IID_PPV_ARGS(&bb));
  device_->CreateRenderTargetView(bb.Get(), nullptr, &backbuffer_rtv_);

  // Internal target: the game's aspect ratio at the window's full height (or width), so the 3D
  // scene renders at native resolution; the present pass only pillarboxes.
  scene_h_ = win_h;
  scene_w_ = UINT(std::lround(double(win_h) * game_w_ / game_h_));
  if (scene_w_ > win_w) {
    scene_w_ = win_w;
    scene_h_ = UINT(std::lround(double(win_w) * game_h_ / game_w_));
  }
  // The widescreen width is rounded to whole game pixels; fill the window instead of leaving 1-2 px bars.
  if (std::abs(double(scene_w_) / scene_h_ - double(win_w) / win_h) < 0.005 * win_w / win_h) {
    scene_w_ = win_w;
    scene_h_ = win_h;
  }
  present_vp_ = {float((win_w - scene_w_) / 2), float((win_h - scene_h_) / 2), float(scene_w_), float(scene_h_), 0, 1};
  RECT view{LONG(present_vp_.TopLeftX), LONG(present_vp_.TopLeftY), LONG(present_vp_.TopLeftX + scene_w_),
            LONG(present_vp_.TopLeftY + scene_h_)};
  set_input_mapping(hwnd, game_w_, game_h_, view);

  scale_ = config().internal_scale;
  rt_w_ = scene_w_ * scale_;
  rt_h_ = scene_h_ * scale_;
  if (scale_ == 1 && config().render_scale < 100) {  // below native: compose() scales the scene up
    rt_w_ = std::max<UINT>(UINT(std::lround(scene_w_ * config().render_scale / 100.0)), 1);
    rt_h_ = std::max<UINT>(UINT(std::lround(scene_h_ * config().render_scale / 100.0)), 1);
  }
  msaa_ = config().msaa;
  for (; msaa_ > 1; msaa_ /= 2) {
    UINT qc = 0, qd = 0;
    device_->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, msaa_, &qc);
    device_->CheckMultisampleQualityLevels(DXGI_FORMAT_D32_FLOAT, msaa_, &qd);
    if (qc && qd) break;
  }

  D3D11_TEXTURE2D_DESC td{};
  td.Width = rt_w_;
  td.Height = rt_h_;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = msaa_;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  device_->CreateTexture2D(&td, nullptr, &scene_);
  device_->CreateRenderTargetView(scene_.Get(), nullptr, &scene_rtv_);
  if (msaa_ > 1) device_->CreateShaderResourceView(scene_.Get(), nullptr, &scene_ms_srv_);
  td.SampleDesc.Count = 1;
  if (msaa_ > 1) {
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    device_->CreateTexture2D(&td, nullptr, &scene_resolve_);
    device_->CreateShaderResourceView(scene_resolve_.Get(), nullptr, &scene_srv_);
  } else {
    device_->CreateShaderResourceView(scene_.Get(), nullptr, &scene_srv_);
  }

  td.SampleDesc.Count = msaa_;
  // Typeless so post-processing can read the depth (post.cpp).
  td.Format = DXGI_FORMAT_R32_TYPELESS;
  td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
  device_->CreateTexture2D(&td, nullptr, &depth_);
  {
    D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = DXGI_FORMAT_D32_FLOAT;
    dv.ViewDimension = msaa_ > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
    device_->CreateDepthStencilView(depth_.Get(), &dv, &dsv_);
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    sv.ViewDimension = msaa_ > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(depth_.Get(), &sv, &depth_srv_);
    if (SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &world_depth_)))
      device_->CreateShaderResourceView(world_depth_.Get(), &sv, &world_depth_srv_);
    if (SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &water_depth_))) {
      device_->CreateDepthStencilView(water_depth_.Get(), &dv, &water_dsv_);
      device_->CreateShaderResourceView(water_depth_.Get(), &sv, &water_depth_srv_);
    }
    D3D11_TEXTURE2D_DESC wd = td;
    wd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    wd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(device_->CreateTexture2D(&wd, nullptr, &water_col_))) {
      device_->CreateRenderTargetView(water_col_.Get(), nullptr, &water_rtv_);
      device_->CreateShaderResourceView(water_col_.Get(), nullptr, &water_col_srv_);
    }
    if (SUCCEEDED(device_->CreateTexture2D(&wd, nullptr, &over_col_))) {
      device_->CreateRenderTargetView(over_col_.Get(), nullptr, &over_rtv_);
      device_->CreateShaderResourceView(over_col_.Get(), nullptr, &over_srv_);
    }
    water_deferred_ = true;  // Cleared with the scene's first depth clear.
  }
  post_targets();
  taa_targets();

  td.Width = scene_w_;
  td.Height = scene_h_;
  td.SampleDesc.Count = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  device_->CreateTexture2D(&td, nullptr, &ui_);
  device_->CreateRenderTargetView(ui_.Get(), nullptr, &ui_rtv_);
  device_->CreateShaderResourceView(ui_.Get(), nullptr, &ui_srv_);
  device_->CreateTexture2D(&td, nullptr, &ui_bg_tex_);
  device_->CreateRenderTargetView(ui_bg_tex_.Get(), nullptr, &ui_bg_rtv_);
  device_->CreateShaderResourceView(ui_bg_tex_.Get(), nullptr, &ui_bg_srv_);
  device_->CreateTexture2D(&td, nullptr, &final_);
  device_->CreateRenderTargetView(final_.Get(), nullptr, &final_rtv_);
  device_->CreateShaderResourceView(final_.Get(), nullptr, &final_srv_);
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  device_->CreateTexture2D(&td, nullptr, &backdrop_);
  device_->CreateShaderResourceView(backdrop_.Get(), nullptr, &backdrop_srv_);
  backdrop_valid_ = false;
  {
    const float params[4] = {1.0f / rt_w_, 1.0f / rt_h_, 0, 0};
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx_->Map(cb_backdrop_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
      std::memcpy(m.pData, params, sizeof(params));
      ctx_->Unmap(cb_backdrop_.Get(), 0);
    }
  }

  td.BindFlags = 0;
  td.Usage = D3D11_USAGE_STAGING;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  device_->CreateTexture2D(&td, nullptr, &readback_);

  td.Usage = D3D11_USAGE_DEFAULT;
  td.CPUAccessFlags = 0;
  td.Width = game_w_;
  td.Height = game_h_;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  device_->CreateTexture2D(&td, nullptr, &lfb_tex_);
  device_->CreateShaderResourceView(lfb_tex_.Get(), nullptr, &lfb_srv_);
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  device_->CreateTexture2D(&td, nullptr, &lfb_pick_);
  device_->CreateRenderTargetView(lfb_pick_.Get(), nullptr, &lfb_pick_rtv_);
  td.BindFlags = 0;
  td.Usage = D3D11_USAGE_STAGING;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  device_->CreateTexture2D(&td, nullptr, &lfb_pick_staging_);
  td.Usage = D3D11_USAGE_DEFAULT;
  td.CPUAccessFlags = 0;
  {
    const int params[4] = {int(scene_w_), int(scene_h_), game_w_, game_h_};
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx_->Map(cb_lfb_pick_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
      std::memcpy(m.pData, params, sizeof(params));
      ctx_->Unmap(cb_lfb_pick_.Get(), 0);
    }
  }
  lfb_read_.assign(size_t(game_w_) * game_h_, 0);
  lfb_write_.assign(size_t(game_w_) * game_h_, 0);

  if (!scene_rtv_ || !scene_srv_ || !dsv_ || !ui_srv_ || !final_srv_ || !readback_ || !lfb_srv_ ||
      !lfb_pick_rtv_ || !lfb_pick_staging_) {
    U9R_LOG("d3d11: render target creation failed");
    return false;
  }
  float black[4] = {0, 0, 0, 1};
  float clear[4] = {};
  ctx_->ClearRenderTargetView(scene_rtv_.Get(), black);
  ctx_->ClearRenderTargetView(ui_rtv_.Get(), clear);
  ctx_->ClearDepthStencilView(dsv_.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
  ui_used_ = false;
  U9R_LOG("d3d11: game %dx%d, window %p %ux%u, output %ux%u, scene %ux%u msaa %d, separate ui %d", game_w_, game_h_,
          static_cast<void*>(hwnd), win_w, win_h, scene_w_, scene_h_, rt_w_, rt_h_, msaa_, config().separate_ui);
  pipeline_bound_ = false;
  return true;
}

// A removed device (driver crash/TDR, driver update, GPU reset) cannot be recovered without every
// texture the game uploaded once through grTexDownloadMipMap, which is not kept on the CPU. Decided
// behavior (M13): log the reason once, write a minidump, tell the user and exit; saves on disk are
bool Renderer::video_memory(uint64_t& local, uint64_t& budget, uint64_t& nonlocal) const {
  if (!device_) return false;
  Com<IDXGIDevice> dxgi_device;
  Com<IDXGIAdapter> adapter;
  Com<IDXGIAdapter3> adapter3;
  if (FAILED(device_.As(&dxgi_device)) || FAILED(dxgi_device->GetAdapter(&adapter)) || FAILED(adapter.As(&adapter3)))
    return false;
  DXGI_QUERY_VIDEO_MEMORY_INFO l{}, n{};
  if (FAILED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &l))) return false;
  adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &n);
  local = l.CurrentUsage;
  budget = l.Budget;
  nonlocal = n.CurrentUsage;
  return true;
}

// untouched. Without this the screen stayed black and every frame logged a failed Present.
void Renderer::device_lost(HRESULT hr) {
  const HRESULT reason = device_ ? device_->GetDeviceRemovedReason() : E_FAIL;
  U9R_LOG("d3d11: device lost (0x%08lx, removed reason 0x%08lx): writing minidump and exiting", hr, reason);
  crash_log::write_dump(L"device_lost_");
  ClipCursor(nullptr);
  while (ShowCursor(TRUE) < 0) {
  }
  char text[512];
  std::snprintf(text, sizeof(text),
                "The graphics device was lost (driver reset or crash, error 0x%08lX / reason 0x%08lX).\n\n"
                "Ultima IX will close now. Your saved games are not affected; progress since the last save is lost.\n\n"
                "Details: u9revival.log and the u9revival_device_lost_*.dmp file in the game folder.",
                static_cast<unsigned long>(hr), static_cast<unsigned long>(reason));
  // On its own thread, and the game window is left alone: a MessageBox on the game thread pumps the
  // game window's messages, and minimizing it sends WM_ACTIVATE synchronously; either way u9.exe
  // reacts to the deactivation with grSstWinClose inside this call (TDR tests 2026-11-17).
  static char s_text[512];
  std::memcpy(s_text, text, sizeof(s_text));
  if (HANDLE t = CreateThread(
          nullptr, 0,
          [](void*) -> DWORD {
            MessageBoxA(nullptr, s_text, "U9 Revival", MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
            return 0;
          },
          nullptr, 0, nullptr)) {
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
  }
  U9R_LOG("d3d11: exiting after device loss");
  TerminateProcess(GetCurrentProcess(), 1);
}

void Renderer::release_targets() {
  if (ctx_) {
    ctx_->ClearState();
    ctx_->Flush();
  }
  backbuffer_rtv_.Reset();
  swapchain_.Reset();
  scene_.Reset();
  scene_rtv_.Reset();
  scene_resolve_.Reset();
  scene_srv_.Reset();
  ui_.Reset();
  ui_rtv_.Reset();
  ui_srv_.Reset();
  ui_bg_tex_.Reset(), ui_bg_rtv_.Reset(), ui_bg_srv_.Reset();
  final_.Reset();
  final_rtv_.Reset();
  final_srv_.Reset();
  depth_.Reset();
  dsv_.Reset();
  depth_srv_.Reset();
  world_depth_srv_.Reset();
  world_depth_.Reset();
  water_dsv_.Reset(), water_rtv_.Reset(), water_depth_srv_.Reset(), water_col_srv_.Reset();
  water_depth_.Reset(), water_col_.Reset();
  over_rtv_.Reset(), over_srv_.Reset(), over_col_.Reset();
  over_drawn_ = false;
  water_deferred_ = false;
  world_depth_saved_ = false;
  scene_ms_srv_.Reset();
  post_.Reset();
  post_rtv_.Reset();
  post_srv_.Reset();
  taa_hist_[0] = taa_hist_[1] = FxTarget{};
  taa_hist_valid_ = false;
  ao_[0] = AoTargets{};
  ao_[1] = AoTargets{};
  sky_tex_.Reset();
  sky_srv_.Reset();
  fx_rays_ = FxTarget{};
  fx_rays2_ = FxTarget{};
  fx_gi_col_ = fx_ssr_ = FxTarget{};
  for (int i = 0; i < 2; ++i) fx_b1_[i] = fx_b2_[i] = fx_gi_[i] = FxTarget{};
  readback_.Reset();
  lfb_pick_.Reset();
  lfb_pick_rtv_.Reset();
  lfb_pick_staging_.Reset();
  backdrop_.Reset();
  backdrop_srv_.Reset();
  lfb_tex_.Reset();
  lfb_srv_.Reset();
  pipeline_bound_ = false;
}

bool Renderer::open(HWND hwnd, int resolution, int refresh, int color_format, int origin) {
  if (!hwnd) hwnd = GetActiveWindow();
  if (!hwnd) {
    U9R_LOG("glide: grSstWinOpen without a window");
    return false;
  }
  if (resolution >= 0 && resolution < int(std::size(kResolutions))) {
    game_w_ = kResolutions[resolution].w;
    game_h_ = kResolutions[resolution].h;
    int w, h;
    if (resolution == 10 && camera::custom_game_size(w, h)) {
      game_w_ = w;
      game_h_ = h;
      U9R_LOG("glide: custom game size %dx%d", w, h);
    }
  } else {
    U9R_LOG("glide: unsupported resolution %d, using 640x480", resolution);
    game_w_ = 640;
    game_h_ = 480;
  }
  color_format_ = color_format;
  origin_ = origin;
  // The game scales its UI by sx = w/640, sy = h/480 whenever the size isn't 640x480.
  ui_cx_ = game_w_ * 0.5f;
  ui_x_scale_ = config().widescreen && game_w_ * 3 > game_h_ * 4 ? (game_h_ * 640.0f) / (game_w_ * 480.0f) : 1.0f;
  // GrScreenRefresh_t: 60, 70, 72, 75, 80, 90, 100, 85, 120 Hz.
  constexpr int kRefreshHz[] = {60, 70, 72, 75, 80, 90, 100, 85, 120};
  int hz = refresh >= 0 && refresh < int(std::size(kRefreshHz)) ? kRefreshHz[refresh] : 60;
  if (config().fps_limit > 0) hz = config().fps_limit;
  LARGE_INTEGER freq;
  QueryPerformanceFrequency(&freq);
  frame_period_qpc_ = double(freq.QuadPart) / hz;
  next_frame_qpc_ = 0;
  // u9.exe closes Glide whenever its window loses the focus and reopens it on return (log
  // 2026-11-17: grSstWinClose/grSstWinOpen per Alt+Tab, textures uploaded again after each open), so
  // a device removed while the game was in the background is first seen here, not by Present.
  if (device_ && device_->GetDeviceRemovedReason() != S_OK) device_lost(DXGI_ERROR_DEVICE_REMOVED);
  if (!init_device()) return false;
  if (!create_targets(hwnd)) {
    if (device_ && device_->GetDeviceRemovedReason() != S_OK) device_lost(DXGI_ERROR_DEVICE_REMOVED);
    return false;
  }
  st_ = GlideState{};
  dirty_ = true;
  constants_valid_ = false;
  verts_.clear();
  return true;
}

void Renderer::close() {
  flush();
  release_targets();
  texmem_.reset();
}

void Renderer::bind_pipeline() {
  if (pipeline_bound_) return;
  UINT stride = sizeof(Vertex), offset = 0;
  ctx_->IASetInputLayout(layout_.Get());
  ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx_->IASetVertexBuffers(0, 1, vb_.GetAddressOf(), &stride, &offset);
  ctx_->VSSetShader(vs_.Get(), nullptr, 0);
  ctx_->PSSetShader(ps_.Get(), nullptr, 0);
  bound_ps_ = ps_.Get();
  ID3D11Buffer* cbs[] = {cb_draw_.Get(), cb_fog_.Get()};
  ctx_->PSSetConstantBuffers(0, 2, cbs);
  ctx_->VSSetConstantBuffers(11, 1, cb_interp_.GetAddressOf());
  ctx_->PSSetSamplers(2, 1, point_clamp_.GetAddressOf());
  ctx_->PSSetSamplers(3, 1, linear_clamp_.GetAddressOf());
  ctx_->PSSetShaderResources(12, 1, sky_srv_.GetAddressOf());
  ctx_->RSSetState(raster_.Get());
  bound_target_ = 0;
  pipeline_bound_ = true;
  res_bound_ = false;
  constants_valid_ = false;
  om_valid_ = ps_res_valid_ = false;
}

void Renderer::bind_vs(bool res) {
  bind_pipeline();
  if (res == res_bound_) return;
  if (res) {
    const UINT stride = 8, offset = 0;
    ctx_->IASetInputLayout(res_layout_.Get());
    ctx_->IASetVertexBuffers(0, 1, res_list_buf_.GetAddressOf(), &stride, &offset);
    ctx_->VSSetShader(vs_res_.Get(), nullptr, 0);
    ctx_->VSSetConstantBuffers(4, 1, cb_res_.GetAddressOf());
    ID3D11ShaderResourceView* srv[4] = {res_srv_[0].Get(), res_srv_[1].Get(), res_srv_[2].Get(), res_srv_[3].Get()};
    ctx_->VSSetShaderResources(8, 4, srv);
  } else {
    const UINT stride = sizeof(Vertex), offset = 0;
    ctx_->IASetInputLayout(layout_.Get());
    ctx_->IASetVertexBuffers(0, 1, vb_.GetAddressOf(), &stride, &offset);
    ctx_->VSSetShader(vs_.Get(), nullptr, 0);
  }
  res_bound_ = res;
}

// target: 1 = 3D scene (internal scale, MSAA, depth), 2 = UI layer (output size, no depth), 4 = UI
// layer behind the journal (blurred with the world, Renderer::journal_dof).
void Renderer::bind_target(int target) {
  if (bound_target_ == target) return;
  if (target == 1) {
    // Temporal AA jitter (taa.cpp): fractional viewport origins shift the rasterized scene by a
    // sub-pixel amount; zero when TAA is off or the previous frame had no world.
    D3D11_VIEWPORT vp{taa_jit_[0], taa_jit_[1], float(rt_w_), float(rt_h_), 0, 1};
    ctx_->RSSetViewports(1, &vp);
    if (probe_running_) ctx_->OMSetRenderTargets(1, probe_rtv_.GetAddressOf(), probe_dsv_.Get());
    else if (ip_replaying_) ctx_->OMSetRenderTargets(1, ip_scene_rtv_.GetAddressOf(), ip_dsv_.Get());
    else ctx_->OMSetRenderTargets(1, scene_rtv_.GetAddressOf(), dsv_.Get());
  } else if (target == 3) {  // Deferred near water: same jittered viewport as the scene.
    D3D11_VIEWPORT vp{taa_jit_[0], taa_jit_[1], float(rt_w_), float(rt_h_), 0, 1};
    ctx_->RSSetViewports(1, &vp);
    if (ip_replaying_) ctx_->OMSetRenderTargets(1, ip_water_rtv_.GetAddressOf(), ip_water_dsv_.Get());
    else ctx_->OMSetRenderTargets(1, water_rtv_.GetAddressOf(), water_dsv_.Get());
  } else {
    D3D11_VIEWPORT vp{0, 0, float(scene_w_), float(scene_h_), 0, 1};
    ctx_->RSSetViewports(1, &vp);
    ctx_->OMSetRenderTargets(1, target == 4 ? ui_bg_rtv_.GetAddressOf() : ui_rtv_.GetAddressOf(), nullptr);
  }
  bound_target_ = target;
}

void Renderer::unpack_color(GrColor_t c, float out[4]) const {
  uint32_t b0 = c >> 24, b1 = (c >> 16) & 0xff, b2 = (c >> 8) & 0xff, b3 = c & 0xff;
  uint32_t r, g, b, a;
  switch (color_format_) {
    case GR_COLORFORMAT_ABGR: a = b0, b = b1, g = b2, r = b3; break;
    case GR_COLORFORMAT_RGBA: r = b0, g = b1, b = b2, a = b3; break;
    case GR_COLORFORMAT_BGRA: b = b0, g = b1, r = b2, a = b3; break;
    default: a = b0, r = b1, g = b2, b = b3; break;
  }
  out[0] = r / 255.0f;
  out[1] = g / 255.0f;
  out[2] = b / 255.0f;
  out[3] = a / 255.0f;
}

void Renderer::snapshot() {
  Snapshot s{};
  DrawConstants& c = s.c;
  c.cc[0] = st_.cc_func, c.cc[1] = st_.cc_factor, c.cc[2] = st_.cc_local, c.cc[3] = st_.cc_other;
  c.ac[0] = st_.ac_func, c.ac[1] = st_.ac_factor, c.ac[2] = st_.ac_local, c.ac[3] = st_.ac_other;
  const TmuState& t0 = st_.tmu[0];
  const TmuState& t1 = st_.tmu[1];
  c.tc0[0] = t0.rgb_func, c.tc0[1] = t0.rgb_factor, c.tc0[2] = t0.alpha_func, c.tc0[3] = t0.alpha_factor;
  c.tc1[0] = t1.rgb_func, c.tc1[1] = t1.rgb_factor, c.tc1[2] = t1.alpha_func, c.tc1[3] = t1.alpha_factor;
  c.flags[0] = (st_.cc_invert ? 1 : 0) | (st_.ac_invert ? 2 : 0) | (t0.rgb_invert ? 4 : 0) |
               (t0.alpha_invert ? 8 : 0) | (t1.rgb_invert ? 16 : 0) | (t1.alpha_invert ? 32 : 0) |
               (st_.chroma ? 64 : 0) |
               (config().voodoo_depth && (st_.depth_mode == GR_DEPTHBUFFER_WBUFFER ||
                                          st_.depth_mode == GR_DEPTHBUFFER_WBUFFER_COMPARE_TO_BIAS)
                    ? 128
                    : 0);
  c.flags[1] = st_.alpha_test_func;
  c.flags[2] = st_.fog_mode;
  // Under water our medium (shaders.h uw_apply) replaces the game's fog, which would haze twice.
  if (underwater_ && !cur_ui_ && config().underwater_look && post_active()) c.flags[2] &= ~0xffu;
  unpack_color(st_.constant_color, c.constant_color);
  unpack_color(st_.fog_color, c.fog_color);
  unpack_color(st_.chroma_color, c.chroma_color);
  c.misc[0] = float(st_.alpha_ref);

  const Config& cfg = config();
  const Config::Filter filter = cur_ui_ ? cfg.ui_filter : cfg.world_filter;
  if (filter == Config::Filter::Sharp) c.flags[0] |= 256;  // SHARP in the shader
  // Not on the UI plane: under water the surface is drawn there (TracePost 2026-11-14, only while
  // diving), and its forced depth write hid every later 3D draw, showing the sky drawn before it.
  // Only once the engine draws the world (DrawObjects, world_drawing_): before it, with the sky dome
  // ~60 units from the camera, it draws the distant sea with the water textures; marked, its forced
  // depth write hid all later 3D as a hard sky triangle (F10 dumps 2026-11-14). That sea is a mesh
  // itself, so "a mesh was drawn" (proj_valid_) did not exclude it.
  // Outside the pass a water texture marks only draws without depth write: the translucent near water
  // the engine draws later from its sorted lists. Mode 0x16 water uses the terrain's own textures
  // (face +0x6c), so opaque walls and floors sharing them were marked too and the post water shaded
  // them (Despise altar room: wall see-through to the pool or black, user 2026-12-02).
  const bool tagged = t0.sourced && !st_.depth_mask && water_tex_.count(t0.addr);
  if (!cur_ui_ && !underwater_ && world_drawing_ && (water_pass_ || tagged)) {
    c.flags[0] |= 1024;  // WATER in the shader
    if (cfg.trace_post)
      ++water_states_[uint64_t(st_.depth_mode) | uint64_t(st_.depth_func) << 4 | uint64_t(st_.depth_mask ? 1 : 0) << 8 |
                      uint64_t(cur_ui_ ? 1 : 0) << 9 | uint64_t(water_pass_ ? 1 : 0) << 10 |
                      uint64_t(st_.blend_rgb_src) << 16 | uint64_t(st_.blend_rgb_dst) << 24 |
                      uint64_t(st_.alpha_test_func) << 32];
  }
  for (int i = 0; i < kNumTmus; ++i) {
    const TmuState& t = st_.tmu[i];
    uint32_t min = t.min_filter, mag = t.mag_filter, aniso = 0, mip_blend = 0;
    switch (filter) {
      case Config::Filter::Nearest: min = mag = GR_TEXTUREFILTER_POINT_SAMPLED; break;
      // Anisotropic too: an isotropic mip on grazing ground (roads, slopes) blurred it with distance (s706).
      case Config::Filter::Sharp: min = mag = GR_TEXTUREFILTER_BILINEAR, mip_blend = 1, aniso = 1; break;
      case Config::Filter::Bilinear: min = mag = GR_TEXTUREFILTER_BILINEAR; break;
      case Config::Filter::Anisotropic: min = mag = GR_TEXTUREFILTER_BILINEAR, aniso = 1; break;
      default: break;
    }
    // Glide s/t span 0..256 along the texture's longer side, at every LOD.
    int w = t.aspect <= 3 ? 8 : 8 >> (t.aspect - 3);  // relative size, 1..8
    int h = t.aspect >= 3 ? 8 : 8 >> (3 - t.aspect);
    c.tex_scale[i * 2 + 0] = 8.0f / (256.0f * w);
    c.tex_scale[i * 2 + 1] = 8.0f / (256.0f * h);
    s.srv[i] = t.sourced ? texmem_.resolve(i, t.addr) : nullptr;
    s.sampler[i] = min | (mag << 1) | (t.clamp_s << 2) | (t.clamp_t << 3) | (aniso << 6) |
                   ((t.mipmap_mode != GR_MIPMAP_DISABLE) << 4) |
                   // NEAREST_DITHER dithers between two mip levels on the Voodoo; a linear mip blend is the
                   // noise-free equivalent (stock nGlide also maps it to D3DTEXF_LINEAR). u9.exe uses it.
                   ((t.lod_blend != 0 || t.mipmap_mode == GR_MIPMAP_NEAREST_DITHER || mip_blend) << 5);
    s.lod_bias[i] = t.lod_bias + (cur_ui_ ? 0.0f : cfg.world_lod_bias);
  }
  // Only plain alpha blending composites exactly as premultiplied alpha; u9.exe uses nothing else
  // (frame dumps 2026-11-08), anything else stays in the scene.
  // UI-plane draws without depth write are backdrops that later 3D must cover: the journal/book
  // view draws a screen capture this way, then the 3D book over it (frame dump 2026-11-08). They stay
  // in the scene in draw order; the HUD proper always writes depth.
  s.backdrop = is_backdrop() && backdrop_valid_;
  s.ui = cfg.separate_ui && cur_ui_ && st_.depth_mask && st_.blend_rgb_src == GR_BLEND_SRC_ALPHA &&
         st_.blend_rgb_dst == GR_BLEND_ONE_MINUS_SRC_ALPHA;
  // Behind the open journal the HUD sprites (camera UI layer 0, no depth write) belong to the blurred
  // background UI layer, not to the scene (journal_live.cpp).
  if (cfg.separate_ui && cur_ui_ && ui_bg_ && (journal_live_ || map_open()) && st_.blend_rgb_src == GR_BLEND_SRC_ALPHA &&
      st_.blend_rgb_dst == GR_BLEND_ONE_MINUS_SRC_ALPHA)
    s.ui = true;
  // With the world map open its sprite (camera UI layer 0, no depth write) stays sharp over the
  // blurred world, like a book's pages; the other layer 0 sprites go to the background (ui_bg_).
  if (cfg.separate_ui && cur_ui_ && map_open() && st_.blend_rgb_src == GR_BLEND_SRC_ALPHA &&
      st_.blend_rgb_dst == GR_BLEND_ONE_MINUS_SRC_ALPHA)
    s.ui = true;
  if (cfg.separate_ui && cur_ui_ && ui_sharp_ && st_.blend_rgb_src == GR_BLEND_SRC_ALPHA &&
      st_.blend_rgb_dst == GR_BLEND_ONE_MINUS_SRC_ALPHA)
    s.ui = true;

  s.blend = uint32_t(st_.blend_rgb_src) | (st_.blend_rgb_dst << 8) | (st_.blend_a_src << 16) | (st_.blend_a_dst << 24);
  if (st_.depth_mode == GR_DEPTHBUFFER_DISABLE) {
    s.depth = 0;
  } else {
    bool w_mode = st_.depth_mode == GR_DEPTHBUFFER_WBUFFER || st_.depth_mode == GR_DEPTHBUFFER_WBUFFER_COMPARE_TO_BIAS;
    int func = w_mode ? reverse_cmp(st_.depth_func) : st_.depth_func;
    s.depth = 1 | (uint32_t(func) << 1) | (st_.depth_mask ? 16 : 0);
    // Near water is translucent: without depth write the buffer kept the seabed and its mark was
    // lost, so reflections stopped at the engine/GPU water boundary (~1300 units, user 2026-11-13).
    // Sorted back to front, what lies under it is drawn first.
    if ((c.flags[0] & 1024) && !st_.depth_mask) {
      s.depth |= 16;
      ++water_forced_;
    }
  }

  if (no_fx_ && !cur_ui_) s.c.flags[0] |= 2048;  // NO_FX in the shader
  // Under water the surface seen from below is ours (shaders.h uw_apply): the game's water-textured
  // sheets around the camera (underwater dump 2026-11-19: ~350 batches at 1/w ~0.002, straddling the
  // UI-plane threshold, alpha 0..230) drew the pale bands over everything.
  s.uw_surface = underwater_ && cfg.underwater_look && post_active() && t0.sourced && water_tex_.count(t0.addr) &&
                 (s.blend & 0xffff) != (GR_BLEND_ONE | (GR_BLEND_ZERO << 8));
  if (actor_ && !cur_ui_) s.c.flags[0] |= 4096;  // ACTOR
  if (interior_obj_ && !cur_ui_) s.c.flags[0] |= 16384;  // INTERIOR
  if (object_mark_ && !cur_ui_) s.c.flags[0] |= 8192;  // OBJECT
  bool array = false;
  uint32_t slice = 0;
  if (snap_for_res_ && tex_arrays_on_ && s.srv[0] && !s.ui && !s.backdrop) {
    ID3D11ShaderResourceView* a = nullptr;
    if (tex_array_lookup(s.srv[0], &a, &slice)) {
      s.srv[0] = a;
      s.c.flags[0] |= 512;  // TEX_ARRAY in the shader
      array = true;
    }
  }

  if (std::memcmp(&s, &snap_, sizeof(s)) != 0) {
    if (!res_list_.empty()) {
      // How many resident batch ends differ only in TMU0's texture (same size: same tex scale), the
      // case a texture array would merge into one draw.
      ++res_stats_.changes;
      constexpr size_t kTexScale = offsetof(Snapshot, c) + offsetof(DrawConstants, tex_scale);
      constexpr size_t kMisc = offsetof(Snapshot, c) + offsetof(DrawConstants, misc);
      const auto* a = reinterpret_cast<const uint8_t*>(&s);
      const auto* b = reinterpret_cast<const uint8_t*>(&snap_);
      if (std::memcmp(a, b, kMisc) == 0 && std::memcmp(a + kMisc, b + kMisc, offsetof(Snapshot, srv) - kMisc) == 0 &&
          s.srv[1] == snap_.srv[1])
        ++res_stats_.tex_only;
      else if (std::memcmp(a, b, kTexScale) == 0 && std::memcmp(a + kMisc, b + kMisc, offsetof(Snapshot, srv) - kMisc) == 0 &&
               s.srv[1] == snap_.srv[1])
        ++res_stats_.tex_size;
    }
    flush();
    snap_ = s;
    if (dump_active_) {
      snap_info_.depth_mode = st_.depth_mode;
      for (int i = 0; i < kNumTmus; ++i) {
        const TmuState& t = st_.tmu[i];
        snap_info_.tex[i] = {t.sourced ? t.addr : 0xffffffffu, t.small_lod, t.large_lod, t.aspect, t.format, t.min_filter};
      }
    }
  }
  snap_array_ = array;
  cur_slice_ = slice;
  dirty_ = false;
}

void Renderer::ensure_state(bool res) {
  if (snap_array_ && !res) dirty_ = true;
  if (!dirty_) return;
  snap_for_res_ = res;
  snapshot();
  snap_for_res_ = false;
}

// TMU0 texture srv as a slice of its size class's array; false when it cannot be (multisampled,
// array creation failed, or every slice of the class is used this frame).
bool Renderer::tex_array_lookup(ID3D11ShaderResourceView* srv, ID3D11ShaderResourceView** array_srv, uint32_t* slice) {
  // Direct-mapped front for tex_slots_ (one lookup per state change, ~2% of samples as a map find);
  // an entry is valid while its slice still belongs to srv.
  TexSlotCache& fc = tex_slot_cache_[(uintptr_t(srv) >> 4) & (std::size(tex_slot_cache_) - 1)];
  if (fc.srv == srv && fc.cls < tex_classes_.size() && tex_classes_[fc.cls].owner[fc.slice] == srv) {
    TexArrayClass& c = tex_classes_[fc.cls];
    c.last[fc.slice] = frame_index_;
    *array_srv = c.srv.Get();
    *slice = fc.slice;
    return true;
  }
  auto it = tex_slots_.find(srv);
  if (it != tex_slots_.end()) {
    TexArrayClass& c = tex_classes_[it->second.cls];
    c.last[it->second.slice] = frame_index_;
    *array_srv = c.srv.Get();
    *slice = it->second.slice;
    fc = {srv, it->second.cls, it->second.slice};
    return true;
  }
  Com<ID3D11Resource> res;
  srv->GetResource(&res);
  Com<ID3D11Texture2D> tex;
  if (!res || FAILED(res.As(&tex))) return false;
  D3D11_TEXTURE2D_DESC d;
  tex->GetDesc(&d);
  if (d.ArraySize != 1 || d.SampleDesc.Count != 1) return false;
  uint32_t ci = 0;
  for (; ci < tex_classes_.size(); ++ci) {
    const D3D11_TEXTURE2D_DESC& k = tex_classes_[ci].desc;
    if (k.Width == d.Width && k.Height == d.Height && k.MipLevels == d.MipLevels && k.Format == d.Format) break;
  }
  if (ci == tex_classes_.size()) {
    TexArrayClass c;
    c.desc = d;
    const bool b16 = d.Format == DXGI_FORMAT_B5G6R5_UNORM || d.Format == DXGI_FORMAT_B5G5R5A1_UNORM ||
                     d.Format == DXGI_FORMAT_B4G4R4A4_UNORM;
    const uint64_t bytes = std::max<uint64_t>(1, uint64_t(d.Width) * d.Height * (b16 ? 2 : 4) * 4 / 3);
    c.cap = uint32_t(std::clamp<uint64_t>((64ull << 20) / bytes, 16, 512));
    D3D11_TEXTURE2D_DESC ad = d;
    ad.ArraySize = c.cap;
    ad.Usage = D3D11_USAGE_DEFAULT;
    ad.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ad.CPUAccessFlags = 0;
    ad.MiscFlags = 0;
    if (FAILED(device_->CreateTexture2D(&ad, nullptr, &c.tex)) ||
        FAILED(device_->CreateShaderResourceView(c.tex.Get(), nullptr, &c.srv))) {
      c.tex.Reset(), c.srv.Reset();
      c.cap = 0;
      U9R_LOG("d3d11: texture array %ux%u fmt %d mips %u failed", d.Width, d.Height, int(d.Format), d.MipLevels);
    } else {
      U9R_LOG("d3d11: texture array %ux%u fmt %d mips %u, %u slices", d.Width, d.Height, int(d.Format), d.MipLevels,
              c.cap);
    }
    c.owner.assign(c.cap, nullptr);
    c.last.assign(c.cap, 0);
    tex_classes_.push_back(std::move(c));
  }
  TexArrayClass& c = tex_classes_[ci];
  if (!c.cap) return false;
  // A free slice, else the least recently used one not drawn this frame (draws already submitted
  // read the old contents: the copy is ordered after them on the context).
  uint32_t best = ~0u;
  for (uint32_t i = 0; i < c.cap; ++i) {
    if (!c.owner[i]) {
      best = i;
      break;
    }
    if (c.last[i] != frame_index_ && (best == ~0u || c.last[i] < c.last[best])) best = i;
  }
  if (best == ~0u) return false;
  if (c.owner[best]) {
    tex_slots_.erase(c.owner[best]);
    ++tex_array_evictions_;
  }
  for (UINT m = 0; m < d.MipLevels; ++m)
    ctx_->CopySubresourceRegion(c.tex.Get(), D3D11CalcSubresource(m, best, d.MipLevels), 0, 0, 0, tex.Get(), m, nullptr);
  c.owner[best] = srv;
  c.last[best] = frame_index_;
  tex_slots_.emplace(srv, TexArraySlot{srv, ci, best});
  ++tex_array_copies_;
  *array_srv = c.srv.Get();
  *slice = best;
  return true;
}

// which: 0 = first draw of the frame (opens the disjoint query), 1 = scene done, 2 = present pass done.
void Renderer::gpu_mark(int which) {
  if (!config().trace_present || !device_) return;
  GpuFrame& f = gpu_frames_[gpu_frame_ % std::size(gpu_frames_)];
  if (which == 0) {
    if (gpu_frame_open_ || f.pending) return;
    if (!f.disjoint) {
      D3D11_QUERY_DESC d{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
      device_->CreateQuery(&d, &f.disjoint);
      d.Query = D3D11_QUERY_TIMESTAMP;
      for (auto& q : f.ts) device_->CreateQuery(&d, &q);
    }
    ctx_->Begin(f.disjoint.Get());
    gpu_frame_open_ = true;
  }
  if (!gpu_frame_open_) return;
  ctx_->End(f.ts[which].Get());
  if (which == 2) {
    ctx_->End(f.disjoint.Get());
    f.pending = true;
    f.index = gpu_frame_++;
    gpu_frame_open_ = false;
  }
}

void Renderer::gpu_collect(std::string& out) {
  for (GpuFrame& f : gpu_frames_) {
    if (!f.pending) continue;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
    uint64_t t[3];
    if (ctx_->GetData(f.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
    bool ok = true;
    for (int i = 0; i < 3; ++i) {
      ok = ok && ctx_->GetData(f.ts[i].Get(), &t[i], sizeof(t[i]), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
    }
    if (!ok) continue;
    f.pending = false;
    if (dj.Disjoint) continue;
    auto ms = [&](uint64_t a, uint64_t b) { return 1000.0 * double(int64_t(b - a)) / double(dj.Frequency); };
    char line[160];
    std::snprintf(line, sizeof(line), "gp n=%u idle_before=%.2f scene=%.2f present_pass=%.2f\n", f.index,
                  gpu_prev_end_ ? ms(gpu_prev_end_, t[0]) : -1.0, ms(t[0], t[1]), ms(t[1], t[2]));
    out += line;
    gpu_prev_end_ = t[2];
  }
}

void Renderer::flush() {
  flush_res();
  flush_verts();
}

void Renderer::flush_verts() {
  const float bb[6] = {batch_bounds_[0], batch_bounds_[1], batch_bounds_[2], batch_bounds_[3], batch_bounds_[4],
                       batch_bounds_[5]};
  batch_bounds_[0] = batch_bounds_[2] = batch_bounds_[4] = 1e30f;
  batch_bounds_[1] = batch_bounds_[3] = batch_bounds_[5] = -1e30f;
  if (verts_.empty() || !scene_rtv_) {
    verts_.clear();
    return;
  }
  if (config().interp_probe) (snap_.ui ? probe_ui_verts_ : probe_world_verts_) += verts_.size();
  // The engine's full-screen under water veil (RE_NOTES: 12 vertices covering the whole game screen at
  // one depth ~40-80 units ahead, combine LOCAL, constant rgb 48 / alpha 60, no depth write, drawn
  // after the world). It is the game's own blue under water tint; our medium (uw_apply) replaces that
  // look, and the veil blended over objects behind its depth only: the Avatar read the clear color
  // with its own depth and mark, so it turned bluish or dark with the camera distance and angle
  // (frame dump pixel history 2026-11-30: Avatar 5,3,2, then this batch -> 4,14,24).
  if (underwater_ && config().underwater_look && post_active() && !snap_.ui && !(snap_.depth & 16) &&
      verts_.size() <= 24 && snap_.c.cc[0] == GR_COMBINE_FUNCTION_LOCAL && bb[0] <= 1.0f &&
      bb[1] >= float(game_w_) - 1.0f && bb[2] <= 1.0f && bb[3] >= float(game_h_) - 1.0f && bb[4] > 0.0f &&
      bb[5] - bb[4] <= 1e-3f * bb[5]) {
    if (veils_skipped_++ == 0) U9R_LOG("under water: the engine's full-screen veil is skipped (oow %.5f)", bb[4]);
    if (dump_active_) dump_note("veil skipped (oow %.5f, %zu verts)", bb[4], verts_.size());
    verts_.clear();
    return;
  }
  if (dump_active_) {
    const auto& c = snap_.c;
    const auto& t = snap_info_.tex;
    dump_note("b%-4u ui=%u v=%-5zu dm=%d dk=%02x bl=%08x fog=%u at=%u/%.0f cc=%u/%u/%u/%u ac=%u/%u/%u/%u tc0=%u/%u "
              "t0=%x lod%d-%d asp%d fmt%d f%d smp%02x st0=%.4g..%.4g,%.4g..%.4g t1=%x lod%d-%d asp%d fmt%d smp1=%02x st1=%.4g..%.4g,%.4g..%.4g x=%.1f..%.1f y=%.1f..%.1f oow=%.5g..%.5g a=%.0f..%.0f rgb=%.0f..%.0f avg %.0f water=%u c=%s",
              dump_batch_++, snap_.ui, verts_.size(), snap_info_.depth_mode, snap_.depth, snap_.blend, c.flags[2], c.flags[1],
              c.misc[0], c.cc[0], c.cc[1], c.cc[2], c.cc[3], c.ac[0], c.ac[1], c.ac[2], c.ac[3], c.tc0[0], c.tc0[2],
              t[0].addr, t[0].large_lod, t[0].small_lod, t[0].aspect, t[0].format, t[0].min_filter, snap_.sampler[0],
              dump_st_[0][0], dump_st_[0][2], dump_st_[0][1], dump_st_[0][3],
              t[1].addr, t[1].large_lod, t[1].small_lod, t[1].aspect, t[1].format, snap_.sampler[1],
              dump_st_[1][0], dump_st_[1][2], dump_st_[1][1], dump_st_[1][3], dump_x_[0], dump_x_[1], dump_y_[0], dump_y_[1], dump_oow_[0], dump_oow_[1], dump_a_[0], dump_a_[1],
              dump_rgb_[0], dump_rgb_[1], dump_rgb_[3] > 0 ? dump_rgb_[2] / dump_rgb_[3] : 0.0f, (c.flags[0] >> 10) & 1, dump_caller_);
    dump_reset_bounds();
    dump_caller_[0] = 0;
  }
  bind_vs(false);
  gpu_mark(0);
  ID3D11BlendState* blend = nullptr;
  ID3D11DepthStencilState* depth = nullptr;
  bind_snapshot(snap_, &blend, &depth);
  // Translucent world effects (blended, no depth write, not water) over the scene: see fx_mask_draw.
  const bool blended = (snap_.blend & 0xffff) != (GR_BLEND_ONE | (GR_BLEND_ZERO << 8));
  const bool fx_tile = post_active() && world_drawing_ && sky_done_ && !snap_.ui && !snap_.backdrop &&
                       !(snap_.depth & 16) && blended && !(snap_.c.flags[0] & 1024);
  // UI layer: same color blend, alpha accumulates coverage (one + inv src alpha) so the layer is
  // premultiplied and composites over the scene exactly like blending onto it directly.
  ID3D11BlendState* ui_blend =
      snap_.ui ? blend_state((snap_.blend & 0xffff) | (GR_BLEND_ONE << 16) | (GR_BLEND_ONE_MINUS_SRC_ALPHA << 24)) : nullptr;
  if (snap_.ui) ui_used_ = true;
  if (snap_.backdrop) backdrop_drawn_ = true;
  // A translucent UI plate (the dialogue text's backing: untextured, alpha only from the vertices,
  // <= 112, frame dump 2026-11-14) wrote the UI-plane depth over the world, so the post passes saw no
  // geometry in its rectangle and left a lighter box without shadows/AO (user). Such plates keep out
  // of the scene depth; letters, panels and the opaque HUD still write it.
  bool ui_depth = snap_.ui && (snap_.depth & 16);  // Only draws that write depth (all but the journal background).
  if (snap_.ui && snap_.c.ac[0] == GR_COMBINE_FUNCTION_LOCAL && snap_.c.ac[2] == GR_COMBINE_LOCAL_ITERATED) {
    float max_a = 0.0f;
    for (const Vertex& v : verts_) max_a = std::max(max_a, v.color[3]);
    ui_depth = max_a >= 0.5f;
  }
  if (ip_recording() && !snap_.uw_surface) {
    if (snap_.ui) {
      if (ui_depth) ip_record_verts(3, snap_, verts_.data(), verts_.size());
    } else {
      const bool defer = (snap_.c.flags[0] & 1024) && blended && water_rtv_ && config().water_look && post_active() &&
                         world_drawing_ && !underwater_;
      ip_record_verts(defer ? 2 : 1, snap_, verts_.data(), verts_.size());
    }
  }

  size_t done = 0;
  while (done < verts_.size()) {
    UINT chunk = std::min<UINT>(UINT(verts_.size() - done), (kVbBytes / sizeof(Vertex)) / 3 * 3);
    UINT chunk_bytes = chunk * sizeof(Vertex);
    D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
    if (vb_offset_ + chunk_bytes > kVbBytes) {
      vb_offset_ = 0;
      mode = D3D11_MAP_WRITE_DISCARD;
    }
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx_->Map(vb_.Get(), 0, mode, 0, &m))) break;
    std::memcpy(static_cast<uint8_t*>(m.pData) + vb_offset_, verts_.data() + done, chunk_bytes);
    ctx_->Unmap(vb_.Get(), 0);
    const UINT first = vb_offset_ / sizeof(Vertex);
    if (snap_.uw_surface) {
      // Not drawn (see snapshot()).
    } else if (snap_.ui) {
      const bool bg = ui_bg_ && (journal_live_ || map_open()) && ui_bg_rtv_;
      if (bg) ui_bg_used_ = true;
      bind_target(bg ? 4 : 2);
      set_om(ui_blend, no_depth_.Get());
      ctx_->Draw(chunk, first);
      if (dump_active_) dump_pixel("ui");
      // The HUD also writes depth (a 1/w = 0.0102 plane), which hides the translucent world geometry
      // and the Avatar's shadow that u9.exe draws after it; keep that by writing it into the scene.
      if (ui_depth) {
        if (!world_depth_saved_ && world_drawing_ && world_depth_srv_ && post_active()) {
          ctx_->CopyResource(world_depth_.Get(), depth_.Get());
          world_depth_saved_ = true;
          ++depth_snapshot_frames_;
        }
        bind_target(1);
        set_om(depth_only_.Get(), depth);
        ctx_->Draw(chunk, first);
      }
    } else {
      water_order_note(snap_, false);
      // A world draw that writes depth after the snapshot would be missing from the post passes.
      if (world_depth_saved_ && (snap_.depth & 16)) ++depth_writes_after_ui_;
      // Near water (translucent, the CPU path) into its own targets, unblended: the scene keeps the
      // bed and what lies under the water; the composite puts the water back (WaterLook).
      const bool defer = (snap_.c.flags[0] & 1024) && blended && water_rtv_ && config().water_look && post_active() &&
                         world_drawing_ && !underwater_;
      bool over = false;
      if (defer) {
        bind_target(3);
        set_om(opaque_.Get(), depth);
        water_deferred_ = true;
        ctx_->Draw(chunk, first);
      } else if (fx_tile && water_deferred_ && over_water_draw(chunk, first, blend, depth)) {
        over = true;
      } else {
        bind_target(1);
        set_om(blend, depth);
        ctx_->Draw(chunk, first);
      }
      if (dump_active_) dump_pixel(defer ? "world deferred" : over ? "world split at the water" : "world");
      if (fx_tile) fx_mask_draw(chunk, first);
    }
    vb_offset_ += chunk_bytes;
    done += chunk;
  }
  verts_.clear();
}

void Renderer::draw_verts_raw(const Vertex* v, size_t n) {
  size_t done = 0;
  while (done < n) {
    const UINT chunk = std::min<UINT>(UINT(n - done), (kVbBytes / sizeof(Vertex)) / 3 * 3);
    const UINT chunk_bytes = chunk * sizeof(Vertex);
    D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
    if (vb_offset_ + chunk_bytes > kVbBytes) {
      vb_offset_ = 0;
      mode = D3D11_MAP_WRITE_DISCARD;
    }
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx_->Map(vb_.Get(), 0, mode, 0, &m))) return;
    std::memcpy(static_cast<uint8_t*>(m.pData) + vb_offset_, v + done, chunk_bytes);
    ctx_->Unmap(vb_.Get(), 0);
    ctx_->Draw(chunk, vb_offset_ / sizeof(Vertex));
    vb_offset_ += chunk_bytes;
    done += chunk;
  }
}

void Renderer::bind_snapshot(const Snapshot& s, ID3D11BlendState** blend, ID3D11DepthStencilState** depth) {
  sky_note(s);
  if (!constants_valid_ || std::memcmp(&uploaded_.c, &s.c, sizeof(DrawConstants)) != 0) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx_->Map(cb_draw_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
      std::memcpy(m.pData, &s.c, sizeof(DrawConstants));
      ctx_->Unmap(cb_draw_.Get(), 0);
    }
    uploaded_.c = s.c;
    constants_valid_ = true;
  }
  *blend = blend_state(s.blend);
  *depth = depth_state(s.depth);
  const bool cutout = s.c.flags[1] != GR_CMP_ALWAYS || (s.c.flags[0] & 64);
  ID3D11PixelShader* ps = s.backdrop ? ps_backdrop_.Get() : msaa_ > 1 && cutout ? ps_sample_.Get() : ps_.Get();
  if (ps != bound_ps_) {
    ctx_->PSSetShader(ps, nullptr, 0);
    bound_ps_ = ps;
  }
  ID3D11SamplerState* samplers[kNumTmus];
  for (int i = 0; i < kNumTmus; ++i) samplers[i] = sampler_state(s.sampler[i], s.lod_bias[i]);
  if (!ps_res_valid_ || std::memcmp(samplers, bound_samplers_, sizeof(samplers)) != 0) {
    ctx_->PSSetSamplers(0, kNumTmus, samplers);
    std::memcpy(bound_samplers_, samplers, sizeof(samplers));
  }
  const bool array = (s.c.flags[0] & 512) != 0;
  ID3D11ShaderResourceView* srv[kNumTmus] = {array ? nullptr : s.srv[0], s.srv[1]};
  if (!ps_res_valid_ || std::memcmp(srv, bound_srv_, sizeof(bound_srv_)) != 0) {
    ctx_->PSSetShaderResources(0, kNumTmus, srv);
    std::memcpy(bound_srv_, srv, sizeof(bound_srv_));
  }
  if (array && (!ps_res_valid_ || bound_srv3_ != s.srv[0])) {
    ctx_->PSSetShaderResources(3, 1, &s.srv[0]);
    bound_srv3_ = s.srv[0];
  }
  ps_res_valid_ = true;
  if (s.backdrop) {
    ctx_->PSSetShaderResources(2, 1, backdrop_srv_.GetAddressOf());
    ctx_->PSSetConstantBuffers(2, 1, cb_backdrop_.GetAddressOf());
  }
}

void Renderer::set_om(ID3D11BlendState* blend, ID3D11DepthStencilState* depth) {
  if (!om_valid_ || blend != bound_blend_) ctx_->OMSetBlendState(blend, nullptr, 0xffffffff);
  if (!om_valid_ || depth != bound_depth_) ctx_->OMSetDepthStencilState(depth, 0);
  bound_blend_ = blend, bound_depth_ = depth;
  om_valid_ = true;
}

ID3D11BlendState* Renderer::blend_state(uint32_t key) {
  auto& slot = blend_cache_[key];
  if (!slot) {
    int rs = key & 0xff, rd = (key >> 8) & 0xff, as = (key >> 16) & 0xff, ad = key >> 24;
    D3D11_BLEND_DESC bd{};
    auto& rt = bd.RenderTarget[0];
    rt.BlendEnable = !(rs == GR_BLEND_ONE && rd == GR_BLEND_ZERO && as == GR_BLEND_ONE && ad == GR_BLEND_ZERO);
    rt.SrcBlend = blend_factor(rs, true, false);
    rt.DestBlend = blend_factor(rd, false, false);
    rt.BlendOp = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = blend_factor(as, true, true);
    rt.DestBlendAlpha = blend_factor(ad, false, true);
    rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    device_->CreateBlendState(&bd, &slot);
  }
  return slot.Get();
}

ID3D11DepthStencilState* Renderer::depth_state(uint32_t key) {
  auto& slot = depth_cache_[key];
  if (!slot) {
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = key & 1;
    dd.DepthFunc = D3D11_COMPARISON_FUNC(((key >> 1) & 7) + 1);  // GR_CMP_* + 1 == D3D11_COMPARISON_*
    dd.DepthWriteMask = (key & 16) ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    device_->CreateDepthStencilState(&dd, &slot);
  }
  return slot.Get();
}

ID3D11SamplerState* Renderer::sampler_state(uint32_t key, float lod_bias) {
  uint32_t bias_bits;
  std::memcpy(&bias_bits, &lod_bias, 4);
  auto& slot = sampler_cache_[(uint64_t(bias_bits) << 32) | key];
  if (!slot) {
    D3D11_SAMPLER_DESC sd{};
    UINT min = key & 1, mag = (key >> 1) & 1, mip = (key >> 5) & 1;
    sd.Filter = D3D11_FILTER((min << 4) | (mag << 2) | mip);
    if (key & 64) {
      sd.Filter = D3D11_FILTER_ANISOTROPIC;
      sd.MaxAnisotropy = config().anisotropy;
    }
    sd.AddressU = (key & 4) ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressV = (key & 8) ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MipLODBias = lod_bias;
    sd.MaxLOD = (key & 16) ? D3D11_FLOAT32_MAX : 0.0f;
    device_->CreateSamplerState(&sd, &slot);
  }
  return slot.Get();
}

void Renderer::push(const GrVertex& v) {
  if (!res_list_.empty()) flush_res();  // Resident triangles queued earlier draw first.
  float* bb = batch_bounds_;
  bb[0] = std::min(bb[0], v.x), bb[1] = std::max(bb[1], v.x), bb[2] = std::min(bb[2], v.y), bb[3] = std::max(bb[3], v.y);
  bb[4] = std::min(bb[4], v.oow), bb[5] = std::max(bb[5], v.oow);
  if (dump_active_) {
    dump_x_[0] = std::min(dump_x_[0], v.x), dump_x_[1] = std::max(dump_x_[1], v.x);
    dump_y_[0] = std::min(dump_y_[0], v.y), dump_y_[1] = std::max(dump_y_[1], v.y);
    dump_oow_[0] = std::min(dump_oow_[0], v.oow), dump_oow_[1] = std::max(dump_oow_[1], v.oow);
    dump_a_[0] = std::min(dump_a_[0], v.a), dump_a_[1] = std::max(dump_a_[1], v.a);
    const float lum = (v.r + v.g + v.b) / 3.0f;
    dump_rgb_[0] = std::min(dump_rgb_[0], lum), dump_rgb_[1] = std::max(dump_rgb_[1], lum);
    dump_rgb_[2] += lum, dump_rgb_[3] += 1.0f;
    if (v.oow > 0.0f)
      for (int i = 0; i < 2; ++i) {
        const float s = v.tmuvtx[i].sow / v.oow, t = v.tmuvtx[i].tow / v.oow;
        float* r = dump_st_[i];
        r[0] = std::min(r[0], s), r[1] = std::min(r[1], t), r[2] = std::max(r[2], s), r[3] = std::max(r[3], t);
      }
  }
  Vertex o;
  float oow = v.oow > 0.0f ? v.oow : 1.0f;
  float w = 1.0f / oow;
  float x = v.x * (2.0f / game_w_) - 1.0f;
  float y = v.y * (2.0f / game_h_);
  y = origin_ == GR_ORIGIN_LOWER_LEFT ? y - 1.0f : 1.0f - y;

  float depth = 0.0f;
  switch (st_.depth_mode) {
    case GR_DEPTHBUFFER_WBUFFER:
    case GR_DEPTHBUFFER_WBUFFER_COMPARE_TO_BIAS: depth = std::min(oow, 1.0f); break;
    case GR_DEPTHBUFFER_ZBUFFER:
    case GR_DEPTHBUFFER_ZBUFFER_COMPARE_TO_BIAS: depth = std::clamp(v.ooz / 65535.0f, 0.0f, 1.0f); break;
  }
  // Clip w = 1/oow makes the rasterizer interpolate s, t perspective-correctly, exactly like
  // Glide's s/w, t/w, 1/w iterators; depth and color stay linear in screen space.
  o.pos[0] = x * w;
  o.pos[1] = y * w;
  o.pos[2] = depth * w;
  o.pos[3] = w;
  o.color[0] = v.r / 255.0f;
  o.color[1] = v.g / 255.0f;
  o.color[2] = v.b / 255.0f;
  o.color[3] = v.a / 255.0f;
  o.st[0] = v.tmuvtx[0].sow * w;
  o.st[1] = v.tmuvtx[0].tow * w;
  o.st[2] = v.tmuvtx[1].sow * w;
  o.st[3] = v.tmuvtx[1].tow * w;
  o.oow = oow;
  o.fade = object_fade_;
  verts_.push_back(o);
}

namespace {

// u9.exe draws its HUD and 2D panels on a flat plane at 1/w = 0.01017 (w ~ 98); 3D geometry never
// gets nearer than 1/w ~ 6.4e-4 (frame dumps 2026-11-08: gameplay, backpack, book, dialogue, quit box).
bool is_ui_plane(const GrVertex& a, const GrVertex& b, const GrVertex& c) {
  constexpr float kMinUiOow = 0.002f;
  float lo = std::min({a.oow, b.oow, c.oow}), hi = std::max({a.oow, b.oow, c.oow});
  return lo >= kMinUiOow && hi - lo <= lo * 1e-4f;
}

}  // namespace

void Renderer::push_tri(const GrVertex& a, const GrVertex& b, const GrVertex& c) {
  bool ui = is_ui_plane(a, b, c);
  if (ui != cur_ui_) {
    cur_ui_ = ui;
    dirty_ = true;
  }
  ensure_state(false);
  // The journal backdrop is a capture of the whole (wide) screen, which u9.exe squashes to 640x480
  // (0x563860) and stretches back by sx: keep its full width. Its tiles stop at 639/479 design
  // pixels; reaching the screen edge closes the 1 px gap now that it is drawn from backdrop_.
  if (ui && is_backdrop()) {
    // The live world is drawn under the book instead (journal_live.cpp); counting it as drawn keeps
    // the capture valid as the fallback.
    if (journal_live_) {
      backdrop_drawn_ = true;
      return;
    }
    for (const GrVertex* v : {&a, &b, &c}) {
      GrVertex t = *v;
      if (snap_.backdrop) {
        if (t.x >= game_w_ - 2.0f) t.x = float(game_w_);
        if (t.y >= game_h_ - 2.0f) t.y = float(game_h_);
      }
      push(t);
    }
    return;
  }
  if (ui && ui_x_scale_ != 1.0f) {
    for (const GrVertex* v : {&a, &b, &c}) {
      GrVertex t = *v;
      t.x = ui_cx_ + (t.x - ui_cx_) * ui_x_scale_;
      push(t);
    }
    return;
  }
  if (dump_active_ && probe_file_ != INVALID_HANDLE_VALUE) {
    const float x[3] = {a.x, b.x, c.x}, y[3] = {a.y, b.y, c.y}, w[3] = {a.oow, b.oow, c.oow};
    probe_tri(x, y, w, 0);
  }
  push(a);
  push(b);
  push(c);
}

#pragma pack(push, 1)
struct ProbeTri {
  uint32_t seq, batch;
  uint8_t path, depth_mode, depth_func, depth_mask, alpha_func, alpha_ref, chroma, pad;
  uint32_t tex0, blend;
  float x[3], y[3], oow[3];
};
#pragma pack(pop)

void Renderer::probe_tri(const float x[3], const float y[3], const float oow[3], int path) {
  ProbeTri t{};
  t.seq = probe_seq_++;
  t.batch = dump_batch_;
  t.path = uint8_t(path);
  t.depth_mode = uint8_t(st_.depth_mode);
  t.depth_func = uint8_t(st_.depth_func);
  t.depth_mask = uint8_t(st_.depth_mask);
  t.alpha_func = uint8_t(st_.alpha_test_func);
  t.alpha_ref = uint8_t(st_.alpha_ref);
  t.chroma = uint8_t(st_.chroma);
  t.tex0 = st_.tmu[0].sourced ? st_.tmu[0].addr : 0xffffffffu;
  t.blend = uint32_t(st_.blend_rgb_src | st_.blend_rgb_dst << 8);
  for (int i = 0; i < 3; ++i) t.x[i] = x[i], t.y[i] = y[i], t.oow[i] = oow[i];
  probe_buf_.append(reinterpret_cast<const char*>(&t), sizeof t);
}

// Frame record: "PRB1", w, h, origin, frame index, triangle count, image (w*h RGB565), triangles.
void Renderer::probe_frame_end() {
  std::vector<uint16_t> img;
  read_back_full(img);
  const uint32_t hdr[5] = {uint32_t(game_w_), uint32_t(game_h_), uint32_t(origin_), frame_index_,
                           uint32_t(probe_buf_.size() / sizeof(ProbeTri))};
  DWORD n;
  WriteFile(probe_file_, "PRB1", 4, &n, nullptr);
  WriteFile(probe_file_, hdr, sizeof hdr, &n, nullptr);
  WriteFile(probe_file_, img.data(), DWORD(img.size() * 2), &n, nullptr);
  WriteFile(probe_file_, probe_buf_.data(), DWORD(probe_buf_.size()), &n, nullptr);
  probe_buf_.clear();
  probe_seq_ = 0;
}

// Records which u9.exe code path issued the batch (EBP chain: u9.exe keeps frame pointers).
void Renderer::dump_note_caller() {
  if (dump_caller_[0]) return;
  void* frames[16];
  const USHORT n = RtlCaptureStackBackTrace(0, 16, frames, nullptr);
  int len = 0, found = 0;
  for (USHORT i = 0; i < n && found < 4; ++i) {
    const auto a = uintptr_t(frames[i]);
    if (a < 0x401000 || a >= 0x740000) continue;
    len += std::snprintf(dump_caller_ + len, sizeof(dump_caller_) - len, found ? "<%x" : "%x", unsigned(a));
    ++found;
  }
  if (!found) std::snprintf(dump_caller_, sizeof(dump_caller_), "-");
}

void Renderer::draw_triangle(const GrVertex* a, const GrVertex* b, const GrVertex* c) {
  frame_trace::count_tri();
  if (dump_active_) dump_note_caller();
  if (!a || !b || !c) return;
  if (capture_) capture_->insert(capture_->end(), {*a, *b, *c});
  push_tri(*a, *b, *c);
}

bool Renderer::fast_path_ok() const {
  return config().voodoo_depth &&
         (st_.depth_mode == GR_DEPTHBUFFER_WBUFFER || st_.depth_mode == GR_DEPTHBUFFER_WBUFFER_COMPARE_TO_BIAS);
}

// Same mapping as push(), except clip z, which only clips here: the pixel shader writes depth from oow.
bool Renderer::push_fast_tri(const FastVertex& a, const FastVertex& b, const FastVertex& c) {
  {
    constexpr float kMinUiOow = 0.002f;  // Keep is_ui_plane's verdict for camera-facing near triangles.
    const float lo = a.oow < b.oow ? (a.oow < c.oow ? a.oow : c.oow) : (b.oow < c.oow ? b.oow : c.oow);
    if (lo >= kMinUiOow) {
      const float hi = a.oow > b.oow ? (a.oow > c.oow ? a.oow : c.oow) : (b.oow > c.oow ? b.oow : c.oow);
      if (hi - lo <= lo * 1e-4f) return false;
    }
  }
  if (cur_ui_) {
    cur_ui_ = false;
    dirty_ = true;
  }
  ensure_state(false);
  if (!res_list_.empty()) flush_res();
  if (dump_active_ && probe_file_ != INVALID_HANDLE_VALUE) {
    const float x[3] = {a.x, b.x, c.x}, y[3] = {a.y, b.y, c.y}, w[3] = {a.oow, b.oow, c.oow};
    probe_tri(x, y, w, 1);
  }
  const float sx = 2.0f / game_w_, sy = 2.0f / game_h_;
  const bool lower = origin_ == GR_ORIGIN_LOWER_LEFT;
  for (const FastVertex* v : {&a, &b, &c}) {
    Vertex o;
    const float w = 1.0f / v->oow;
    const float y = v->y * sy;
    o.pos[0] = (v->x * sx - 1.0f) * w;
    o.pos[1] = (lower ? y - 1.0f : 1.0f - y) * w;
    o.pos[2] = v->ndc_z * w;
    o.pos[3] = w;
    o.color[0] = v->r / 255.0f;
    o.color[1] = v->g / 255.0f;
    o.color[2] = v->b / 255.0f;
    o.color[3] = v->a / 255.0f;
    o.st[0] = o.st[2] = v->sow * w;
    o.st[1] = o.st[3] = v->tow * w;
    o.oow = v->oow;
    o.fade = object_fade_;
    verts_.push_back(o);
  }
  return true;
}

bool Renderer::water_ready(int slots) {
  if (water_slots_) return true;
  if (water_failed_ || !device_ || !vs_water_) return false;
  water_failed_ = true;
  auto structured = [&](UINT elem, UINT count, bool dynamic, Com<ID3D11Buffer>& buf, Com<ID3D11ShaderResourceView>& srv) {
    D3D11_BUFFER_DESC d{elem * count, dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE,
                        dynamic ? UINT(D3D11_CPU_ACCESS_WRITE) : 0u, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, elem};
    if (FAILED(device_->CreateBuffer(&d, nullptr, &buf))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_UNKNOWN;
    v.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    v.Buffer.NumElements = count;
    return SUCCEEDED(device_->CreateShaderResourceView(buf.Get(), &v, &srv));
  };
  constexpr int kCells = 8192;
  D3D11_BUFFER_DESC cd{sizeof(WaterConstants), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
  if (!structured(sizeof(WaterVertex), UINT(slots * kWaterSlotVerts), false, water_verts_, water_srv_[0]) ||
      !structured(sizeof(WaterTri), UINT(slots * kWaterSlotTris), false, water_tris_, water_srv_[1]) ||
      !structured(sizeof(WaterCell), kCells, true, water_cells_, water_srv_[2]) ||
      !structured(sizeof(float), 4096, false, water_wave_, water_srv_[3]) ||
      FAILED(device_->CreateBuffer(&cd, nullptr, &cb_water_))) {
    U9R_LOG("d3d11: GPU water buffers failed");
    return false;
  }
  water_failed_ = false;
  water_slots_ = slots;
  water_cell_cap_ = kCells;
  return true;
}

void Renderer::water_upload(int slot, const WaterVertex* v, int nv, const WaterTri* t, int nt) {
  if (slot < 0 || slot >= water_slots_) return;
  D3D11_BOX bv{UINT(slot * kWaterSlotVerts * sizeof(WaterVertex)), 0, 0,
               UINT((slot * kWaterSlotVerts + nv) * sizeof(WaterVertex)), 1, 1};
  D3D11_BOX bt{UINT(slot * kWaterSlotTris * sizeof(WaterTri)), 0, 0, UINT((slot * kWaterSlotTris + nt) * sizeof(WaterTri)),
               1, 1};
  if (nv > 0) ctx_->UpdateSubresource(water_verts_.Get(), 0, &bv, v, 0, 0);
  if (nt > 0) ctx_->UpdateSubresource(water_tris_.Get(), 0, &bt, t, 0, 0);
}

void Renderer::water_wave(const float* table) {
  if (water_slots_) ctx_->UpdateSubresource(water_wave_.Get(), 0, nullptr, table, 0, 0);
}

void Renderer::water_cells(const WaterCell* cells, int n) {
  if (!water_slots_ || n <= 0) return;
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(ctx_->Map(water_cells_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
  std::memcpy(m.pData, cells, size_t(std::min(n, water_cell_cap_)) * sizeof(WaterCell));
  ctx_->Unmap(water_cells_.Get(), 0);
}

void Renderer::water_draw(WaterConstants& c, int count) {
  if (!water_slots_ || count <= 0 || c.info[1] == 0 || !scene_rtv_) return;
  if (cur_ui_) {
    cur_ui_ = false;
    dirty_ = true;
  }
  ensure_state(false);
  flush();  // Earlier triangles keep their place in the draw order.
  if (snap_.ui || snap_.backdrop) return;
  if (dump_active_)
    dump_note("gpu water count=%d dk=%02x bl=%08x water=%u", count, snap_.depth, snap_.blend, (snap_.c.flags[0] >> 10) & 1);
  bind_pipeline();
  ID3D11BlendState* blend = nullptr;
  ID3D11DepthStencilState* depth = nullptr;
  bind_snapshot(snap_, &blend, &depth);
  c.screen[0] = 2.0f / game_w_;
  c.screen[1] = 2.0f / game_h_;
  c.screen[2] = origin_ == GR_ORIGIN_LOWER_LEFT ? 1.0f : 0.0f;
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(ctx_->Map(cb_water_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
  std::memcpy(m.pData, &c, sizeof(c));
  ctx_->Unmap(cb_water_.Get(), 0);
  ctx_->IASetInputLayout(nullptr);
  ctx_->VSSetShader(vs_water_.Get(), nullptr, 0);
  ctx_->VSSetConstantBuffers(3, 1, cb_water_.GetAddressOf());
  ID3D11ShaderResourceView* srv[4] = {water_srv_[0].Get(), water_srv_[1].Get(), water_srv_[2].Get(), water_srv_[3].Get()};
  ctx_->VSSetShaderResources(4, 4, srv);
  // The far (opaque) water goes to the deferred water targets too (WaterLook 2): the terrain under it
  // was drawn first, so the new look reaches the distance (user 2026-11-19: far away the pond was the
  // game's water again).
  const bool water_defer = config().water_look >= 2 && water_rtv_ && post_active() && world_drawing_ && !underwater_;
  if (ip_recording()) ip_record_water(c, count, water_defer);
  if (water_defer) {
    bind_target(3);
    set_om(opaque_.Get(), depth);
    water_deferred_ = true;
  } else {
    bind_target(1);
    set_om(blend, depth);
  }
  ctx_->DrawInstanced(6, UINT(count) * c.info[1], 0, 0);
  if (dump_active_) dump_pixel("gpu water");
  pipeline_bound_ = false;  // Input layout and vertex shader changed: rebind on the next draw.
}

namespace {
int64_t qpc_now();
double qpc_ms() {  // Milliseconds per QueryPerformanceCounter tick.
  static const double k = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return 1000.0 / double(f.QuadPart);
  }();
  return k;
}
// Instances per frame; list ring in corners (8 bytes each: pool triangle << 2 | corner, instance).
constexpr UINT kResMaxInst = 1u << 15, kResListVerts = 3u << 20;

}  // namespace

bool Renderer::res_ready() {
  if (res_ok_) return true;
  if (res_failed_ || !device_ || !vs_res_ || !res_layout_) return false;
  res_failed_ = true;
  // A dynamic SRV buffer mapped with NO_OVERWRITE needs D3D11.1 support; without it, a partial
  // UpdateSubresource per flush cost ~3.7 us (19k flushes per frame at full detail, M9).
  D3D11_FEATURE_DATA_D3D11_OPTIONS opt{};
  res_map_inst_ = SUCCEEDED(device_->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &opt, sizeof(opt))) &&
                  opt.MapNoOverwriteOnDynamicBufferSRV;
  auto structured = [&](UINT elem, UINT count, bool dynamic, Com<ID3D11Buffer>& buf, Com<ID3D11ShaderResourceView>& srv) {
    D3D11_BUFFER_DESC d{elem * count, dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE,
                        dynamic ? UINT(D3D11_CPU_ACCESS_WRITE) : 0u, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, elem};
    if (FAILED(device_->CreateBuffer(&d, nullptr, &buf))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_UNKNOWN;
    v.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    v.Buffer.NumElements = count;
    return SUCCEEDED(device_->CreateShaderResourceView(buf.Get(), &v, &srv));
  };
  D3D11_BUFFER_DESC list{kResListVerts * 8, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
  D3D11_BUFFER_DESC cb{80, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
  if (!structured(sizeof(ResCorner), kResTris * 3, false, res_corners_, res_srv_[0]) ||
      !structured(sizeof(ResTri), kResTris, false, res_tris_, res_srv_[1]) ||
      !structured(4, kResTris * 3, false, res_colors_, res_srv_[2]) ||
      !structured(sizeof(ResInstance), kResMaxInst, res_map_inst_, res_inst_, res_srv_[3]) ||
      FAILED(device_->CreateBuffer(&list, nullptr, &res_list_buf_)) || FAILED(device_->CreateBuffer(&cb, nullptr, &cb_res_))) {
    U9R_LOG("d3d11: GPU mesh buffers failed");
    return false;
  }
  U9R_LOG("d3d11: GPU meshes ready (instances %s)", res_map_inst_ ? "mapped" : "updated");
  res_inst_cpu_.reserve(kResMaxInst);
  res_list_.reserve(1u << 16);
  res_failed_ = false;
  res_ok_ = true;
  return true;
}

void Renderer::res_upload(uint32_t tri_base, const ResCorner* c, const ResTri* t, uint32_t ntri) {
  if (!res_ok_ || !ntri || tri_base + ntri > kResTris) return;
  const int64_t q0 = res_timing_ ? qpc_now() : 0;
  D3D11_BOX bc{UINT(tri_base * 3 * sizeof(ResCorner)), 0, 0, UINT((tri_base + ntri) * 3 * sizeof(ResCorner)), 1, 1};
  D3D11_BOX bt{UINT(tri_base * sizeof(ResTri)), 0, 0, UINT((tri_base + ntri) * sizeof(ResTri)), 1, 1};
  ctx_->UpdateSubresource(res_corners_.Get(), 0, &bc, c, 0, 0);
  ctx_->UpdateSubresource(res_tris_.Get(), 0, &bt, t, 0, 0);
  if (res_timing_) res_stats_.upload_q += qpc_now() - q0;
}

void Renderer::res_colors(uint32_t tri_base, const uint32_t* rgba, uint32_t ntri) {
  if (!res_ok_ || !ntri || tri_base + ntri > kResTris) return;
  const int64_t q0 = res_timing_ ? qpc_now() : 0;
  D3D11_BOX b{UINT(tri_base * 12), 0, 0, UINT((tri_base + ntri) * 12), 1, 1};
  ctx_->UpdateSubresource(res_colors_.Get(), 0, &b, rgba, 0, 0);
  if (res_timing_) res_stats_.upload_q += qpc_now() - q0;
}

uint32_t Renderer::res_instance(const ResInstance& inst) {
  if (res_inst_cpu_.size() >= kResMaxInst) return ~0u;
  if (inst.fade_on != 0.0f && inst.fade_start > 0.0f) object_fade_start_ = inst.fade_start;
  res_inst_cpu_.push_back(inst);
  return uint32_t(res_inst_cpu_.size() - 1);
}

void Renderer::water_order_note(const Snapshot& s, bool resident) {
  if (!world_drawing_) return;
  const bool blended = (s.blend & 0xffff) != (GR_BLEND_ONE | (GR_BLEND_ZERO << 8));
  const bool water = (s.c.flags[0] & 1024) != 0;
  if (water && blended) {
    if (!water_seen_) ++water_frames_;
    water_seen_ = true;
    return;
  }
  if (!water_seen_ || water) return;
  if (resident) ++after_water_res_;
  else if (s.depth & 16) ++after_water_depth_;
  else if (blended) ++after_water_blend_;
}

void Renderer::res_push(uint32_t tri_base, uint32_t ntri, uint32_t inst, float s_scale, float t_scale) {
  if (cur_ui_) {
    cur_ui_ = false;
    dirty_ = true;
  }
  ensure_state(true);
  if (!verts_.empty()) flush();  // Keep the draw order of same-state triangles.
  if (!res_list_.empty() && (s_scale != res_st_[0] || t_scale != res_st_[1])) flush_res();
  if (res_list_.empty()) res_st_[0] = s_scale, res_st_[1] = t_scale;
  const size_t at = res_list_.size();
  res_list_.resize(at + size_t(ntri) * 6);
  uint32_t* p = res_list_.data() + at;
  const uint32_t hi = (snap_array_ ? cur_slice_ << 16 : 0u) | inst;
  for (uint32_t t = 0; t < ntri; ++t, p += 6) {
    const uint32_t v = (tri_base + t) << 2;
    p[0] = v, p[1] = hi, p[2] = v | 1, p[3] = hi, p[4] = v | 2, p[5] = hi;
  }
}

void Renderer::upload_instances() {
  if (res_inst_sent_ >= res_inst_cpu_.size()) return;
  const size_t n = res_inst_cpu_.size() - res_inst_sent_;
  if (res_map_inst_) {
    D3D11_MAPPED_SUBRESOURCE m;
    const D3D11_MAP mode = res_inst_sent_ == 0 ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE;
    if (SUCCEEDED(ctx_->Map(res_inst_.Get(), 0, mode, 0, &m))) {
      std::memcpy(static_cast<ResInstance*>(m.pData) + res_inst_sent_, res_inst_cpu_.data() + res_inst_sent_,
                  n * sizeof(ResInstance));
      ctx_->Unmap(res_inst_.Get(), 0);
    }
  } else {
    D3D11_BOX b{UINT(res_inst_sent_ * sizeof(ResInstance)), 0, 0, UINT(res_inst_cpu_.size() * sizeof(ResInstance)), 1, 1};
    ctx_->UpdateSubresource(res_inst_.Get(), 0, &b, res_inst_cpu_.data() + res_inst_sent_, 0, 0);
  }
  res_inst_sent_ = res_inst_cpu_.size();
}

void Renderer::draw_res_list(const Snapshot& s, const float st[2], const uint32_t* list, size_t nverts) {
  const bool timing = res_timing_;
  const int64_t q0 = timing ? qpc_now() : 0;
  upload_instances();
  const int64_t q1 = timing ? qpc_now() : 0;
  if (timing) res_stats_.update_q += q1 - q0;
  const float cbv[20] = {2.0f / game_w_, 2.0f / game_h_, origin_ == GR_ORIGIN_LOWER_LEFT ? 1.0f : 0.0f, 0.0f,
                        st[0], st[1]};
  D3D11_MAPPED_SUBRESOURCE m;
  if (!res_cb_valid_ || std::memcmp(cbv, res_cb_, sizeof(cbv)) != 0) {
    if (SUCCEEDED(ctx_->Map(cb_res_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
      std::memcpy(m.pData, cbv, sizeof(cbv));
      ctx_->Unmap(cb_res_.Get(), 0);
      std::memcpy(res_cb_, cbv, sizeof(cbv));
      res_cb_valid_ = true;
    }
  }
  bind_vs(true);
  ID3D11BlendState* blend = nullptr;
  ID3D11DepthStencilState* depth = nullptr;
  bind_snapshot(s, &blend, &depth);
  bind_target(1);
  set_om(blend, depth);
  const int64_t q2 = timing ? qpc_now() : 0;
  if (!probe_running_ && !ip_replaying_) {
    if (planar_recording()) planar_record(s, st, list, nverts);
    if (config().interp_probe) probe_record(s, st, list, nverts);
    if (ip_recording()) ip_record_res(s, st, list, nverts);
  }
  while (nverts) {
    const UINT n = UINT(std::min<size_t>(nverts, kResListVerts));
    D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
    if (res_list_offset_ + n > kResListVerts) {
      res_list_offset_ = 0;
      mode = D3D11_MAP_WRITE_DISCARD;
    }
    if (FAILED(ctx_->Map(res_list_buf_.Get(), 0, mode, 0, &m))) break;
    std::memcpy(static_cast<uint32_t*>(m.pData) + size_t(res_list_offset_) * 2, list, size_t(n) * 8);
    ctx_->Unmap(res_list_buf_.Get(), 0);
    ctx_->Draw(n, res_list_offset_);
    if (dump_active_) dump_pixel("res");
    ++res_stats_.flushes;
    res_stats_.tris += n / 3;
    res_list_offset_ += n;
    list += size_t(n) * 2;
    nverts -= n;
  }
  if (timing) {
    res_stats_.map_q += q2 - q1;
    res_stats_.draw_q += qpc_now() - q2;
  }
}

void Renderer::flush_res() {
  if (res_list_.empty()) return;
  if (dump_active_)
    dump_note("res draws n=%zu smp=%02x st=%.4g,%.4g dk=%02x bl=%08x water=%u t0=%x lod%d-%d asp%d fmt%d at=%u/%.0f fog=%u cc=%u/%u/%u/%u "
              "ac=%u/%u/%u/%u tc0=%u/%u tmu0 rgb %d/%d alpha %d/%d inv %d/%d chroma %d flags0 %x",
              res_list_.size() / 2, snap_.sampler[0], res_st_[0], res_st_[1], snap_.depth, snap_.blend, (snap_.c.flags[0] >> 10) & 1, st_.tmu[0].addr,
              st_.tmu[0].large_lod, st_.tmu[0].small_lod, st_.tmu[0].aspect, st_.tmu[0].format, snap_.c.flags[1],
              snap_.c.misc[0], snap_.c.flags[2], snap_.c.cc[0], snap_.c.cc[1], snap_.c.cc[2], snap_.c.cc[3], snap_.c.ac[0],
              snap_.c.ac[1], snap_.c.ac[2], snap_.c.ac[3], snap_.c.tc0[0], snap_.c.tc0[2], st_.tmu[0].rgb_func,
              st_.tmu[0].rgb_factor, st_.tmu[0].alpha_func, st_.tmu[0].alpha_factor, st_.tmu[0].rgb_invert,
              st_.tmu[0].alpha_invert, st_.chroma, snap_.c.flags[0]);
  if (scene_rtv_ && res_ok_ && !snap_.ui && !snap_.backdrop) {
    water_order_note(snap_, true);
    draw_res_list(snap_, res_st_, res_list_.data(), res_list_.size() / 2);
  }
  res_list_.clear();
}


void Renderer::detect_vertex_stride(int count, const GrVertex* list) {
  int n = std::min(count, 4);
  bool ok[2] = {true, true};
  const int strides[2] = {60, 72};
  for (int s = 0; s < 2; ++s) {
    for (int i = 1; i < n; ++i) {
      ok[s] = ok[s] && plausible(*reinterpret_cast<const GrVertex*>(reinterpret_cast<const char*>(list) + i * strides[s]));
    }
  }
  if (ok[0] != ok[1]) {
    vertex_stride_ = ok[0] ? 60 : 72;
    U9R_LOG("glide: GrVertex stride detected as %d bytes", vertex_stride_);
  }
}

const GrVertex& Renderer::vertex_at(const GrVertex* list, int i) {
  int stride = vertex_stride_ ? vertex_stride_ : 60;
  return *reinterpret_cast<const GrVertex*>(reinterpret_cast<const char*>(list) + i * stride);
}

void Renderer::draw_polygon(int count, const GrVertex* list) {
  frame_trace::count_poly();
  if (dump_active_) dump_note_caller();
  if (!list || count < 3) return;
  if (!vertex_stride_) detect_vertex_stride(count, list);
  for (int i = 1; i + 1 < count; ++i) push_tri(vertex_at(list, 0), vertex_at(list, i), vertex_at(list, i + 1));
}

void Renderer::draw_line(const GrVertex* a, const GrVertex* b) {
  if (!a || !b) return;
  float dx = b->x - a->x, dy = b->y - a->y;
  float len = std::sqrt(dx * dx + dy * dy);
  if (len <= 0.0f) return;
  float nx = -dy / len * 0.5f, ny = dx / len * 0.5f;
  GrVertex q[4] = {*a, *a, *b, *b};
  q[0].x += nx, q[0].y += ny, q[1].x -= nx, q[1].y -= ny;
  q[2].x -= nx, q[2].y -= ny, q[3].x += nx, q[3].y += ny;
  push_tri(q[0], q[1], q[2]);
  push_tri(q[0], q[2], q[3]);
}

void Renderer::draw_point(const GrVertex* a) {
  if (!a) return;
  GrVertex q[4] = {*a, *a, *a, *a};
  q[1].x += 1, q[2].x += 1, q[2].y += 1, q[3].y += 1;
  push_tri(q[0], q[1], q[2]);
  push_tri(q[0], q[2], q[3]);
}

void Renderer::tex_source(int tmu, uint32_t addr, const GrTexInfo& info) {
  if (tmu < 0 || tmu >= kNumTmus) return;
  TmuState& t = st_.tmu[tmu];
  t.addr = addr;
  t.small_lod = info.smallLod;
  t.large_lod = info.largeLod;
  t.aspect = info.aspectRatio;
  t.format = info.format;
  t.sourced = true;
  // Near water is translucent and drawn later from the engine's sorted lists, with the same textures.
  if (water_pass_ && tmu == 0 && water_tex_.insert(addr).second && config().trace_post)
    U9R_LOG("water tex: +%08x ctx %d format %d lod %d-%d aspect %d (%zu tagged)", addr, water_ctx_, info.format,
            info.largeLod, info.smallLod, info.aspectRatio, water_tex_.size());
  dirty_ = true;
}

void Renderer::tex_download(int tmu, uint32_t addr, const GrTexInfo& info) {
  if (!device_) return;
  // The batch may reference the texture being replaced.
  LARGE_INTEGER t0, t1, t2;
  QueryPerformanceCounter(&t0);
  flush();
  QueryPerformanceCounter(&t1);
  texmem_.download(tmu, addr, info);
  if (!water_pass_ && tmu == 0 && water_tex_.erase(addr) && config().trace_post)  // Replaced by something else.
    U9R_LOG("water tex: -%08x (%zu tagged)", addr, water_tex_.size());
  QueryPerformanceCounter(&t2);
  if (pop_trace::enabled() && info.data)
    pop_trace::note_download(info.data, tex_mem_required(info.smallLod, info.largeLod, info.aspectRatio, info.format),
                             info.format);
  frame_trace::add_tex_time(t1.QuadPart - t0.QuadPart, t2.QuadPart - t1.QuadPart);
  snap_.srv[0] = snap_.srv[1] = nullptr;
  dirty_ = true;
}

void Renderer::tex_download_table(int tmu, int type, const void* data, int start, int end) {
  flush();
  texmem_.download_table(tmu, type, data, start, end);
  dirty_ = true;
}

void Renderer::fog_table(const uint8_t* table) {
  if (!cb_fog_ || !table) return;
  // An unchanged table must not end the pending batch.
  if (fog_set_ && std::memcmp(fog_table_, table, sizeof(fog_table_)) == 0) return;
  fog_set_ = true;
  flush();
  std::memcpy(fog_table_, table, sizeof(fog_table_));
  if (dump_active_) dump_fog_table("fog table set");
  upload_fog();
}

void Renderer::upload_fog() {
  if (!cb_fog_) return;
  float f[68 + kFogExt] = {};
  for (int i = 0; i < 64; ++i) f[i] = fog_table_[i] / 255.0f;
  f[64] = config().fog_scale;
  f[65] = post_fog_active() ? 1.0f : 0.0f;
  std::memcpy(f + 68, fog_ext_, sizeof(fog_ext_));
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ctx_->Map(cb_fog_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
    std::memcpy(m.pData, f, sizeof(f));
    ctx_->Unmap(cb_fog_.Get(), 0);
  }
}

void Renderer::clear(GrColor_t color, uint8_t alpha, uint16_t depth) {
  if (!scene_rtv_) return;
  flush();
  if (dump_active_) dump_note("clear color=%08x alpha=%u depth=%04x mask=%d", color, alpha, depth, st_.depth_mask);
  post_time(kPmFrame);
  float c[4];
  unpack_color(color, c);
  c[3] = alpha / 255.0f;
  ctx_->ClearRenderTargetView(scene_rtv_.Get(), c);
  if (ip_recording()) {
    const bool w_mode = st_.depth_mode == GR_DEPTHBUFFER_WBUFFER || st_.depth_mode == GR_DEPTHBUFFER_WBUFFER_COMPARE_TO_BIAS;
    ip_record_clear(c, st_.depth_mask != 0, w_mode ? (depth >= 0xfff0 ? 0.0f : 1.0f) : depth / 65535.0f);
  }
  if (ui_used_) {
    float none[4] = {};
    ctx_->ClearRenderTargetView(ui_rtv_.Get(), none);
    ui_used_ = false;
  }
  if (ui_bg_used_) {
    float none[4] = {};
    ctx_->ClearRenderTargetView(ui_bg_rtv_.Get(), none);
    ui_bg_used_ = false;
  }
  if (st_.depth_mask) {
    bool w_mode = st_.depth_mode == GR_DEPTHBUFFER_WBUFFER || st_.depth_mode == GR_DEPTHBUFFER_WBUFFER_COMPARE_TO_BIAS;
    float d = w_mode ? (depth >= 0xfff0 ? 0.0f : 1.0f) : depth / 65535.0f;
    ctx_->ClearDepthStencilView(dsv_.Get(), D3D11_CLEAR_DEPTH, d, 0);
    scene_clear_depth_ = d;
    if (water_deferred_ && water_dsv_) {
      float none[4] = {};
      ctx_->ClearDepthStencilView(water_dsv_.Get(), D3D11_CLEAR_DEPTH, d, 0);
      ctx_->ClearRenderTargetView(water_rtv_.Get(), none);
      water_deferred_ = false;
    }
  }
}

void Renderer::draw_fullscreen(ID3D11ShaderResourceView* srv, ID3D11PixelShader* ps, ID3D11SamplerState* smp,
                               ID3D11BlendState* blend) {
  ctx_->IASetInputLayout(nullptr);
  ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx_->VSSetShader(vs_present_.Get(), nullptr, 0);
  ctx_->PSSetShader(ps, nullptr, 0);
  ctx_->PSSetShaderResources(0, 1, &srv);
  ctx_->PSSetSamplers(0, 1, &smp);
  ctx_->PSSetConstantBuffers(0, 1, cb_present_.GetAddressOf());
  ctx_->OMSetBlendState(blend ? blend : opaque_.Get(), nullptr, 0xffffffff);
  ctx_->OMSetDepthStencilState(no_depth_.Get(), 0);
  ctx_->RSSetState(raster_.Get());
  ctx_->Draw(3, 0);
  ID3D11ShaderResourceView* none[kNumTmus] = {};
  ctx_->PSSetShaderResources(0, kNumTmus, none);
  pipeline_bound_ = false;
  snap_ = Snapshot{};
  dirty_ = true;
}

// final_ = scene (MSAA resolved, SSAA box-filtered to output size) + UI layer on top.
void Renderer::compose() {
  flush();
  if (config().trace_post) {
    // u9.exe CPU time of this frame: from the last Present's return to the frame being composed.
    const int64_t now = qpc_now();
    cpu_ms_ = cpu_frame_start_ ? float(double(now - cpu_frame_start_) * qpc_ms()) : 0.0f;
  }
  const bool post = post_run();
  post_time(kPmComposite);  // Closes the frame's marks when post_run returned early.
  shadow_casters_.clear();  // Recorded by mesh_path for this frame only.
  if (!post && msaa_ > 1) ctx_->ResolveSubresource(scene_resolve_.Get(), 0, scene_.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
  float params[4] = {1.0f / gamma_, float(scale_), config().taa_sharpen, 0};
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ctx_->Map(cb_present_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
    std::memcpy(m.pData, params, sizeof(params));
    ctx_->Unmap(cb_present_.Get(), 0);
  }
  ID3D11ShaderResourceView* color = post ? post_srv_.Get() : scene_srv_.Get();
  if (journal_live_ || (config().separate_ui && map_open())) color = journal_dof(color);
  ID3D11ShaderResourceView* scene = taa_resolve(color);
  last_world_srv_ = scene;
  // Sharpening only on the TAA result at output size (InternalScale 1, RenderScale 100).
  const bool upscale = rt_w_ < scene_w_ && ps_upscale_;
  const bool sharpen = scene != color && scale_ == 1 && !upscale && ps_sharpen_ && config().taa_sharpen > 0.0f;
  D3D11_VIEWPORT vp{0, 0, float(scene_w_), float(scene_h_), 0, 1};
  ctx_->OMSetRenderTargets(1, final_rtv_.GetAddressOf(), nullptr);
  ctx_->RSSetViewports(1, &vp);
  if (upscale)
    draw_fullscreen(scene, ps_upscale_.Get(), linear_clamp_.Get());
  else
    draw_fullscreen(scene, scale_ > 1 ? ps_downsample_.Get() : sharpen ? ps_sharpen_.Get() : ps_copy_.Get(),
                    point_clamp_.Get());
  if (ui_used_) draw_fullscreen(ui_srv_.Get(), ps_copy_.Get(), point_clamp_.Get(), premultiplied_.Get());
}

// grBufferSwap blocks until the next emulated Voodoo refresh, like stock nGlide (whose swap takes
// ~12.7 ms of the 16 ms frame). u9.exe's own frame limiter otherwise waits between reading a mouse
// message and warping the cursor (14 ms apart instead of 0.24 ms, measured with TraceInput), so
// motion during the wait is applied against a stale position and the camera jitters back and forth.
void Renderer::pace_frame() {
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  const int64_t period = int64_t(frame_period_qpc_);
  if (next_frame_qpc_ == 0 || now.QuadPart - next_frame_qpc_ > period) {
    next_frame_qpc_ = now.QuadPart + period;  // First frame, or fell behind: restart the cadence.
    return;
  }
  LARGE_INTEGER freq;
  QueryPerformanceFrequency(&freq);
  const int64_t t_wait = now.QuadPart;
  for (;;) {
    QueryPerformanceCounter(&now);
    int64_t left = next_frame_qpc_ - now.QuadPart;
    if (left <= 0) break;
    double ms = 1000.0 * double(left) / double(freq.QuadPart);
    if (ms > 2.0) Sleep(DWORD(ms - 1.5));  // Timer resolution is 1 ms (timeBeginPeriod in grGlideInit).
    else YieldProcessor();
  }
  frame_trace::add_pace(now.QuadPart - t_wait);
  next_frame_qpc_ += period;
}

namespace {

// [Debug] TracePresent: per-frame swap timing and DXGI frame statistics (which vblank each present
// reached), buffered and logged every 120 frames so file writes do not disturb the timing.
struct PresentTrace {
  std::string buf;
  unsigned frames = 0;
  LARGE_INTEGER freq{};
  double ms(int64_t qpc) const { return 1000.0 * double(qpc) / double(freq.QuadPart); }
} g_ptrace;

int64_t qpc_now() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart;
}

}  // namespace

void Renderer::swap() {
  // The journal draws its capture every frame while open; a frame without it ends the backdrop, or
  // later UI-plane draws of the same signature (the underwater sky overlay) would show the old capture.
  if (backdrop_valid_ && !backdrop_drawn_ && backdrop_frame_ != frame_index_) backdrop_valid_ = false;
  backdrop_drawn_ = false;
  ++frame_index_;
  if (!swapchain_) return;
  const bool trace = config().trace_present;
  const int64_t t_enter = qpc_now();
  flush();
  if (ip_recording()) ip_run();
  ip_frame_end();
  res_inst_cpu_.clear();
  res_inst_sent_ = 0;
  gpu_mark(1);
  pace_frame();
  const int64_t t_paced = qpc_now();

  const int64_t t_compose0 = qpc_now();
  const bool was_live = journal_live_;  // post_frame_end clears it before the timing log below.
  compose();
  const int64_t t_compose1 = qpc_now();
  if (config().interp_probe) probe_run();
  fog_view_update();
  taa_frame_end();
  post_frame_end();
  if (dump_active_ && probe_file_ != INVALID_HANDLE_VALUE) probe_frame_end();
  float black[4] = {0, 0, 0, 1};
  ctx_->OMSetRenderTargets(1, backbuffer_rtv_.GetAddressOf(), nullptr);
  ctx_->ClearRenderTargetView(backbuffer_rtv_.Get(), black);
  ctx_->RSSetViewports(1, &present_vp_);
  bool exact = UINT(present_vp_.Width) == scene_w_ && UINT(present_vp_.Height) == scene_h_;
  draw_fullscreen(final_srv_.Get(), ps_present_.Get(), exact ? point_clamp_.Get() : linear_clamp_.Get());

  const int64_t t_present = qpc_now();
  if (open_log_frames_ > 0) {
    --open_log_frames_;
    const double ms = qpc_ms();
    U9R_LOG("journal open frame %u: game %.1f ms before swap, pace %.1f, compose %.1f (journal live %d), present %.1f ms",
            frame_index_, last_present_qpc_ ? double(t_enter - last_present_qpc_) * ms : 0.0,
            double(t_paced - t_enter) * ms, double(t_compose1 - t_compose0) * ms, was_live ? 1 : 0,
            double(t_present - t_compose1) * ms);
  }
  if (last_present_qpc_) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    overlay_.add_frame(float(1000.0 * double(t_present - last_present_qpc_) / double(f.QuadPart)));
  }
  last_present_qpc_ = t_present;
  // Polled here because the game owns the window procedure; edge-triggered.
  if (const int k = config().texture_array_key) {
    const bool down = key_down_in_game(k);
    if (down && !tex_array_key_down_) {
      tex_arrays_on_ = !tex_arrays_on_;
      dirty_ = true;
      U9R_LOG("d3d11: texture arrays %s (hotkey)", tex_arrays_on_ ? "on" : "off");
    }
    tex_array_key_down_ = down;
  }
  post_poll_key();
  bool key = key_down_in_game(config().overlay_key);
  if (key && !overlay_key_down_) overlay_mode_ = (overlay_mode_ + 1) % 2;
  overlay_key_down_ = key;
  {
    D3D11_TEXTURE2D_DESC bd{};
    Com<ID3D11Texture2D> bb;
    if (SUCCEEDED(swapchain_->GetBuffer(0, IID_PPV_ARGS(&bb))) && bb) bb->GetDesc(&bd);
    quick_save::frame();
    shield::frame();
    rest_trace::frame();
    if (quest_log::frame(device_.Get(), ctx_.Get(), bd.Width, bd.Height)) pipeline_bound_ = false;
  }
  const bool overlay_on = overlay_mode_ != 0;
  // TracePops stamps the number of the frame just drawn (the one pop_trace rows carry).
  const int64_t stamp = pop_trace::enabled() ? int64_t(frame_index_) - 1 : -1;
  if ((overlay_on || stamp >= 0) && overlay_ready_) {
    D3D11_TEXTURE2D_DESC bd;
    Com<ID3D11Texture2D> bb;
    if (SUCCEEDED(swapchain_->GetBuffer(0, IID_PPV_ARGS(&bb))) && bb) {
      bb->GetDesc(&bd);
      overlay_.draw(ctx_.Get(), bd.Width, bd.Height, overlay_on, stamp, nullptr);
    }
    pipeline_bound_ = false;  // The overlay sets its own blend state, so cached bindings are stale.
  }
  gpu_mark(2);
  // Default (VSync=0) matches stock nGlide (PresentMon: D3D9, sync interval 0, tearing allowed,
  // independent flip): pace_frame sets the cadence and a VRR display scans each frame out ~4 ms
  // after Present. Sync interval 1 added a variable flip delay that pushed frames past the panel's
  // 48 Hz hold limit, so it repeated the old image (11-15% of frames >3 ms off vs 2% for nGlide).
  const bool vsync = config().vsync;
  HRESULT hr = swapchain_->Present(vsync ? 1 : 0, !vsync && allow_tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
  if (FAILED(hr)) {
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG ||
        hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR)
      device_lost(hr);
    U9R_LOG("d3d11: Present failed (0x%08lx)", hr);
  }
  // Success codes too: DXGI_STATUS_OCCLUDED means another device owns the screen (the GOG movie
  // wrapper's DirectDraw after a skipped movie is the suspect, RE_NOTES "Movie skip freeze").
  if (hr != present_status_) {
    U9R_LOG("d3d11: Present status 0x%08lx -> 0x%08lx at frame %u", static_cast<unsigned long>(present_status_),
            static_cast<unsigned long>(hr), frame_index_);
    present_status_ = hr;
  }
  if (config().trace_post) {
    const int64_t now = qpc_now();
    interval_ms_ = last_present_ ? float(double(now - last_present_) * qpc_ms()) : 0.0f;
    last_present_ = cpu_frame_start_ = now;
  }
  if (trace) {
    const int64_t t_done = qpc_now();
    if (!g_ptrace.freq.QuadPart) {
      QueryPerformanceFrequency(&g_ptrace.freq);
      DEVMODEW dm{};
      dm.dmSize = sizeof(dm);
      EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm);
      U9R_LOG("present trace: display %lu Hz, vsync %d, tearing %d", dm.dmDisplayFrequency, vsync, allow_tearing_);
    }
    DXGI_FRAME_STATISTICS fs{};
    HRESULT fhr = swapchain_->GetFrameStatistics(&fs);
    UINT last = 0;
    swapchain_->GetLastPresentCount(&last);
    // DXGI_FRAME_PRESENTATION_MODE: 0 composed (DWM), 1 overlay, 2 none, 3 composition failure.
    int mode = -1;
    Com<IDXGISwapChainMedia> media;
    DXGI_FRAME_STATISTICS_MEDIA fsm{};
    if (SUCCEEDED(swapchain_.As(&media)) && SUCCEEDED(media->GetFrameStatisticsMedia(&fsm))) {
      mode = int(fsm.CompositionMode);
    }
    char line[200];
    std::snprintf(line, sizeof(line),
                  "pr t=%.2f flush+pace=%.2f present=%.2f last=%u stats=%08lx pc=%u prc=%u src=%u sync=%.2f mode=%d\n",
                  g_ptrace.ms(t_enter), g_ptrace.ms(t_paced - t_enter), g_ptrace.ms(t_done - t_present), last,
                  static_cast<unsigned long>(fhr), fs.PresentCount, fs.PresentRefreshCount, fs.SyncRefreshCount,
                  g_ptrace.ms(fs.SyncQPCTime.QuadPart), mode);
    g_ptrace.buf += line;
    gpu_collect(g_ptrace.buf);
    if (++g_ptrace.frames % 120 == 0) {
      U9R_LOG("present trace block\n%s", g_ptrace.buf.c_str());
      g_ptrace.buf.clear();
    }
  }
  // FLIP_DISCARD unbinds the back buffer after Present.
  ctx_->OMSetRenderTargets(0, nullptr, nullptr);
  dump_poll();
}

void Renderer::dump_fog_table(const char* what) {
  std::string t;
  char b[8];
  for (uint8_t v : fog_table_) std::snprintf(b, sizeof(b), " %u", v), t += b;
  dump_note("%s color=%08x mode=%d:%s", what, st_.fog_color, st_.fog_mode, t.c_str());
}

void Renderer::dump_note(const char* fmt, ...) {
  char line[512];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(line, sizeof(line), fmt, args);
  va_end(args);
  dump_ += line;
  dump_ += '\n';
}

// Runs after Present: closes a dump that covered the frame just presented, or arms one for the next.
void Renderer::dump_poll() {
  if (dump_active_) {
    dump_active_ = dump_frames_left_ > 1;
    if (dump_frames_left_) --dump_frames_left_;
    dump_batch_ = 0;
    dump_caller_[0] = 0;
    if (dump_active_) {
      dump_reset_bounds();
      snap_ = Snapshot{};
      dirty_ = true;
    }
    if (!dump_active_ && probe_file_ != INVALID_HANDLE_VALUE) {
      CloseHandle(probe_file_);
      probe_file_ = INVALID_HANDLE_VALUE;
    }
    dump_pixel_log();
    U9R_LOG("frame dump %u (dm: depth mode, dk: depth key en|func<<1|mask<<4, bl: blend src|dst<<8|asrc<<16|adst<<24, "
            "smp: min|mag<<1|clampS<<2|clampT<<3|mip<<4|mipblend<<5)\n%s",
            dump_count_++, dump_.c_str());
    dump_.clear();
  }
  bool key = key_down_in_game(config().frame_dump_key);
  // TraceJournal: one dump on the 10th frame of each world map opening (any key closes the map, so
  // the dump key cannot be used while it is open).
  static unsigned map_frames = 0;
  map_frames = map_open() ? map_frames + 1 : 0;
  if (config().trace_journal && map_frames == 10) key = true;
  if (key && !dump_key_down_) {
    camera::dump_state();
    dump_active_ = true;
    if (config().frame_probe && probe_file_ == INVALID_HANDLE_VALUE) {
      wchar_t path[MAX_PATH];
      GetModuleFileNameW(nullptr, path, MAX_PATH);
      if (wchar_t* slash = wcsrchr(path, L'\\'))
        swprintf_s(slash + 1, MAX_PATH - (slash + 1 - path), L"u9r_probe_%u.bin", dump_count_);
      probe_file_ = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
      probe_buf_.clear();
      probe_seq_ = 0;
      U9R_LOG("frame probe: writing %ls", path);
    }
    dump_frames_left_ = unsigned(config().frame_dump_frames);
    dump_batch_ = 0;
    dump_reset_bounds();
    dump_fog_table("fog table current");
    snap_ = Snapshot{};  // Forces snapshot() to record snap_info_ for the first batch.
    dirty_ = true;
  }
  dump_key_down_ = key;
}

// u9.exe reads the screen at game size (854x480) to build the journal backdrop (0x561f40); final_ is
// at output size. The game-size pick runs on the GPU (ps_lfb_pick), so 1.6 MB instead of the whole
// output frame crosses to the CPU, and the conversion loop only sees game pixels.
void Renderer::read_back() {
  if (dump_active_) dump_note("lfb read");
  // The only LFB read is the journal capture (0x561f40). Its pixels also become the save game's
  // picture of the place (user 2026-11-30: saves had none while the read was skipped). With the live
  // world behind the book the capture's own world draw is skipped (object_fade.cpp), so the picture
  // comes from the previous frame's world image (post + TAA, before the UI layer: the engine's
  // capture has no HUD either), one tick older and from the same view; no compose or world draw.
  const int64_t t0 = qpc_now();
  ID3D11ShaderResourceView* src = final_srv_.Get();
  if (journal_live_possible()) {
    if (last_world_srv_) src = last_world_srv_.Get();
  } else {
    compose();
    ctx_->CopyResource(backdrop_.Get(), final_.Get());
  }
  const int64_t t_composed = qpc_now();
  backdrop_valid_ = true;
  backdrop_frame_ = frame_index_;
  {
    Com<ID3D11Resource> r;
    src->GetResource(&r);
    Com<ID3D11Texture2D> t;
    D3D11_TEXTURE2D_DESC td{};
    if (SUCCEEDED(r.As(&t))) t->GetDesc(&td);
    const int params[4] = {int(td.Width ? td.Width : scene_w_), int(td.Height ? td.Height : scene_h_), game_w_, game_h_};
    D3D11_MAPPED_SUBRESOURCE pm;
    if (SUCCEEDED(ctx_->Map(cb_lfb_pick_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &pm))) {
      std::memcpy(pm.pData, params, sizeof(params));
      ctx_->Unmap(cb_lfb_pick_.Get(), 0);
    }
  }
  D3D11_VIEWPORT vp{0, 0, float(game_w_), float(game_h_), 0, 1};
  ctx_->OMSetRenderTargets(1, lfb_pick_rtv_.GetAddressOf(), nullptr);
  ctx_->RSSetViewports(1, &vp);
  ctx_->PSSetConstantBuffers(1, 1, cb_lfb_pick_.GetAddressOf());
  draw_fullscreen(src, ps_lfb_pick_.Get(), point_clamp_.Get());
  ctx_->CopyResource(lfb_pick_staging_.Get(), lfb_pick_.Get());
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(ctx_->Map(lfb_pick_staging_.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
  const int64_t t_mapped = qpc_now();
  for (int y = 0; y < game_h_; ++y) {
    const auto* p = reinterpret_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
    uint16_t* out = lfb_read_.data() + size_t(y) * game_w_;
    for (int x = 0; x < game_w_; ++x, p += 4)
      out[x] = uint16_t(((p[0] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[2] >> 3));
  }
  ctx_->Unmap(lfb_pick_staging_.Get(), 0);
  // Journal opening spike (user 2026-11-29): what the capture and the next frames cost.
  const double ms = qpc_ms();
  U9R_LOG("journal capture: compose %.1f ms, GPU wait + map %.1f ms, convert %.1f ms", double(t_composed - t0) * ms,
          double(t_mapped - t_composed) * ms, double(qpc_now() - t_mapped) * ms);
  open_log_frames_ = 4;
}

// The previous readback (whole output frame to the CPU, picked there), kept to check read_back.
void Renderer::read_back_full(std::vector<uint16_t>& out) {
  compose();
  ctx_->CopyResource(readback_.Get(), final_.Get());
  out.assign(size_t(game_w_) * game_h_, 0);
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(ctx_->Map(readback_.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
  for (int y = 0; y < game_h_; ++y) {
    UINT sy = UINT((y + 0.5) * scene_h_ / game_h_);
    const auto* row = reinterpret_cast<const uint8_t*>(m.pData) + size_t(sy) * m.RowPitch;
    for (int x = 0; x < game_w_; ++x) {
      const uint8_t* p = row + size_t((x + 0.5) * scene_w_ / game_w_) * 4;
      out[size_t(y) * game_w_ + x] = uint16_t(((p[0] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[2] >> 3));
    }
  }
  ctx_->Unmap(readback_.Get(), 0);
}

void Renderer::verify_read_back() {
  if (!scene_) return;
  LARGE_INTEGER f, t0, t1, t2;
  QueryPerformanceFrequency(&f);
  std::vector<uint16_t> full;
  // Alternate which path runs first: the first one also waits for the GPU to finish queued work.
  static int calls = 0;
  const bool pick_first = calls++ % 2 == 0;
  double ms_full = 0, ms_pick = 0;
  QueryPerformanceCounter(&t0);
  if (pick_first) read_back(); else read_back_full(full);
  QueryPerformanceCounter(&t1);
  if (pick_first) read_back_full(full); else read_back();
  QueryPerformanceCounter(&t2);
  const double first = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart);
  const double second = double(t2.QuadPart - t1.QuadPart) * 1000.0 / double(f.QuadPart);
  (pick_first ? ms_pick : ms_full) = first;
  (pick_first ? ms_full : ms_pick) = second;
  size_t diff = 0;
  for (size_t i = 0; i < full.size(); ++i) diff += full[i] != lfb_read_[i];
  U9R_LOG("lfb read check (%s first): full frame %ux%u -> %.2f ms, GPU pick %dx%d -> %.2f ms, %zu of %zu pixels differ",
          pick_first ? "pick" : "full", scene_w_, scene_h_, ms_full, game_w_, game_h_, ms_pick, diff, full.size());
}

bool Renderer::lfb_lock(int type, int buffer, int write_mode, int origin, GrLfbInfo* info) {
  if (!info || !scene_) return false;
  if ((type & 1) == GR_LFB_READ_ONLY) {
    if (buffer == GR_BUFFER_AUXBUFFER) {
      std::fill(lfb_read_.begin(), lfb_read_.end(), uint16_t(0));
    } else {
      read_back();
    }
    info->lfbPtr = lfb_read_.data();
    info->strideInBytes = game_w_ * 2;
    info->writeMode = GR_LFBWRITEMODE_565;
    info->origin = GR_ORIGIN_UPPER_LEFT;
    return true;
  }

  if (write_mode == GR_LFBWRITEMODE_ANY) write_mode = GR_LFBWRITEMODE_565;
  bool wide = write_mode == GR_LFBWRITEMODE_888 || write_mode == GR_LFBWRITEMODE_8888;
  if (!wide && write_mode != GR_LFBWRITEMODE_565 && write_mode != GR_LFBWRITEMODE_555 &&
      write_mode != GR_LFBWRITEMODE_1555) {
    U9R_LOG("glide: unsupported LFB write mode %d", write_mode);
    return false;
  }
  // We cannot see which pixels the game writes, so unwritten pixels keep a magenta key and are
  // skipped when the buffer is composited on unlock.
  uint32_t key = wide ? 0x00ff00ffu : (write_mode == GR_LFBWRITEMODE_565 ? 0xf81fu : 0x7c1fu);
  if (wide) {
    std::fill(lfb_write_.begin(), lfb_write_.end(), key);
  } else {
    auto* p16 = reinterpret_cast<uint16_t*>(lfb_write_.data());
    std::fill(p16, p16 + lfb_write_.size(), uint16_t(key));
  }
  lfb_write_locked_ = true;
  lfb_write_mode_ = write_mode;
  lfb_origin_ = origin;
  info->lfbPtr = lfb_write_.data();
  info->strideInBytes = game_w_ * (wide ? 4 : 2);
  info->writeMode = write_mode;
  info->origin = origin;
  return true;
}

void Renderer::lfb_unlock(int type, int buffer) {
  if ((type & 1) != GR_LFB_WRITE_ONLY || !lfb_write_locked_) return;
  lfb_write_locked_ = false;

  bool wide = lfb_write_mode_ == GR_LFBWRITEMODE_888 || lfb_write_mode_ == GR_LFBWRITEMODE_8888;
  std::vector<uint32_t> rgba(lfb_write_.size());
  const auto* p16 = reinterpret_cast<const uint16_t*>(lfb_write_.data());
  bool any = false;
  for (int y = 0; y < game_h_; ++y) {
    int sy = lfb_origin_ == GR_ORIGIN_LOWER_LEFT ? game_h_ - 1 - y : y;
    for (int x = 0; x < game_w_; ++x) {
      size_t i = size_t(sy) * game_w_ + x;
      uint32_t r, g, b;
      bool written;
      if (wide) {
        uint32_t v = lfb_write_[i];
        written = (v & 0xffffff) != 0xff00ff;
        r = (v >> 16) & 0xff, g = (v >> 8) & 0xff, b = v & 0xff;
      } else {
        uint16_t v = p16[i];
        if (lfb_write_mode_ == GR_LFBWRITEMODE_565) {
          written = v != 0xf81f;
          r = (v >> 11) << 3, g = ((v >> 5) & 63) << 2, b = (v & 31) << 3;
        } else {
          written = (v & 0x7fff) != 0x7c1f;
          r = ((v >> 10) & 31) << 3, g = ((v >> 5) & 31) << 3, b = (v & 31) << 3;
        }
      }
      any |= written;
      rgba[size_t(y) * game_w_ + x] = r | (g << 8) | (b << 16) | (written ? 0xff000000u : 0);
    }
  }
  if (!any) return;

  flush();
  if (dump_active_) dump_note("lfb write buffer=%d mode=%d", buffer, lfb_write_mode_);
  ctx_->UpdateSubresource(lfb_tex_.Get(), 0, nullptr, rgba.data(), game_w_ * 4, 0);
  D3D11_VIEWPORT vp{0, 0, float(rt_w_), float(rt_h_), 0, 1};
  ctx_->OMSetRenderTargets(1, scene_rtv_.GetAddressOf(), nullptr);
  ctx_->RSSetViewports(1, &vp);
  draw_fullscreen(lfb_srv_.Get(), ps_lfb_.Get(), point_clamp_.Get());
  // Front-buffer writes are visible without a swap on real hardware.
  if (buffer == GR_BUFFER_FRONTBUFFER) swap();
}

bool Renderer::lfb_read_region(int buffer, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t stride,
                               void* dst) {
  if (!dst || !scene_ || buffer == GR_BUFFER_AUXBUFFER) return false;
  if (x + w > uint32_t(game_w_) || y + h > uint32_t(game_h_)) return false;
  read_back();
  for (uint32_t row = 0; row < h; ++row) {
    std::memcpy(static_cast<uint8_t*>(dst) + size_t(row) * stride, lfb_read_.data() + size_t(y + row) * game_w_ + x,
                w * 2);
  }
  return true;
}

void Renderer::dump_pixel(const char* tag) {
  if (!scene_) return;
  D3D11_TEXTURE2D_DESC sd;
  scene_->GetDesc(&sd);
  if (sd.SampleDesc.Count > 1 && !dpx_resolve_) {
    D3D11_TEXTURE2D_DESC d = sd;
    d.SampleDesc.Count = 1, d.SampleDesc.Quality = 0;
    d.MipLevels = d.ArraySize = 1;
    d.BindFlags = 0;
    d.MiscFlags = 0;
    if (FAILED(device_->CreateTexture2D(&d, nullptr, &dpx_resolve_))) return;
  }
  ID3D11Texture2D* src = scene_.Get();
  if (sd.SampleDesc.Count > 1) {
    ctx_->ResolveSubresource(dpx_resolve_.Get(), 0, scene_.Get(), 0, sd.Format);
    src = dpx_resolve_.Get();
  }
  char t[96];
  std::snprintf(t, sizeof t, "%s (after dump batch %u, depth key %02x, blend %08x)", tag, dump_batch_, snap_.depth,
                snap_.blend);
  dump_pixel_from(t, src);
}

// Column x, y .. y + rows - 1 of src (rt-sized, RGBA8, one sample) into staging column dpx_tags_.size().
void Renderer::dump_pixel_from(const char* tag, ID3D11Texture2D* src) {
  if (!src || dpx_tags_.size() >= 4096) return;
  D3D11_TEXTURE2D_DESC sd;
  src->GetDesc(&sd);
  const UINT rows = std::min<UINT>(UINT(config().frame_dump_rows), sd.Height);
  D3D11_TEXTURE2D_DESC cur{};
  if (dpx_staging_) dpx_staging_->GetDesc(&cur);
  if (!dpx_staging_ || cur.Height != rows) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = 4096, d.Height = rows, d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dpx_staging_.Reset();
    if (FAILED(device_->CreateTexture2D(&d, nullptr, &dpx_staging_))) return;
  }
  const UINT x = sd.Width * UINT(config().frame_dump_px) / 1000;
  const UINT y = std::min(sd.Height * UINT(config().frame_dump_py) / 1000, sd.Height - rows);
  const D3D11_BOX box{x, y, 0, x + 1, y + rows, 1};
  ctx_->CopySubresourceRegion(dpx_staging_.Get(), 0, UINT(dpx_tags_.size()), 0, 0, src, 0, &box);
  dpx_tags_.emplace_back(tag);
}

void Renderer::dump_pixel_log() {
  if (dpx_tags_.empty() || !dpx_staging_) return;
  D3D11_TEXTURE2D_DESC sd;
  dpx_staging_->GetDesc(&sd);
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ctx_->Map(dpx_staging_.Get(), 0, D3D11_MAP_READ, 0, &m))) {
    const uint8_t* p = static_cast<const uint8_t*>(m.pData);
    auto at = [&](size_t i, UINT r) {
      uint32_t v;
      std::memcpy(&v, p + size_t(r) * m.RowPitch + i * 4, 4);
      return v;
    };
    if (sd.Height == 1) {
      uint32_t prev = 0xffffffffu;
      for (size_t i = 0; i < dpx_tags_.size(); ++i) {
        const uint32_t v = at(i, 0);
        if (v != prev)
          U9R_LOG("dump pixel %zu: rgba %u %u %u %u after %s", i, v & 0xff, (v >> 8) & 0xff, (v >> 16) & 0xff, v >> 24,
                  dpx_tags_[i].c_str());
        prev = v;
      }
    } else {
      // Columns go to a CSV: row, tag, rgba per change of each row (the first entry has every row).
      wchar_t path[MAX_PATH];
      GetModuleFileNameW(nullptr, path, MAX_PATH);
      if (wchar_t* slash = wcsrchr(path, L'\\'))
        swprintf_s(slash + 1, MAX_PATH - (slash + 1 - path), L"u9r_dump_column_%u.csv", dump_count_);
      if (FILE* f = _wfopen(path, L"w")) {
        std::fprintf(f, "entry,row,r,g,b,a,tag\n");
        for (size_t i = 0; i < dpx_tags_.size(); ++i)
          for (UINT r = 0; r < sd.Height; ++r) {
            const uint32_t v = at(i, r);
            if (i == 0 || v != at(i - 1, r))
              std::fprintf(f, "%zu,%u,%u,%u,%u,%u,\"%s\"\n", i, r, v & 0xff, (v >> 8) & 0xff, (v >> 16) & 0xff,
                           v >> 24, dpx_tags_[i].c_str());
          }
        std::fclose(f);
        U9R_LOG("dump column: %zu entries x %u rows at %d/%d permille -> u9r_dump_column_%u.csv", dpx_tags_.size(),
                sd.Height, config().frame_dump_px, config().frame_dump_py, dump_count_);
      }
    }
    ctx_->Unmap(dpx_staging_.Get(), 0);
  }
  dpx_tags_.clear();
}

}  // namespace u9r::glide
