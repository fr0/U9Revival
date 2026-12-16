#include "glide2x/shader_cache.h"
#include "glide2x/quest_log.h"
#include "glide2x/renderer.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "core/config.h"
#include "core/log.h"
#include "glide2x/night_lights.h"
#include "glide2x/shaders.h"
#include "glide2x/sky_table.h"

// Post-processing over the 3D scene before the UI layer is composed (M8). The scene depth holds
// voodoo_w_depth(oow) (or oow without VoodooDepth), oow = (far / 65535) / camera depth, 0 = cleared.

namespace u9r::glide {
namespace {

struct PostConstants {
  float inv[3][4];
  float proj[4];
  float screen[4];
  float fog[4];
  float color[4];
  uint32_t info[4];
  float ao[4];
  float ao2[4];
  float sun[4];
  float sun_col[4];
  float fx[4];
  float fx_size[4];
  float gi[4];
  float gi2[4];
  float tone[4];
  float ssr[4];
  float ssr2[4];
  float cam[4];
  float uw[4];
  float uw2[4];
  float uw3[4];
  float sh[3][4];
  float sh_info[4];
  float sh_dir[4];
  float ao3[4];
  float sh_casc[3][4];
  float planar[4];
  float sky2[4];
  float fx2[4];
  float fx3[4];
  float wat[4];
  float wat2[4];
  float uw4[4];
  float ws[4];
  float ring_info[4];
  float bubble[Renderer::kBubbles][4];
  float bubble_info[4];
  float uw5[4];
  float probe[4];
  float pcss[4];
};

Microsoft::WRL::ComPtr<ID3DBlob> compile_post(const char* entry, const D3D_SHADER_MACRO* defines) {
  Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
  HRESULT hr = u9r::shader_cache::compile(kShaderSource, sizeof(kShaderSource) - 1, "u9r_post", defines, nullptr, entry, "ps_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
  if (FAILED(hr)) {
    U9R_LOG("post: shader %s failed: %s", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
    return nullptr;
  }
  return code;
}

constexpr int kMaxLights = 48;

struct LightConstants {
  float info[4];
  float pos[kMaxLights][4];
  float col[kMaxLights][4];
};

bool invert3(const float m[12], float out[3][4]) {
  const float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9], i = m[10];
  const float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
  if (!(std::fabs(det) > 1e-12f)) return false;
  const float r = 1.0f / det;
  const float v[3][3] = {{(e * i - f * h) * r, (c * h - b * i) * r, (b * f - c * e) * r},
                         {(f * g - d * i) * r, (a * i - c * g) * r, (c * d - a * f) * r},
                         {(d * h - e * g) * r, (b * g - a * h) * r, (a * e - b * d) * r}};
  for (int row = 0; row < 3; ++row) {
    for (int col = 0; col < 3; ++col) out[row][col] = v[row][col];
    out[row][3] = 0.0f;
  }
  return true;
}

}  // namespace

bool Renderer::post_init() {
  post_on_ = true;
  ssao_debug_ = config().ssao_debug ? 1 : 0;
  const D3D_SHADER_MACRO ms[] = {{"POST_MS", "1"}, {nullptr, nullptr}};
  const D3D_SHADER_MACRO vert[] = {{"BLOOM_V", "1"}, {nullptr, nullptr}};
  const D3D_SHADER_MACRO fxmask[] = {{"FX_MASK", "1"}, {nullptr, nullptr}};
  const D3D_SHADER_MACRO fxmask_ms[] = {{"FX_MASK", "1"}, {"FX_MS", "1"}, {nullptr, nullptr}};
  const D3D_SHADER_MACRO over[] = {{"OVER_WATER", "1"}, {nullptr, nullptr}};
  const D3D_SHADER_MACRO over_ms[] = {{"OVER_WATER", "1"}, {"FX_MS", "1"}, {nullptr, nullptr}};
  struct {
    const char* entry;
    const D3D_SHADER_MACRO* defines;
    Com<ID3D11PixelShader>* out;
  } list[] = {{"ps_post_fog", nullptr, &ps_post_fog_},         {"ps_post_fog", ms, &ps_post_fog_ms_},
              {"ps_ssao_depth", nullptr, &ps_ssao_depth_},     {"ps_ssao_depth", ms, &ps_ssao_depth_ms_},
              {"ps_hbao_depth", nullptr, &ps_hbao_depth_},     {"ps_hbao_depth", ms, &ps_hbao_depth_ms_},
              {"ps_xegtao_depth", nullptr, &ps_xg_depth_},     {"ps_xegtao_depth", ms, &ps_xg_depth_ms_},
              {"ps_xegtao_resolve", nullptr, &ps_xg_resolve_}, {"ps_xegtao_accum", nullptr, &ps_xg_accum_},
              {"ps_ssao", nullptr, &ps_ssao_},                 {"ps_ssao_blur", nullptr, &ps_ssao_blur_},
              {"ps_gtao", nullptr, &ps_gtao_},                 {"ps_contact", nullptr, &ps_contact_},
              {"ps_godrays", nullptr, &ps_godrays_}, {"ps_uw_shafts", nullptr, &ps_uw_shafts_},           {"ps_bloom_bright", nullptr, &ps_bloom_bright_},
              {"ps_bloom_bright", ms, &ps_bloom_bright_ms_},   {"ps_bloom_down", nullptr, &ps_bloom_down_},
              {"ps_bloom_down13", nullptr, &ps_bloom_down13_}, {"ps_bloom_up", nullptr, &ps_bloom_up_},
              {"ps_bloom_blur", nullptr, &ps_bloom_h_},        {"ps_bloom_blur", vert, &ps_bloom_v_},
              {"ps_gi_color", nullptr, &ps_gi_color_},         {"ps_gi_color", ms, &ps_gi_color_ms_},
              {"ps_gi", nullptr, &ps_gi_},                     {"ps_gi_blur", nullptr, &ps_gi_blur_},
              {"ps_gib_prep", nullptr, &ps_gib_prep_},         {"ps_gib_prep", ms, &ps_gib_prep_ms_},
              {"ps_gib", nullptr, &ps_gib_},                   {"ps_gib_blur", nullptr, &ps_gib_blur_},
              {"ps_gib_accum", nullptr, &ps_gib_accum_},     {"ps_shore", nullptr, &ps_shore_},
              {"ps_shore", ms, &ps_shore_ms_},
              {"ps_ssr", nullptr, &ps_ssr_},                   {"ps_ssr", ms, &ps_ssr_ms_},
              {"ps_journal_dof", nullptr, &ps_journal_dof_}, {"ps_journal_dof", ms, &ps_journal_dof_ms_},
              {"ps_main", fxmask, &ps_fx_mask_},
              {"ps_main", fxmask_ms, &ps_fx_mask_ms_},
              {"ps_main", over, &ps_over_},                    {"ps_main", over_ms, &ps_over_ms_}};
  for (auto& e : list) {
    auto code = compile_post(e.entry, e.defines);
    if (!code) return false;
    device_->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, e.out->ReleaseAndGetAddressOf());
  }
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = sizeof(PostConstants);
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  D3D11_BUFFER_DESC sb = bd;
  sb.ByteWidth = 16;
  device_->CreateBuffer(&sb, nullptr, &cb_sky_id_);
  D3D11_BUFFER_DESC jb = sb;
  jb.ByteWidth = 32;
  device_->CreateBuffer(&jb, nullptr, &cb_jdof_);
  D3D11_BLEND_DESC md{};
  md.RenderTarget[0].BlendEnable = TRUE;
  md.RenderTarget[0].SrcBlend = md.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
  md.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;  // fx mask: additive light summed, coverage (alpha) as maximum.
  md.RenderTarget[0].SrcBlendAlpha = md.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
  md.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_MAX;
  md.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  device_->CreateBlendState(&md, &blend_max_);
  D3D11_BUFFER_DESC lb = bd;
  lb.ByteWidth = sizeof(LightConstants);
  device_->CreateBuffer(&lb, nullptr, &cb_lights_);
  return SUCCEEDED(device_->CreateBuffer(&bd, nullptr, &cb_post_));
}

// The game's point lights near the camera, from the lighting object [0x78a978]: list at +0x10 (head +4;
// node +4 next, +0xc light), RE_NOTES "Object light list" / "Point-light model". Negative lights and
// the infinite ones (sun, moon) are skipped; the 48 whose reach comes closest to the camera are kept.
void Renderer::lights_update() {
  static_assert(sizeof(LightConstants) == sizeof(light_cb_), "light_cb_ mirrors LightConstants");
  LightConstants lc{};
  const Config& cfg = config();
  light_count_ = 0;
  const auto* lighting = *reinterpret_cast<const uint8_t* const*>(uintptr_t(0x78a978));
  if (cfg.point_lights > 0.0f && lighting && view_valid_) {
    using Item = LightItem;
    std::vector<Item>& items = light_scratch_;
    items.clear();
    const float infinite = *reinterpret_cast<const float*>(uintptr_t(0x748de8));
    const float reach = object_fade_start_ > 0.0f ? object_fade_start_ : 4000.0f;
    // Two lists: +0x10, and the lighting object itself (+0) that 0x4d8b60 appends when +0x68 != 0
    // (its second iterator loop runs with ecx = the lighting object; the altar candles were missing
    // with +0x10 alone, user 2026-11-15).
    light_seen_.clear();
    for (const uint32_t list : {0x10u, 0x0u})
    for (const uint8_t* node = *reinterpret_cast<const uint8_t* const*>(lighting + list + 4); node;
         node = *reinterpret_cast<const uint8_t* const*>(node + 4)) {
      const uint8_t* l = *reinterpret_cast<const uint8_t* const*>(node + 0xc);
      if (!l || light_seen_.size() >= 4096) break;
      if (std::find(light_seen_.begin(), light_seen_.end(), l) != light_seen_.end()) continue;
      light_seen_.push_back(l);
      const uint32_t flags = *reinterpret_cast<const uint32_t*>(l);
      float range = *reinterpret_cast<const float*>(l + 0x28);
      if ((flags & 2) || range == infinite || !(range > 0.0f && range < 1e6f)) continue;
      if (flags & 0x10) range *= *reinterpret_cast<const float*>(lighting + 0x90);
      Item it{};
      std::memcpy(it.pos, l + 0xc, sizeof(it.pos));
      const float dx = it.pos[0] - view_.pos[0], dy = it.pos[1] - view_.pos[1], dz = it.pos[2] - view_.pos[2];
      it.key = std::sqrt(dx * dx + dy * dy + dz * dz) - range;
      if (it.key > reach) continue;
      it.range = range;
      for (int i = 0; i < 3; ++i) it.rgb[i] = float(l[8 + i]) / 255.0f;
      it.wrap = *reinterpret_cast<const float*>(l + 0x24);
      items.push_back(it);
    }
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.key < b.key; });
    const int n = std::min<int>(int(items.size()), kMaxLights);
    for (int i = 0; i < n; ++i) {
      std::memcpy(lc.pos[i], items[i].pos, sizeof(items[i].pos));
      lc.pos[i][3] = items[i].range;
      std::memcpy(lc.col[i], items[i].rgb, sizeof(items[i].rgb));
      lc.col[i][3] = items[i].wrap;
    }
    light_count_ = n;
    lc.info[0] = float(n);
    lc.info[1] = *reinterpret_cast<const float*>(uintptr_t(0x78a984));
    lc.info[2] = *reinterpret_cast<const float*>(uintptr_t(0x78a980));
    lc.info[3] = cfg.point_lights;
  }
  std::memcpy(light_cb_, &lc, sizeof(lc));
}

// TraceLighting, lamp diagnosis (2026-11-16): lighting cache state of the meshes of the objects within
// 600 units of the camera, from the list a new light dirties (0x4d7ec0: [[0xad127c]+0x60]+0x11c, node +4
// next). Meshes: obj +0x174, next +0xc8; cache at mesh +0xa8: +0 bit 0 dirty, bit 1 lit once, bit 2
// lit by 0x4d9ee0 (no point lights), +4 frame of the last relight (lighting +0x78 = current frame).
// Logged when the counts change.
static void mesh_light_census(const float* cam) {
  const auto* lt = *reinterpret_cast<const uint8_t* const*>(uintptr_t(0x78a978));
  if (!cam || !lt || !*reinterpret_cast<const uint32_t*>(lt + 0x50)) return;
  int objs = 0, meshes = 0, cached = 0, dirty = 0, lit = 0, bit2 = 0, never = 0, recent = 0;
  const uint32_t frame = *reinterpret_cast<const uint32_t*>(lt + 0x78);
  __try {
    const auto* map = *reinterpret_cast<const uint8_t* const*>(uintptr_t(0xad127c));
    const auto* holder = map ? *reinterpret_cast<const uint8_t* const*>(map + 0x60) : nullptr;
    if (!holder) return;
    int guard = 0;
    for (const uint8_t* o = *reinterpret_cast<const uint8_t* const*>(holder + 0x11c); o && guard < 100000;
         o = *reinterpret_cast<const uint8_t* const*>(o + 4), ++guard) {
      const float* p = reinterpret_cast<const float*>(o + 0x1bc);
      const float dx = p[0] - cam[0], dy = p[1] - cam[1], dz = p[2] - cam[2];
      if (dx * dx + dy * dy + dz * dz > 600.0f * 600.0f) continue;
      ++objs;
      int mg = 0;
      for (const uint8_t* m = *reinterpret_cast<const uint8_t* const*>(o + 0x174); m && mg < 64;
           m = *reinterpret_cast<const uint8_t* const*>(m + 0xc8), ++mg) {
        ++meshes;
        const auto* c = *reinterpret_cast<const uint32_t* const*>(m + 0xa8);
        if (!c) continue;
        ++cached;
        if (c[0] & 1) ++dirty;
        if (c[0] & 2) ++lit;
        if (c[0] & 4) ++bit2;
        if (c[1] == 0) ++never;
        else if (frame - c[1] < 30) ++recent;
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return;
  }
  static int last[8] = {-1};
  const int now[8] = {objs, meshes, cached, dirty, lit, bit2, never, recent};
  if (std::equal(now, now + 8, last)) return;
  std::copy(now, now + 8, last);
  U9R_LOG("mesh lighting near camera: %d objects, %d meshes (%d cached): dirty %d, lit once %d, bit2 %d, never lit %d, "
          "relit in last 30 frames %d (frame %u)", objs, meshes, cached, dirty, lit, bit2, never, recent, frame);
}

// TraceLighting: every engine light within 1500 units of the camera, from both lists and unfiltered,
// logged whenever that set or any light's fields change (a lamp switched in the Avatar's house lit
// its shade but emitted nothing in the saves that had passed the gypsy, user 2026-11-16).
void Renderer::lights_trace() {
  const auto* lighting = *reinterpret_cast<const uint8_t* const*>(uintptr_t(0x78a978));
  if (!lighting || !view_valid_ || !*reinterpret_cast<const uint32_t*>(lighting + 0x50)) return;
  struct Row {
    const uint8_t* l;
    unsigned lists;
    int index;  // Position in list +0x10 (0x4d8e70 applies only the first lighting +0x30).
  };
  std::vector<Row> rows;
  for (const uint32_t list : {0x10u, 0x0u}) {
    int guard = 0;
    for (const uint8_t* node = *reinterpret_cast<const uint8_t* const*>(lighting + list + 4); node && guard < 100000;
         node = *reinterpret_cast<const uint8_t* const*>(node + 4), ++guard) {
      const uint8_t* l = *reinterpret_cast<const uint8_t* const*>(node + 0xc);
      if (!l) break;
      const float* p = reinterpret_cast<const float*>(l + 0xc);
      const float dx = p[0] - view_.pos[0], dy = p[1] - view_.pos[1], dz = p[2] - view_.pos[2];
      if (dx * dx + dy * dy + dz * dz > 1500.0f * 1500.0f) continue;
      const unsigned bit = list == 0x10u ? 1u : 2u;
      auto it = std::find_if(rows.begin(), rows.end(), [&](const Row& r) { return r.l == l; });
      Row* row;
      if (it != rows.end()) {
        it->lists |= bit;
        row = &*it;
      } else {
        rows.push_back({l, bit, -1});
        row = &rows.back();
      }
      if (bit == 1u) row->index = guard;
    }
  }
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.l < b.l; });
  std::string s;
  char buf[256];
  for (const Row& r : rows) {
    const uint8_t* l = r.l;
    const float* p = reinterpret_cast<const float*>(l + 0xc);
    snprintf(buf, sizeof buf, "\n  light %p list%u #%d flags %08x rgb %u %u %u pos %.0f %.0f %.0f wrap %.2f range %.0f", l,
             r.lists, r.index, *reinterpret_cast<const uint32_t*>(l), l[8], l[9], l[10], p[0], p[1], p[2],
             *reinterpret_cast<const float*>(l + 0x24), *reinterpret_cast<const float*>(l + 0x28));
    s += buf;
  }
  static std::string last;
  if (s == last) return;
  last = s;
  U9R_LOG("lights near camera (%.0f %.0f %.0f): %d%s", view_.pos[0], view_.pos[1], view_.pos[2], int(rows.size()),
          s.c_str());
}

void Renderer::lights_upload() {
  LightConstants lc;
  std::memcpy(&lc, light_cb_, sizeof(lc));
  D3D11_MAPPED_SUBRESOURCE m;
  if (cb_lights_ && SUCCEEDED(ctx_->Map(cb_lights_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
    std::memcpy(m.pData, &lc, sizeof(lc));
    ctx_->Unmap(cb_lights_.Get(), 0);
  }
}

// Translucent world draws without depth write (flush_verts): drawn again into fx_mask_ with their
// visible coverage (alpha for blends, brightness for additive ones), kept as the maximum per pixel.
void Renderer::fx_mask_draw(UINT count, UINT first) {
  ID3D11PixelShader* ps = msaa_ > 1 ? ps_fx_mask_ms_.Get() : ps_fx_mask_.Get();
  if (!fx_mask_.rtv || !ps || !cb_sky_id_ || !blend_max_ || !depth_srv_) return;
  const uint32_t src = snap_.blend & 0xff, dst = (snap_.blend >> 8) & 0xff;
  const float mode = dst == GR_BLEND_ONE ? (src == GR_BLEND_SRC_ALPHA ? 2.0f : 1.0f) : 0.0f;
  const float v[4] = {0.0f, mode, 0.0f, 0.0f};
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(ctx_->Map(cb_sky_id_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
  std::memcpy(m.pData, v, sizeof(v));
  ctx_->Unmap(cb_sky_id_.Get(), 0);
  if (!fx_mask_drawn_) {
    const float zero[4] = {};
    ctx_->ClearRenderTargetView(fx_mask_.rtv.Get(), zero);
    fx_mask_drawn_ = true;
  }
  D3D11_VIEWPORT vp{taa_jit_[0], taa_jit_[1], float(rt_w_), float(rt_h_), 0, 1};  // Same jitter as the scene.
  ctx_->RSSetViewports(1, &vp);
  ctx_->OMSetRenderTargets(1, fx_mask_.rtv.GetAddressOf(), nullptr);
  ctx_->OMSetBlendState(blend_max_.Get(), nullptr, 0xffffffff);
  ctx_->OMSetDepthStencilState(no_depth_.Get(), 0);
  ctx_->PSSetShader(ps, nullptr, 0);
  ctx_->PSSetConstantBuffers(7, 1, cb_sky_id_.GetAddressOf());
  ctx_->PSSetShaderResources(13, 1, depth_srv_.GetAddressOf());
  ctx_->Draw(count, first);
  ID3D11ShaderResourceView* none = nullptr;
  ctx_->PSSetShaderResources(13, 1, &none);
  bound_target_ = 0;
  bound_ps_ = nullptr;
  om_valid_ = false;
}

// A translucent draw without depth write after the deferred water (flush_verts) is split at the water
// surface: the part behind it stays in the scene, the part in front goes to over_col_, premultiplied,
// which ps_post_fog lays over the shaded and reflecting water. Blended into the scene in front of the
// water, the composite took it for the bed under the water and absorbed it: the start-area waterfall
// seen from behind ended where the pool began (frame dump 2026-12-05: fall batches water=0, drawn after
// the gpu water, traced pixel holds the fall in the scene, the screenshot shows only the water).
bool Renderer::over_water_draw(UINT count, UINT first, ID3D11BlendState* blend, ID3D11DepthStencilState* depth) {
  ID3D11PixelShader* ps = msaa_ > 1 ? ps_over_ms_.Get() : ps_over_.Get();
  if (!over_rtv_ || !ps || !cb_sky_id_ || !water_depth_srv_ || !config().voodoo_depth || ip_replaying_ || probe_running_)
    return false;
  const uint32_t dst = (snap_.blend >> 8) & 0xff;
  // The layer's alpha is the coverage of what lies behind: alpha blends cover it, additive ones do not.
  uint32_t a_blend;
  if (dst == GR_BLEND_ONE_MINUS_SRC_ALPHA) a_blend = (GR_BLEND_ONE << 16) | (GR_BLEND_ONE_MINUS_SRC_ALPHA << 24);
  else if (dst == GR_BLEND_ONE) a_blend = (GR_BLEND_ZERO << 16) | (GR_BLEND_ONE << 24);
  else return false;
  if (!over_drawn_) {
    const float zero[4] = {};
    ctx_->ClearRenderTargetView(over_rtv_.Get(), zero);
    over_drawn_ = true;
  }
  ++over_batches_;
  auto pass = [&](float mode) {
    const float v[4] = {0.0f, 0.0f, mode, scene_clear_depth_};
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx_->Map(cb_sky_id_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    std::memcpy(m.pData, v, sizeof(v));
    ctx_->Unmap(cb_sky_id_.Get(), 0);
    ctx_->Draw(count, first);
  };
  bind_target(1);
  set_om(blend, depth);
  ctx_->PSSetShader(ps, nullptr, 0);
  ctx_->PSSetConstantBuffers(7, 1, cb_sky_id_.GetAddressOf());
  ctx_->PSSetShaderResources(13, 1, water_depth_srv_.GetAddressOf());
  pass(0.0f);  // Behind the water surface: into the scene.
  ctx_->OMSetRenderTargets(1, over_rtv_.GetAddressOf(), dsv_.Get());
  ctx_->OMSetBlendState(blend_state((snap_.blend & 0xffff) | a_blend), nullptr, 0xffffffff);
  pass(1.0f);  // In front of it: into the layer, depth-tested against the scene.
  ID3D11ShaderResourceView* none = nullptr;
  ctx_->PSSetShaderResources(13, 1, &none);
  bound_target_ = 0;
  bound_ps_ = nullptr;
  om_valid_ = false;
  return true;
}

void Renderer::post_targets() {
  const Config& cfg = config();
  if (!cfg.post_fog && !cfg.ssao) return;
  D3D11_TEXTURE2D_DESC td{};
  td.Width = rt_w_;
  td.Height = rt_h_;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(device_->CreateTexture2D(&td, nullptr, &post_))) return;
  device_->CreateRenderTargetView(post_.Get(), nullptr, &post_rtv_);
  device_->CreateShaderResourceView(post_.Get(), nullptr, &post_srv_);
  {  // All targets, whatever the current values: a post reload can switch effects on in game.
    for (int i = 0; i < 2; ++i) {
      AoTargets& t = ao_[i];
      t = AoTargets{};
      td.Width = std::max<UINT>(rt_w_ >> i, 1);
      td.Height = std::max<UINT>(rt_h_ >> i, 1);
      td.Format = DXGI_FORMAT_R32_FLOAT;
      Com<ID3D11Texture2D> lin, raw, ao, contact;
      if (FAILED(device_->CreateTexture2D(&td, nullptr, &lin))) continue;
      td.Format = DXGI_FORMAT_R8_UNORM;
      if (FAILED(device_->CreateTexture2D(&td, nullptr, &raw)) || FAILED(device_->CreateTexture2D(&td, nullptr, &ao)) ||
          FAILED(device_->CreateTexture2D(&td, nullptr, &contact)))
        continue;
      t.lin = lin, t.raw = raw, t.ao = ao, t.contact = contact;
      device_->CreateRenderTargetView(contact.Get(), nullptr, &t.contact_rtv);
      device_->CreateShaderResourceView(contact.Get(), nullptr, &t.contact_srv);
      t.w = td.Width, t.h = td.Height;
      device_->CreateRenderTargetView(lin.Get(), nullptr, &t.lin_rtv);
      device_->CreateShaderResourceView(lin.Get(), nullptr, &t.lin_srv);
      device_->CreateRenderTargetView(raw.Get(), nullptr, &t.raw_rtv);
      device_->CreateShaderResourceView(raw.Get(), nullptr, &t.raw_srv);
      device_->CreateRenderTargetView(ao.Get(), nullptr, &t.ao_rtv);
      device_->CreateShaderResourceView(ao.Get(), nullptr, &t.ao_srv);
    }
  }
  fx_w_ = std::max<UINT>(rt_w_ / kFxScale, 1), fx_h_ = std::max<UINT>(rt_h_ / kFxScale, 1);
  fx2_w_ = std::max<UINT>(fx_w_ / 2, 1), fx2_h_ = std::max<UINT>(fx_h_ / 2, 1);
  fx_target(fx_rays_, fx_w_, fx_h_, DXGI_FORMAT_R8_UNORM);
  fx_target(fx_rays2_, fx_w_, fx_h_, DXGI_FORMAT_R8_UNORM);
  fx_target(fx_shore_, fx_w_, fx_h_, DXGI_FORMAT_R8_UNORM);
  for (int i = 0; i < 2; ++i) {
    fx_target(fx_b1_[i], fx_w_, fx_h_, DXGI_FORMAT_R11G11B10_FLOAT);
    fx_target(fx_b2_[i], fx2_w_, fx2_h_, DXGI_FORMAT_R11G11B10_FLOAT);
    fx_target(fx_gi_[i], fx_w_, fx_h_, DXGI_FORMAT_R11G11B10_FLOAT);
  }
  fx_target(fx_gi_col_, fx_w_, fx_h_, DXGI_FORMAT_R11G11B10_FLOAT);
  for (int k = 0; k < kBloomLevels; ++k) {
    bl_w_[k] = std::max<UINT>(fx_w_ >> k, 1), bl_h_[k] = std::max<UINT>(fx_h_ >> k, 1);
    fx_target(bl_down_[k], bl_w_[k], bl_h_[k], DXGI_FORMAT_R11G11B10_FLOAT);
    if (k < kBloomLevels - 1) fx_target(bl_up_[k], bl_w_[k], bl_h_[k], DXGI_FORMAT_R11G11B10_FLOAT);
  }
  gib_w_ = std::max<UINT>(rt_w_ / 2, 1), gib_h_ = std::max<UINT>(rt_h_ / 2, 1);
  fx_target(gib_col_, gib_w_, gib_h_, DXGI_FORMAT_R11G11B10_FLOAT);
  fx_target(gib_nd_, gib_w_, gib_h_, DXGI_FORMAT_R16G16B16A16_FLOAT);
  fx_target(gib_raw_, gib_w_, gib_h_, DXGI_FORMAT_R11G11B10_FLOAT);
  for (auto& h : gib_hist_) fx_target(h, gib_w_, gib_h_, DXGI_FORMAT_R16G16B16A16_FLOAT);
  fx_target(gib_out_, gib_w_, gib_h_, DXGI_FORMAT_R11G11B10_FLOAT);
  gib_hist_valid_ = false;
  // Reflections at 1/ReflectionScale of the scene: 1/kFxScale looked blurry (user 2026-11-13), half
  // still low resolution (user 2026-11-19).
  const UINT rs = UINT(config().reflection_scale);
  ssr_w_ = std::max<UINT>(rt_w_ / rs, 1), ssr_h_ = std::max<UINT>(rt_h_ / rs, 1);
  fx_target(fx_ssr_, ssr_w_, ssr_h_, DXGI_FORMAT_R16G16B16A16_FLOAT);
  fx_target(fx_mask_, rt_w_, rt_h_, DXGI_FORMAT_R8G8B8A8_UNORM);
  if (cfg.post_fog) {
    td.Width = rt_w_;
    td.Height = rt_h_;
    td.MipLevels = 0;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &sky_tex_)))
      device_->CreateShaderResourceView(sky_tex_.Get(), nullptr, &sky_srv_);
    // Fog color from a ~24 px wide copy of the sky: only its broad tone. Above the horizon fog_tint
    // reads the sky at the fragment's own pixel, so at 160 px the clouds behind fogged buildings and
    // hills showed through them like a reflection, plainly in rain (dense near fog, dark contrasty
    // clouds; user s431/s432, 2026-11-14).
    sky_mip_fog_ = std::max(0.0f, std::log2(float(rt_w_) / 24.0f));
  }
  post_sync_fog();
}

bool Renderer::fx_target(FxTarget& t, UINT w, UINT h, DXGI_FORMAT f) {
  t = FxTarget{};
  D3D11_TEXTURE2D_DESC td{};
  td.Width = w;
  td.Height = h;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = f;
  td.SampleDesc.Count = 1;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(device_->CreateTexture2D(&td, nullptr, &t.tex))) return false;
  device_->CreateRenderTargetView(t.tex.Get(), nullptr, &t.rtv);
  device_->CreateShaderResourceView(t.tex.Get(), nullptr, &t.srv);
  return t.rtv && t.srv;
}

// ps_main leaves table fog to the post pass only while it runs (fog_params.y).
void Renderer::post_sync_fog() {
  uint8_t table[64];
  std::memcpy(table, fog_table_, sizeof(table));
  fog_set_ = false;
  fog_table(table);
}

bool Renderer::post_active() const {
  return post_on_ && post_rtv_ && depth_srv_ && cb_post_ &&
         (msaa_ > 1 ? ps_post_fog_ms_ && scene_ms_srv_ : ps_post_fog_ && scene_srv_);
}

bool Renderer::post_fog_active() const { return config().post_fog && post_active(); }

void Renderer::note_view(const View& v, bool matrix) {
  if (!proj_valid_) {
    std::memcpy(view_.proj, v.proj, sizeof(view_.proj));
    view_.far_d = v.far_d;
    view_.oow_scale = v.oow_scale;
    proj_valid_ = v.oow_scale > 0.0f && v.proj[0] != 0.0f && v.proj[1] != 0.0f;
    dirty_ = true;  // The water mark depends on proj_valid_ (snapshot()).
  }
  if (matrix && !view_valid_) {
    std::memcpy(view_.m, v.m, sizeof(view_.m));
    std::memcpy(view_.pos, v.pos, sizeof(view_.pos));
    view_valid_ = true;
  }
}

double Renderer::effects_clock() {
  static int64_t last = 0;
  static double acc = 0.0, inv_freq = 0.0;
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  if (inv_freq == 0.0) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    inv_freq = 1.0 / double(f.QuadPart);
  }
  const bool paused = *reinterpret_cast<void* const*>(0x1325a58) != nullptr || quest_log::paused();
  if (last && !paused) acc += double(now.QuadPart - last) * inv_freq;
  last = now.QuadPart;
  return acc;
}

float Renderer::water_clock() { return float(std::fmod(effects_clock(), 3600.0)); }

void Renderer::post_pass(ID3D11RenderTargetView* rtv, ID3D11PixelShader* ps, ID3D11ShaderResourceView* ao) {
  ctx_->OMSetRenderTargets(1, &rtv, nullptr);
  ctx_->PSSetShader(ps, nullptr, 0);
  ctx_->PSSetShaderResources(7, 1, &ao);
  ctx_->Draw(3, 0);
  ID3D11ShaderResourceView* none = nullptr;
  ctx_->PSSetShaderResources(7, 1, &none);
}

// GPU timestamps per frame stage ([Debug] TracePost), read back a few frames later. Marks a frame
// skips (stage not running) are ended together with the next one, so they measure 0.
void Renderer::post_time(int mark) {
  if (!config().trace_post || !device_) return;
  PostTimer& t = post_timers_[post_timer_next_ % std::size(post_timers_)];
  if (mark == kPmFrame) {
    if (post_timer_open_ || t.pending) return;
    if (!t.disjoint) {
      D3D11_QUERY_DESC d{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
      device_->CreateQuery(&d, &t.disjoint);
      d.Query = D3D11_QUERY_TIMESTAMP;
      for (auto& q : t.ts) device_->CreateQuery(&d, &q);
    }
    ctx_->Begin(t.disjoint.Get());
    post_timer_open_ = true;
    t.last = -1;
  }
  if (!post_timer_open_) return;
  for (int m = t.last + 1; m <= mark; ++m) ctx_->End(t.ts[m].Get());
  t.last = std::max(t.last, mark);
  if (mark == kPmComposite) {
    ctx_->End(t.disjoint.Get());
    t.cpu_ms = cpu_ms_, t.interval_ms = interval_ms_;
    t.pending = true;
    post_timer_open_ = false;
    ++post_timer_next_;
  }
}

void Renderer::post_time_collect() {
  if (!config().trace_post) return;
  for (PostTimer& t : post_timers_) {
    if (!t.pending) continue;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
    uint64_t v[kPostMarks];
    if (ctx_->GetData(t.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
    bool ok = true;
    for (int i = 0; i < kPostMarks; ++i)
      ok = ok && ctx_->GetData(t.ts[i].Get(), &v[i], sizeof(v[i]), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
    if (!ok) continue;
    t.pending = false;
    if (dj.Disjoint) continue;
    auto ms = [&](int a, int b) { return float(1000.0 * double(int64_t(v[b] - v[a])) / double(dj.Frequency)); };
    for (int i = 0; i + 1 < kPostMarks; ++i) post_samples_[i].push_back(ms(i, i + 1));
    post_samples_[kPostMarks - 1].push_back(ms(kPmFrame, kPmComposite));
    post_samples_[kPostMarks].push_back(t.cpu_ms);
    post_samples_[kPostMarks + 1].push_back(t.interval_ms);
    if (post_samples_[0].size() == 300) {
      const Config& cfg = config();
      static const char* const kNames[] = {"scene", "shadow", "planar", "ao", "rays", "ssr", "gi", "bloom", "composite",
                                           "gpu total", "cpu u9", "interval"};
      std::string line;
      for (int i = 0; i < kPostMarks + 2; ++i) {
        std::vector<float>& s = post_samples_[i];
        std::sort(s.begin(), s.end());
        char b[64];
        std::snprintf(b, sizeof(b), "%s%s %.2f/%.2f", i ? ", " : "", kNames[i], s[s.size() / 2], s[s.size() * 95 / 100]);
        line += b;
        s.clear();
      }
      U9R_LOG("post: ms p50/p95 over 300 frames: %s (%ux%u MSAA %d, AO %s half %d, GI %.1f, SSR %.1f, shadows %.2f)",
              line.c_str(), rt_w_, rt_h_, msaa_, cfg.ssao ? (cfg.ssao_mode ? "gtao" : "classic") : "off",
              cfg.ssao_half_res || scale_ >= 2 ? 1 : 0, cfg.gi, cfg.reflections, cfg.actor_shadows);
      float sc[3]{};
      const bool sv = sun_view(sc);
      U9R_LOG("post: sun %d world (%.3f %.3f %.3f) color (%.2f %.2f %.2f) time %d s, camera (%.3f %.3f %.3f) %s, sky "
              "captured %d",
              sun_valid_ ? 1 : 0, sun_world_[0], sun_world_[1], sun_world_[2], sun_color_[0], sun_color_[1],
              sun_color_[2], *reinterpret_cast<const int32_t*>(kSkyObject), sc[0], sc[1], sc[2],
              sv ? "view" : "no view", sky_captured_ ? 1 : 0);
      U9R_LOG("post: water batches given depth write: %llu", static_cast<unsigned long long>(water_forced_));
      water_forced_ = 0;
      for (const auto& [k, n] : water_states_)
        U9R_LOG("post: water state x%llu: depth mode %u func %u mask %u ui %u pass %u blend %u/%u alpha test %u",
                static_cast<unsigned long long>(n), unsigned(k & 15), unsigned((k >> 4) & 15), unsigned((k >> 8) & 1),
                unsigned((k >> 9) & 1), unsigned((k >> 10) & 1), unsigned((k >> 16) & 255), unsigned((k >> 24) & 255),
                unsigned((k >> 32) & 15));
      water_states_.clear();
    }
  }
}

void Renderer::fog_view_update() {
  const Config& cfg = config();
  read_sun();
  float e[kFogExt] = {};
  float inv[3][4];
  const bool view = proj_valid_ && view_valid_ && invert3(view_.m, inv);
  e[0] = cfg.fog_height > 0.0f ? 0.693147f / cfg.fog_height : 0.0f;
  e[1] = proj_valid_ ? view_.oow_scale : 0.0f;
  e[2] = cfg.fog_edge;
  e[3] = view ? 1.0f : 0.0f;
  if (view) {
    std::memcpy(e + 4, inv[2], sizeof(inv[2]));
    std::memcpy(e + 8, view_.proj, sizeof(view_.proj));
  }
  e[12] = float(game_w_) / float(rt_w_ ? rt_w_ : 1);
  e[13] = float(game_h_) / float(rt_h_ ? rt_h_ : 1);
  e[14] = origin_ == GR_ORIGIN_LOWER_LEFT ? float(game_h_) : 0.0f;
  float sun_cam[3];
  if (view && sun_view(sun_cam)) {
    std::memcpy(e + 16, sun_cam, sizeof(sun_cam));
    // No sun scattering in the fog indoors; this strength also drives the sun's glint on the water.
    e[19] = interior() ? 0.0f : sun_strength() * sun_direct();
    for (int i = 0; i < 3; ++i) e[20 + i] = sun_color_[i] * cfg.scattering;
  }
  e[23] = sky_mip_fog_;
  // e[24] (sky valid) stays 0 until sky_capture runs in the next frame.
  e[25] = cfg.sky_fog;
  e[26] = 1.0f / float(rt_w_ ? rt_w_ : 1);
  e[27] = 1.0f / float(rt_h_ ? rt_h_ : 1);
  sky_done_ = sky_captured_ = false;
  sky_batches_ = 0;
  if (std::memcmp(e, fog_ext_, sizeof(e)) == 0) return;
  std::memcpy(fog_ext_, e, sizeof(e));
  post_sync_fog();
}

// The sun light of the sky object (RE_NOTES "Sun and sky"): position 1e8 x direction, color bytes.
void Renderer::read_sun() {
  sun_valid_ = false;
  __try {
    const uint8_t* light = *reinterpret_cast<uint8_t* const*>(uintptr_t(kSkyObject + 0x14));
    if (!light) return;
    const float* p = reinterpret_cast<const float*>(light + 0xc);
    const double len = std::sqrt(double(p[0]) * p[0] + double(p[1]) * p[1] + double(p[2]) * p[2]);
    if (!(len > 1.0)) return;
    for (int i = 0; i < 3; ++i) {
      sun_world_[i] = float(p[i] / len);
      sun_color_[i] = light[8 + i] / 255.0f;
    }
    sun_valid_ = true;
    // The engine moves the sun light only when the clock (sky +0) has advanced 40 s (20 s around
    // dawn/dusk, 0x5b93b2), so shadows jumped in steps. Its direction is (cos a, 0, sin a) with
    // a = rad(t / 240 - 90) of the update time +4 (0x5b9f90); when that reproduces the light, the same
    // formula on the running clock +0 gives the continuous sun.
    const int32_t now = *reinterpret_cast<const int32_t*>(kSkyObject);
    const int32_t updated = *reinterpret_cast<const int32_t*>(kSkyObject + 4);
    auto dir_at = [](double t, double out[3]) {
      const double a = (t / 240.0 - 90.0) * 3.14159265358979 / 180.0;
      out[0] = std::cos(a), out[1] = 0.0, out[2] = std::sin(a);
    };
    double at_update[3], at_now[3];
    dir_at(updated, at_update);
    dir_at(now, at_now);
    const double match = at_update[0] * sun_world_[0] + at_update[1] * sun_world_[1] + at_update[2] * sun_world_[2];
    if (match > 0.9999) {
      for (int i = 0; i < 3; ++i) sun_world_[i] = float(at_now[i]);
      ++sun_smooth_frames_;
    } else {
      ++sun_mismatch_frames_;
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    sun_valid_ = false;
  }
}

// Sun direction in camera space (x right, y depth, z up) from this frame's view matrix.
bool Renderer::sun_view(float out[3]) const {
  if (!sun_valid_ || !view_valid_) return false;
  double v[3];
  for (int r = 0; r < 3; ++r)
    v[r] = double(view_.m[r * 4]) * sun_world_[0] + double(view_.m[r * 4 + 1]) * sun_world_[1] +
           double(view_.m[r * 4 + 2]) * sun_world_[2];
  const double len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
  if (!(len > 1e-9)) return false;
  for (int i = 0; i < 3; ++i) out[i] = float(v[i] / len);
  return true;
}

// Camera inside an interior space: the portal spaces object (0xad1340) keeps the camera's space at
// +0x10020, -1 outdoors (TraceLighting walk 2026-11-15: -1 outside, 125 / 132 in the church rooms).
// Camera in an interior space, held for 90 frames after it leaves all of them: inside the Avatar's house
// the camera crosses a gap between the map's volumes (space -1 between 222 and 212, user s625,
// 2026-11-16), which switched the lamps (night_lights) and the interior look off for that moment.
bool Renderer::interior() const {
  const auto* spaces = *reinterpret_cast<const uint8_t* const*>(uintptr_t(0xad1340));
  if (spaces && *reinterpret_cast<const int32_t*>(spaces + 0x10020) != -1) {
    interior_frame_ = frame_index_;
    interior_seen_ = true;
    return true;
  }
  return interior_seen_ && frame_index_ - interior_frame_ < 90;
}

// Fades scattering and rays out as the sun sets (sin of its elevation from -0.1 to +0.1).
// The weather object (static 0x13206d8, updated by 0x5b8ba0) keeps the storm intensity at +0x6c, 0..1 by
// the distance to the storm (state +0x44: < 0.1 clear, 0.1 overcast, 0.25 misty, 0.5 raining, 0.75
// storming). The direct sun (glints, sunlit haze, sharp shadows, caustics, shafts) fades out from
// overcast to rain.
float Renderer::storm_intensity() {
  return std::clamp(*reinterpret_cast<const float*>(0x13206d8 + 0x6c), 0.0f, 1.0f);
}

float Renderer::sun_direct() { return 1.0f - std::clamp((storm_intensity() - 0.1f) / 0.4f, 0.0f, 1.0f); }

float Renderer::sun_strength() const {
  return sun_valid_ ? std::clamp((sun_world_[2] + 0.1f) * 5.0f, 0.0f, 1.0f) : 0.0f;
}

// Sun shadow strength: 0 with the sun at the horizon, full ~6 degrees above it. Shadows used to switch
// on at sun_strength 0.5 (the horizon) with 27% darkness in one frame (effects review 2026-11-14).
float Renderer::shadow_sun() const {
  return sun_valid_ ? std::clamp(sun_world_[2] * 10.0f, 0.0f, 1.0f) : 0.0f;
}

void Renderer::sky_note(const Snapshot& s) {
  if (sky_done_ || !sky_srv_ || s.ui || s.backdrop || !post_fog_active() || ip_replaying_ || probe_running_) return;
  if (!(s.depth & 16)) {
    ++sky_batches_;
    return;
  }
  sky_done_ = true;
  if (!sky_batches_) return;
  // The batches before the first depth-writing one have been submitted: the scene holds the sky alone.
  if (msaa_ > 1) ctx_->ResolveSubresource(sky_tex_.Get(), 0, scene_.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
  else ctx_->CopySubresourceRegion(sky_tex_.Get(), 0, 0, 0, 0, scene_.Get(), 0, nullptr);
  ctx_->GenerateMips(sky_srv_.Get());
  ctx_->PSSetShaderResources(12, 1, sky_srv_.GetAddressOf());  // In case mip generation unbound it.
  sky_band_capture();
  if (!sky_probe_pending_ && GetTickCount() - sky_probe_t_ >= 2000) {
    D3D11_TEXTURE2D_DESC sd;
    sky_tex_->GetDesc(&sd);
    if (!sky_probe_) {
      D3D11_TEXTURE2D_DESC pd{};
      pd.Width = pd.Height = pd.MipLevels = pd.ArraySize = 1;
      pd.Format = sd.Format;
      pd.SampleDesc.Count = 1;
      pd.Usage = D3D11_USAGE_STAGING;
      pd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      device_->CreateTexture2D(&pd, nullptr, &sky_probe_);
    }
    if (sky_probe_) {
      ctx_->CopySubresourceRegion(sky_probe_.Get(), 0, 0, 0, 0, sky_tex_.Get(), sd.MipLevels - 1, nullptr);
      sky_probe_pending_ = true;
      sky_probe_t_ = GetTickCount();
    }
  }
  sky_captured_ = true;
  fog_ext_[kFogSkyValid] = 1.0f;
  upload_fog();
}

bool Renderer::post_run() {
  if (!post_active()) return false;
  shadow_view_fallback();
  const Config& cfg = config();
  // AO never above the output resolution: with InternalScale >= 2 half the scene is the screen size
  // itself, and full-resolution GTAO cost ~10.7 ms of a ~20 ms GPU frame (TracePost 2026-11-14).
  const bool ao_half = cfg.ssao_half_res || scale_ >= 2;
  const AoTargets& at = ao_[ao_half ? 1 : 0];
  const bool targets = at.ao_rtv && at.lin_rtv && at.raw_rtv && ps_ssao_depth_ && ps_ssao_depth_ms_;
  const bool ssao = cfg.ssao && proj_valid_ && targets && ps_ssao_ && ps_ssao_blur_;
  bool hbao = cfg.ssao_mode == 2 && !hbao_failed_ && ao_[0].ao_rtv && ps_hbao_depth_ && ps_hbao_depth_ms_;
  bool xg = cfg.ssao_mode == 3 && !xg_failed_ && ao_[0].ao_rtv && ps_xg_depth_ && ps_xg_depth_ms_ && ps_xg_resolve_;
  // God rays: the sun in front of the camera and above the horizon, and the sky captured this frame
  // (the ray mask is the sky's brightness where the final depth is still sky).
  float sun_cam[3]{}, sun_px[2]{};
  // No sun shafts indoors: the sky seen through the church windows made the sun's rays show inside
  // (user 2026-11-15).
  const bool indoor = interior();
  bool rays = cfg.god_rays > 0.0f && cfg.post_fog && targets && ps_godrays_ && fx_rays_.rtv && sky_captured_ && !indoor &&
              proj_valid_ && sun_view(sun_cam) && sun_cam[1] > 0.05f && sun_strength() > 0.0f;
  if (rays) {
    const float gx = view_.proj[0] * sun_cam[0] / sun_cam[1] + view_.proj[2];
    float gy = view_.proj[3] - view_.proj[1] * sun_cam[2] / sun_cam[1];
    if (origin_ == GR_ORIGIN_LOWER_LEFT) gy = float(game_h_) - gy;
    sun_px[0] = gx * float(rt_w_) / float(game_w_);
    sun_px[1] = gy * float(rt_h_) / float(game_h_);
    // Shafts only while the sun is on screen or just off it.
    const float mx = 0.5f * float(rt_w_), my = 0.5f * float(rt_h_);
    rays = std::fabs(sun_px[0] - mx) < 2.0f * mx && std::fabs(sun_px[1] - my) < 2.0f * my;
  }
  // Bloom only over a frame with world geometry (not menus, movies or the journal capture). Not under
  // water: its bright pass reads the scene before the medium, where the shore and sky above the
  // surface are still bright (they become the dark surface seen from below), so it glowed around
  // things no longer on screen; the water's own scattering takes that role.
  const bool bloom = cfg.bloom > 0.0f && !underwater_ && proj_valid_ && fx_b1_[0].rtv && fx_b1_[1].rtv && fx_b2_[0].rtv &&
                     fx_b2_[1].rtv && ps_bloom_bright_ && ps_bloom_bright_ms_ && ps_bloom_down_ && ps_bloom_h_ &&
                     ps_bloom_v_;
  // Off under water: per-face normals of the big terrain triangles showed as facets there.
  const bool gi = cfg.gi > 0.0f && !underwater_ && proj_valid_ && targets && fx_gi_col_.rtv && fx_gi_[0].rtv && fx_gi_[1].rtv &&
                  ps_gi_color_ && ps_gi_color_ms_ && ps_gi_ && ps_gi_blur_;
  const bool gib = gi && cfg.gi_mode == 1 && gib_col_.rtv && gib_nd_.rtv && gib_raw_.rtv && gib_hist_[0].rtv &&
                   gib_hist_[1].rtv && gib_out_.rtv && ps_gib_prep_ && ps_gib_prep_ms_ && ps_gib_ && ps_gib_blur_ &&
                   ps_gib_accum_;
  const bool tone = cfg.tonemap && proj_valid_;
  // Under water (camera below the water height, gpu_water): absorption, caustics and light shafts in
  // place of the sky-based god rays, which need the sun on screen.
  const bool uw = underwater_ && proj_valid_ && view_valid_ && cfg.underwater_look;
  if (uw) rays = false;  // Sky god rays need the open sky.
  // Reflections need the water mark (VoodooDepth) and the camera's world up (view matrix).
  const bool ssr = cfg.reflections > 0.0f && cfg.voodoo_depth && proj_valid_ && view_valid_ && targets &&
                   fx_ssr_.rtv && ps_ssr_ && ps_ssr_ms_;
  water_sim_run();
  if (sky_probe_pending_) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx_->Map(sky_probe_.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
      std::memcpy(sky_mean_, m.pData, 4);
      ctx_->Unmap(sky_probe_.Get(), 0);
      sky_probe_pending_ = false;
    }
  }
  sky_band_read();
  sky_sweep_frame();
  // Weather reference for matching the water to the world outside (user 2026-11-29: under water stayed
  // light blue in rain): the storm, the engine's fog color and ambient and the sky it drew this frame.
  if (GetTickCount() - weather_log_t_ >= 10000) {
    weather_log_t_ = GetTickCount();
    const uint8_t* lighting = reinterpret_cast<const uint8_t*>(0x8515f0);
    float amb[3];
    std::memcpy(amb, lighting + 0x6c, sizeof(amb));
    float fog[4];
    unpack_color(st_.fog_color, fog);
    const int* w = reinterpret_cast<const int*>(0x13206d8);
    const int* sun_rgb = reinterpret_cast<const int*>(0x7a12d8);
    const int* amb_base = reinterpret_cast<const int*>(0x851610);
    U9R_LOG("weather: time %02d:%02d (light update %02d:%02d), sun color %d %d %d, ambient %d %d %d, sky brightness %.2f",
            w[0] / 3600, w[0] % 3600 / 60, w[1] / 3600, w[1] % 3600 / 60, sun_rgb[0], sun_rgb[1], sun_rgb[2], amb_base[0],
            amb_base[1], amb_base[2], *reinterpret_cast<const float*>(0x13206d8 + 0x78));
    U9R_LOG("weather: storm %.2f (state %d), sky mean %d %d %d (captured %d), fog color %.0f %.0f %.0f (mode %d), "
            "engine ambient %.0f %.0f %.0f, sun strength %.2f height %.2f, under water %d",
            storm_intensity(), *reinterpret_cast<const int*>(0x13206d8 + 0x44), sky_mean_[0], sky_mean_[1],
            sky_mean_[2], int(sky_captured_), fog[0] * 255.0f, fog[1] * 255.0f, fog[2] * 255.0f, int(st_.fog_mode),
            amb[0], amb[1], amb[2], sun_valid_ ? sun_strength() : -1.0f, sun_valid_ ? sun_world_[2] : 0.0f,
            int(underwater_));
  }
  // Caustic light tile (phase 4): the bed caustics and the under water shafts both read it.
  const float storm = storm_intensity();
  const float direct = sun_direct();
  ID3D11ShaderResourceView* caus_srv =
      uw && (cfg.underwater_caustics > 0.0f || cfg.underwater_shafts > 0.0f) && sun_valid_ && sun_strength() > 0.0f &&
              direct > 0.0f
          ? water_caustics_run()
          : nullptr;
  const bool uw_shafts = caus_srv && cfg.underwater_shafts > 0.0f && ps_uw_shafts_ && fx_rays_.rtv && fx_rays2_.rtv &&
                         ps_bloom_h_ && ps_bloom_v_;
  PostConstants c{};
  c.ao3[0] = cfg.ssao_thickness;
  c.ao3[1] = cfg.contact_shadow_length;
  post_time_collect();
  post_time(kPmScene);
  lights_update();  // Before the shadow pass: it draws cubes for the nearest lights.
  const bool shadow = !uw && shadow_render(c.sh, c.sh_casc, c.sh_dir);
  post_time(kPmShadow);
  const bool planar = ssr && !uw && planar_render(c.planar);
  post_time(kPmPlanar);
  if (!ssao && !rays && !bloom && !gi && !ssr && !uw && !shadow && !(tone && cfg.exposure != 1.0f)) return false;
  const bool view = proj_valid_ && view_valid_ && invert3(view_.m, c.inv);
  if (proj_valid_) std::memcpy(c.proj, view_.proj, sizeof(c.proj));
  else c.proj[0] = c.proj[1] = 1.0f;
  c.screen[0] = float(game_w_) / float(rt_w_);
  c.screen[1] = float(game_h_) / float(rt_h_);
  c.screen[2] = origin_ == GR_ORIGIN_LOWER_LEFT ? float(game_h_) : 0.0f;
  c.screen[3] = view ? 1.0f : 0.0f;
  c.fog[0] = cfg.fog_height > 0.0f ? 0.693147f / cfg.fog_height : 0.0f;
  c.fog[1] = proj_valid_ ? view_.oow_scale : 0.0f;
  c.fog[2] = cfg.fog_edge;
  c.info[0] = cfg.voodoo_depth ? 1 : 0;
  // Only with the camera indoors: the church's outer walls belong to its interior space as well and
  // went dark from outside when this ignored the camera (user s516, 2026-11-15).
  c.info[1] = indoor && cfg.interior_shadow ? 1 : 0;
  c.info[2] = ssao ? (hbao || xg ? 2 : 1) : 0;  // 2: HBAO+ / XeGTAO result at full resolution in ao_[0].ao.
  c.info[3] = (ssao_debug_ == 1 && ssao) || (ssao_debug_ == 2 && gi) || ssao_debug_ >= 3 ? ssao_debug_ : 0;
  c.ao[0] = cfg.ssao_radius;
  // Under water the light is diffuse and the flat sand under the game's fog showed every crease
  // between the big terrain triangles as dark polygon outlines (user 2026-11-14).
  c.ao[1] = cfg.ssao_intensity * (underwater_ ? cfg.underwater_ssao : 1.0f);
  // Objects fade out by vertex alpha before the Middle clipping distance (0x5a0a2b) but keep writing
  // depth: past it their occlusion and bounce would show as dark ghosts, so both end there.
  float effect_end = 1e30f;
  if (cfg.draw_distance > 0)
    effect_end = float(cfg.object_distance > 0 ? std::min(cfg.object_distance, cfg.draw_distance) : cfg.draw_distance);
  const float ao_end = std::min(cfg.ssao_distance, effect_end);
  c.ao[2] = ao_end * 0.5f;
  c.ao[3] = ao_end;
  c.ao2[0] = ao_half ? 2.0f : 1.0f;
  c.ao2[1] = cfg.ssao_max_screen * float(at.h);
  c.ao2[2] = float(at.w);
  c.ao2[3] = float(at.h);
  c.sun[0] = sun_px[0];
  c.sun[1] = sun_px[1];
  c.sun[2] = rays ? 1.0f : 0.0f;
  c.sun[3] = cfg.god_rays * sun_strength();
  c.sky2[2] = cfg.fx_mask && fx_mask_drawn_ && fx_mask_.srv ? 1.0f : 0.0f;
  c.sky2[3] = journal_live_ ? 2.0f : world_depth_saved_ ? 1.0f : 0.0f;
  c.sky2[0] = cfg.shadow_fade_start / (2.0f * kShadowDepthRange);
  c.sky2[1] = cfg.shadow_fade_end > cfg.shadow_fade_start ? cfg.shadow_fade_end / (2.0f * kShadowDepthRange) : 0.0f;
  c.fx3[0] = cfg.gi_emissive;
  c.fx3[1] = float(scale_);
  c.fx3[2] = water_deferred_ && cfg.voodoo_depth ? 1.0f : 0.0f;
  c.fx3[3] = cfg.water_look >= 2 ? 1.0f : 0.0f;
  c.wat[0] = cfg.water_clarity;
  c.wat[1] = 0.35f;
  c.wat[2] = 300.0f;
  c.wat[3] = 10.0f;
  c.wat2[2] = cfg.shore_soft ? 1.0f : 0.0f;
  c.wat2[0] = cfg.gi_blend_multiply ? 1.0f : 0.0f;
  for (int i = 0; i < 3; ++i) c.sun_col[i] = sun_color_[i];
  c.sun_col[3] = std::log2(float(kFxScale)) + 1.0f;  // Ray mask: one mip under the ray resolution.
  c.fx[0] = float(kFxScale);
  c.fx[1] = bloom ? cfg.bloom : 0.0f;
  c.fx[2] = cfg.bloom_threshold;
  c.fx[3] = cfg.bloom_mode != 0 && bl_up_[0].rtv && ps_bloom_down13_ && ps_bloom_up_ ? 1.0f : 0.0f;
  c.fx_size[0] = float(fx_w_), c.fx_size[1] = float(fx_h_), c.fx_size[2] = float(fx2_w_), c.fx_size[3] = float(fx2_h_);
  c.gi[0] = gi ? cfg.gi : 0.0f;
  c.gi[1] = cfg.gi_radius;
  c.gi[2] = gib ? 0.25f * float(gib_h_) : 0.25f * float(fx_h_);
  c.fx2[0] = gib ? 2.0f : 0.0f;
  c.fx2[1] = cfg.taa ? float(frame_index_ % 4096) : 0.0f;
  c.fx2[2] = cfg.gi_thickness;
  c.gi[3] = std::min(cfg.gi_distance, effect_end);
  c.gi2[0] = sky_captured_ && !interior() ? cfg.gi_sky : 0.0f;  // Sky through church windows is not sky light.
  c.gi2[1] = sky_mip_fog_;
  c.gi2[2] = cfg.gi_water ? 1.0f : 0.0f;
  c.gi2[3] = cfg.shadow_on_water ? 1.0f : 0.0f;
  c.tone[0] = tone ? 1.0f : 0.0f;
  c.tone[1] = cfg.exposure;
  c.tone[2] = cfg.tone_knee;
  c.ssr[0] = ssr ? cfg.reflections : 0.0f;
  c.ssr[1] = cfg.reflection_distance;
  c.ssr[2] = sky_captured_ ? 2.0f : -1.0f;  // Sky mip: a little soft, as rippled water would blur it.
  c.ssr[3] = cfg.sun_glint;
  c.ssr2[0] = float(rt_w_) / float(std::max<UINT>(ssr_w_, 1));
  c.ssr2[1] = float(ssr_w_), c.ssr2[2] = float(ssr_h_);
  c.ssr2[3] = water_clock();
  c.ring_info[0] = ws_valid_ ? 1.0f : 0.0f;
  c.ring_info[1] = cfg.water_ripples;
  // Weather on the water: rain amount (as the drops in water_sim.cpp) and the wind waves of storms,
  // up to +80% slope with the sky's storm weight (smoothstep(0.05, 0.33, intensity)).
  {
    const float si = storm_intensity();
    c.ring_info[2] = std::clamp((si - 0.45f) / 0.35f, 0.0f, 1.0f) * cfg.rain_ripples;
    const float x = std::clamp((si - 0.05f) / 0.28f, 0.0f, 1.0f);
    c.wat2[3] = cfg.rain_ripples > 0.0f ? 0.8f * x * x * (3.0f - 2.0f * x) : 0.0f;
  }
  c.ws[0] = float(ws_origin_[0]) * 3.0f, c.ws[1] = float(ws_origin_[1]) * 3.0f;
  c.ws[2] = 1.0f / 3.0f, c.ws[3] = 1.0f / 512.0f;
  c.bubble_info[0] = uw && cfg.underwater_bubbles > 0.0f ? float(bubble_count_) : 0.0f;
  c.bubble_info[1] = cfg.underwater_bubbles;
  std::memcpy(c.bubble, bubbles_, sizeof(c.bubble));
  for (int i = 0; i < 3; ++i) c.cam[i] = view_.pos[i];
  // The engine's flat ambient (lighting object 0x8515f0 +0x6c..0x74, 0..255; 0x4d8140): the lit
  // color is about albedo x ambient, so uw_apply relights things by the light at their depth and the
  // water seen from above swaps it for the sky's light (water_shade). Above and under water.
  const uint8_t* lighting = reinterpret_cast<const uint8_t*>(0x8515f0);
  float amb[3];
  std::memcpy(amb, lighting + 0x6c, sizeof(amb));
  const bool unlit = *reinterpret_cast<const int32_t*>(lighting + 0x58) != 0;
  for (int i = 0; i < 3; ++i) c.uw4[i] = unlit ? 1.0f : std::clamp(amb[i] / 255.0f, 0.0f, 1.0f);
  // Light in the water follows the sky's color (user 2026-11-29: 'a cor sempre acompanhar a cor do
  // céu'). Under water the engine fogs the whole dome, so the sky comes from the table measured above
  // water (sky_table.h): clear and storm curves by time of day (weather +0, seconds), blended by
  // smoothstep(0.05, 0.33, intensity). Normalized by the clear noon sky, so clear noon keeps the
  // approved light 0.95 (phase 3); dawn turns amber, dusk lilac, storms grey, night dark as the sky.
  {
    const int tod = std::clamp(*reinterpret_cast<const int*>(0x13206d8), 0, 86399);
    const float f = float(tod) / 900.0f;
    const int i0 = int(f) % 96, i1 = (i0 + 1) % 96;
    const float a = f - std::floor(f);
    float x = std::clamp((storm - 0.05f) / 0.28f, 0.0f, 1.0f);
    const float ws = x * x * (3.0f - 2.0f * x);
    for (int k = 0; k < 3; ++k) {
      const float clear = kSkyClear[i0][k] + (kSkyClear[i1][k] - kSkyClear[i0][k]) * a;
      const float st = kSkyStorm[i0][k] + (kSkyStorm[i1][k] - kSkyStorm[i0][k]) * a;
      c.uw5[k] = 0.95f * (clear + (st - clear) * ws) / kSkyClear[48][k];
    }
    c.uw5[3] = ws;
  }
  shot_light_[0] = float(*reinterpret_cast<const int*>(0x13206d8));
  shot_light_[1] = storm;
  for (int i = 0; i < 3; ++i) shot_light_[2 + i] = c.uw5[i], shot_light_[5 + i] = c.uw4[i];
  shot_water_deferred_ = water_deferred_;
  if (uw) {
    c.probe[0] = 1.0f, c.probe[1] = float(rt_w_), c.probe[2] = float(rt_h_);
    c.uw[0] = 1.0f;
    c.uw[1] = cfg.underwater_absorption;
    c.uw[2] = caus_srv ? cfg.underwater_caustics * direct : 0.0f;
    c.wat2[1] = direct;
    c.uw[3] = uw_shafts ? cfg.underwater_shafts * direct : 0.0f;
    c.uw2[0] = water_height_;
    c.uw4[3] = water_amp_;
    const float len = std::sqrt(sun_world_[0] * sun_world_[0] + sun_world_[1] * sun_world_[1] +
                                sun_world_[2] * sun_world_[2]);
    if (sun_valid_ && len > 0.0f)
      for (int i = 0; i < 3; ++i) c.uw2[1 + i] = sun_world_[i] / len;
    else
      c.uw2[3] = 1.0f;
    c.uw3[0] = sun_valid_ ? sun_strength() : 0.0f;
    // Hazed before the object fade-in, so objects appearing at the object distance stay hidden.
    c.uw3[1] = cfg.underwater_visibility;
    // Clearer near the surface (user 2026-11-29: "quanto mais raso, mais claro e transparente perto").
    c.uw3[2] = 2.0f * c.uw3[1];
    c.uw3[3] = float(cfg.underwater_surface);
    if (c.uw3[1] > 0.0f && object_fade_start_ > 0.0f) {
      c.uw3[1] = std::min(c.uw3[1], object_fade_start_ * 0.9f);
      c.uw3[2] = std::min(c.uw3[2], object_fade_start_ * 0.9f);
    }
    static DWORD uw_log = 0;
    if (GetTickCount() - uw_log >= 10000) {
      uw_log = GetTickCount();
      U9R_LOG("underwater: engine ambient %.0f %.0f %.0f (unlit %d), sun strength %.2f, water height %.0f, camera z %.0f, "
              "visibility %.0f, storm %.2f (weather state %d, direct sun %.2f)", amb[0], amb[1], amb[2], int(unlit), c.uw3[0],
              water_height_, view_.pos[2], c.uw3[1], storm, *reinterpret_cast<const int*>(0x13206d8 + 0x44), direct);
    }
  }
  if (shadow) {
    c.sh_info[0] = cfg.actor_shadows * sun_strength() * sun_direct();
    c.sh_info[1] = 1.0f / float(shadow_size_);
    c.sh_info[3] = cfg.shadow_softness;
    c.pcss[0] = std::tan(cfg.shadow_sun_angle * 0.5f * 3.14159265f / 180.0f);
    // Gaps past ShadowFadeEnd are faded out, so no wider penumbra needs to be searched for.
    c.pcss[1] = cfg.shadow_fade_end > cfg.shadow_fade_start ? cfg.shadow_fade_end : 600.0f;
    c.pcss[2] = 1.0f;
    // Fog color of the frame: the shadow darkens only the surface part of fogged pixels.
    float fog[4];
    unpack_color(st_.fog_color, fog);
    for (int i = 0; i < 3; ++i) c.color[i] = fog[i];
    c.fx2[3] = cfg.actor_self_shadow / (2.0f * kShadowDepthRange);  // Light depth spans 2 x range.
    // Objects fading out by vertex alpha still write depth: a shadow computed there darkens the fog
    // or sky showing through them and outlines the fading object (user 2026-11-14). End before it.
    const float end = object_fade_start_ > 0.0f ? object_fade_start_ : effect_end;
    c.sh_dir[3] = end;
    c.sh_info[2] = end * 0.85f;
    // Contact shadows: small-scale detail near the camera, ending well inside the shadow range.
    c.ao3[2] = cfg.contact_shadows && targets && ps_contact_ ? 1.0f : 0.0f;
    c.ao3[3] = std::min(end, 2000.0f);
  }
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(ctx_->Map(cb_post_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
  std::memcpy(m.pData, &c, sizeof(c));
  ctx_->Unmap(cb_post_.Get(), 0);

  const bool ms = msaa_ > 1;
  ctx_->IASetInputLayout(nullptr);
  ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx_->VSSetShader(vs_present_.Get(), nullptr, 0);
  ctx_->OMSetRenderTargets(0, nullptr, nullptr);  // The depth must not stay bound as DSV while read.
  ID3D11ShaderResourceView* srv[2] = {ms ? scene_ms_srv_.Get() : scene_srv_.Get(), depth_srv_.Get()};
  ID3D11ShaderResourceView* extra_depth[3] = {world_depth_saved_ ? world_depth_srv_.Get() : nullptr,
                                              water_deferred_ ? water_depth_srv_.Get() : nullptr,
                                              water_deferred_ ? water_col_srv_.Get() : nullptr};
  ctx_->PSSetShaderResources(37, 3, extra_depth);
  ID3D11ShaderResourceView* over_srv = over_drawn_ ? over_srv_.Get() : nullptr;
  ctx_->PSSetShaderResources(45, 1, &over_srv);
  ID3D11ShaderResourceView* ws_srv[2] = {ws_valid_ ? ws_slope_.srv.Get() : nullptr, ws_valid_ ? ws_aux_.srv.Get() : nullptr};
  ctx_->PSSetShaderResources(42, 2, ws_srv);
  ctx_->PSSetShaderResources(5, 2, srv);
  ctx_->PSSetShaderResources(10, 1, sky_srv_.GetAddressOf());
  ctx_->PSSetSamplers(0, 1, linear_clamp_.GetAddressOf());
  ctx_->PSSetConstantBuffers(1, 1, cb_fog_.GetAddressOf());
  ctx_->PSSetConstantBuffers(5, 1, cb_post_.GetAddressOf());
  lights_upload();
  ctx_->PSSetConstantBuffers(9, 1, cb_lights_.GetAddressOf());
  ctx_->OMSetBlendState(opaque_.Get(), nullptr, 0xffffffff);
  ctx_->OMSetDepthStencilState(no_depth_.Get(), 0);
  ctx_->RSSetState(raster_.Get());
  D3D11_VIEWPORT avp{0, 0, float(at.w), float(at.h), 0, 1};
  ctx_->RSSetViewports(1, &avp);
  if (targets) {
    post_pass(at.lin_rtv.Get(), ms ? ps_ssao_depth_ms_.Get() : ps_ssao_depth_.Get(), nullptr);
    // Still bound as the render target here: D3D11 would silently drop the SRV binding (all AO = 1).
    ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    ID3D11ShaderResourceView* lin = at.lin_srv.Get();
    ctx_->PSSetShaderResources(8, 1, &lin);
  }
  if (ssao && hbao) {
    if (!hbao_run()) hbao = false;
    ctx_->RSSetViewports(1, &avp);
    ID3D11ShaderResourceView* lin = at.lin_srv.Get();
    ctx_->PSSetShaderResources(8, 1, &lin);
  }
  if (ssao && xg) {
    if (!xegtao_run()) xg = false;
    ctx_->RSSetViewports(1, &avp);
    ID3D11ShaderResourceView* lin = at.lin_srv.Get();
    ctx_->PSSetShaderResources(8, 1, &lin);
  }
  if (ssao && !hbao && !xg) {
    post_pass(at.raw_rtv.Get(), cfg.ssao_mode == 1 && ps_gtao_ ? ps_gtao_.Get() : ps_ssao_.Get(), nullptr);
    post_pass(at.ao_rtv.Get(), ps_ssao_blur_.Get(), at.raw_srv.Get());
  }
  // Contact shadows from the linear depth (the AO targets' resolution), read by the composite.
  ID3D11ShaderResourceView* contact_srv = nullptr;
  if (shadow && c.ao3[2] != 0.0f && at.contact_rtv) {
    post_pass(at.contact_rtv.Get(), ps_contact_.Get(), nullptr);
    contact_srv = at.contact_srv.Get();
  }
  if (cfg.contact_shadows) {
    // They need the sun shadow pass, which runs only by day with actor casters in view: count why a
    // frame had none (user 2026-11-17: "contact shadows do not seem to work").
    static uint32_t ran = 0, no_shadow = 0, frames = 0;
    static DWORD last = GetTickCount();
    ++frames;
    if (shadow && c.ao3[2] != 0.0f && at.contact_rtv) ++ran;
    else if (!shadow) ++no_shadow;
    if (GetTickCount() - last >= 10000) {
      U9R_LOG("contact shadows: pass ran on %u of %u frames; no sun shadow pass on %u (sun %d, strength %.2f, "
              "underwater %d)", ran, frames, no_shadow, sun_valid_, sun_valid_ ? sun_strength() : 0.0f, underwater_);
      ran = no_shadow = frames = 0;
      last = GetTickCount();
    }
  }
  post_time(kPmAo);
  D3D11_VIEWPORT fvp{0, 0, float(fx_w_), float(fx_h_), 0, 1};
  ctx_->RSSetViewports(1, &fvp);
  ID3D11ShaderResourceView* rays_srv = nullptr;
  auto blur_from = [&](FxTarget& src, FxTarget& dst, ID3D11PixelShader* ps) {
    ctx_->OMSetRenderTargets(1, dst.rtv.GetAddressOf(), nullptr);
    ctx_->PSSetShaderResources(11, 1, src.srv.GetAddressOf());
    post_pass(dst.rtv.Get(), ps, nullptr);
    ID3D11ShaderResourceView* none = nullptr;
    ctx_->PSSetShaderResources(11, 1, &none);
  };
  if (caus_srv) {
    ctx_->PSSetShaderResources(44, 1, &caus_srv);
    ctx_->PSSetSamplers(2, 1, linear_wrap_.GetAddressOf());
  }
  if (rays || uw_shafts) {
    post_pass(fx_rays_.rtv.Get(), rays ? ps_godrays_.Get() : ps_uw_shafts_.Get(), nullptr);
    // Under water the jittered march at 1/kFxScale is noisy per pixel: one round of the bloom's 9-tap
    // Gaussian (without blur a dither grid, video 21.50; two rounds smeared the beams into blotches).
    if (uw && fx_rays2_.rtv && ps_bloom_h_ && ps_bloom_v_) {
      blur_from(fx_rays_, fx_rays2_, ps_bloom_h_.Get());
      blur_from(fx_rays2_, fx_rays_, ps_bloom_v_.Get());
    }
    rays_srv = fx_rays_.srv.Get();
  }
  post_time(kPmRays);
  ID3D11ShaderResourceView* ssr_srv = nullptr;
  if (ssr) {
    D3D11_VIEWPORT svp{0, 0, float(ssr_w_), float(ssr_h_), 0, 1};
    ctx_->RSSetViewports(1, &svp);
    if (planar) {
      ID3D11ShaderResourceView* pl[2] = {planar_col_srv_.Get(), planar_depth_srv_.Get()};
      ctx_->PSSetShaderResources(20, 2, pl);
    }
    post_pass(fx_ssr_.rtv.Get(), ms ? ps_ssr_ms_.Get() : ps_ssr_.Get(), nullptr);
    ssr_srv = fx_ssr_.srv.Get();
    ctx_->RSSetViewports(1, &fvp);
  }
  post_time(kPmSsr);
  ID3D11ShaderResourceView* gi_srv[2] = {};
  ID3D11ShaderResourceView* gib_nd_srv = nullptr;
  if (gib) {
    if (c.sky2[2] != 0.0f) ctx_->PSSetShaderResources(25, 1, fx_mask_.srv.GetAddressOf());
    gib_nd_srv = gib_frame(ms);
    gi_srv[1] = gib_out_.srv.Get();
    ctx_->RSSetViewports(1, &fvp);
  } else if (gi) {
    if (c.sky2[2] != 0.0f) ctx_->PSSetShaderResources(25, 1, fx_mask_.srv.GetAddressOf());
    post_pass(fx_gi_col_.rtv.Get(), ms ? ps_gi_color_ms_.Get() : ps_gi_color_.Get(), nullptr);
    ctx_->OMSetRenderTargets(1, fx_gi_[0].rtv.GetAddressOf(), nullptr);
    ctx_->PSSetShaderResources(15, 1, fx_gi_col_.srv.GetAddressOf());
    post_pass(fx_gi_[0].rtv.Get(), ps_gi_.Get(), nullptr);
    blur_from(fx_gi_[0], fx_gi_[1], ps_gi_blur_.Get());
    gi_srv[0] = fx_gi_col_.srv.Get();
    gi_srv[1] = fx_gi_[1].srv.Get();
  }
  post_time(kPmGi);
  // Shadow inputs before the bloom too: its bright pass measures the shaded image (ps_bloom_bright).
  if (c.sky2[2] != 0.0f) ctx_->PSSetShaderResources(25, 1, fx_mask_.srv.GetAddressOf());
  if (shadow) {
    ctx_->PSSetShaderResources(19, 1, &contact_srv);
    ctx_->PSSetShaderResources(18, 1, shadow_srv_.GetAddressOf());
    ctx_->PSSetSamplers(1, 1, shadow_cmp_.GetAddressOf());
  }
  ID3D11ShaderResourceView* bloom_srv[2] = {};
  if (bloom && c.fx[3] != 0.0f) {
    // Mode 1: bright pass -> down[0]; 13-tap downsamples down[1..5]; tent upsamples up[4..0].
    post_pass(bl_down_[0].rtv.Get(), ms ? ps_bloom_bright_ms_.Get() : ps_bloom_bright_.Get(), nullptr);
    auto level = [&](FxTarget& dst, int k, ID3D11PixelShader* ps, ID3D11ShaderResourceView* src,
                     ID3D11ShaderResourceView* same) {
      D3D11_VIEWPORT lv{0, 0, float(bl_w_[k]), float(bl_h_[k]), 0, 1};
      ctx_->RSSetViewports(1, &lv);
      ctx_->OMSetRenderTargets(1, dst.rtv.GetAddressOf(), nullptr);
      ctx_->PSSetShaderResources(11, 1, &src);
      ctx_->PSSetShaderResources(13, 1, &same);
      post_pass(dst.rtv.Get(), ps, nullptr);
      ID3D11ShaderResourceView* none[3] = {};
      ctx_->PSSetShaderResources(11, 3, none);
    };
    for (int k = 1; k < kBloomLevels; ++k)
      level(bl_down_[k], k, ps_bloom_down13_.Get(), bl_down_[k - 1].srv.Get(), nullptr);
    for (int k = kBloomLevels - 2; k >= 0; --k) {
      ID3D11ShaderResourceView* below = k == kBloomLevels - 2 ? bl_down_[k + 1].srv.Get() : bl_up_[k + 1].srv.Get();
      level(bl_up_[k], k, ps_bloom_up_.Get(), below, bl_down_[k].srv.Get());
    }
    ctx_->RSSetViewports(1, &fvp);
    bloom_srv[0] = bl_up_[0].srv.Get();
  } else if (bloom) {
    // bright -> b1[0], blur h -> b1[1], v -> b1[0]; down -> b2[0], blur h -> b2[1], v -> b2[0].
    post_pass(fx_b1_[0].rtv.Get(), ms ? ps_bloom_bright_ms_.Get() : ps_bloom_bright_.Get(), nullptr);
    blur_from(fx_b1_[0], fx_b1_[1], ps_bloom_h_.Get());
    blur_from(fx_b1_[1], fx_b1_[0], ps_bloom_v_.Get());
    D3D11_VIEWPORT v2{0, 0, float(fx2_w_), float(fx2_h_), 0, 1};
    ctx_->RSSetViewports(1, &v2);
    blur_from(fx_b1_[0], fx_b2_[0], ps_bloom_down_.Get());
    blur_from(fx_b2_[0], fx_b2_[1], ps_bloom_h_.Get());
    blur_from(fx_b2_[1], fx_b2_[0], ps_bloom_v_.Get());
    bloom_srv[0] = fx_b1_[0].srv.Get();
    bloom_srv[1] = fx_b2_[0].srv.Get();
  }
  post_time(kPmBloom);
  ID3D11ShaderResourceView* shore_srv = nullptr;
  if (c.fx3[3] != 0.0f && c.fx3[2] != 0.0f && cfg.shore_soft && fx_shore_.rtv && ps_shore_ && ps_shore_ms_) {
    ctx_->RSSetViewports(1, &fvp);
    post_pass(fx_shore_.rtv.Get(), ms ? ps_shore_ms_.Get() : ps_shore_.Get(), nullptr);
    shore_srv = fx_shore_.srv.Get();
  }
  D3D11_VIEWPORT vp{0, 0, float(rt_w_), float(rt_h_), 0, 1};
  ctx_->RSSetViewports(1, &vp);
  ctx_->OMSetRenderTargets(1, post_rtv_.GetAddressOf(), nullptr);
  ctx_->PSSetShaderResources(9, 1, &rays_srv);
  ctx_->PSSetShaderResources(13, 2, bloom_srv);
  ctx_->PSSetShaderResources(15, 2, gi_srv);
  ctx_->PSSetShaderResources(35, 1, &gib_nd_srv);
  ctx_->PSSetShaderResources(40, 1, &shore_srv);
  ctx_->PSSetShaderResources(17, 1, &ssr_srv);
  if (uw && !uwp_buf_) {
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(uw_probe_);
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 16;
    if (SUCCEEDED(device_->CreateBuffer(&bd, nullptr, &uwp_buf_))) {
      device_->CreateUnorderedAccessView(uwp_buf_.Get(), nullptr, &uwp_uav_);
      bd.BindFlags = 0;
      bd.MiscFlags = 0;
      bd.StructureByteStride = 0;
      bd.Usage = D3D11_USAGE_STAGING;
      bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      for (auto& st : uwp_staging_) device_->CreateBuffer(&bd, nullptr, &st.buf);
    }
  }
  if (uw && uwp_uav_ && uwp_staging_[3].buf) {
    // The composite with the probe buffer bound (u1, after the one render target).
    ID3D11ShaderResourceView* ao_srv = ssao ? (hbao || xg ? ao_[0].ao_srv.Get() : at.ao_srv.Get()) : nullptr;
    ctx_->OMSetRenderTargetsAndUnorderedAccessViews(1, post_rtv_.GetAddressOf(), nullptr, 1, 1, uwp_uav_.GetAddressOf(),
                                                    nullptr);
    ctx_->PSSetShader(ms ? ps_post_fog_ms_.Get() : ps_post_fog_.Get(), nullptr, 0);
    ctx_->PSSetShaderResources(7, 1, &ao_srv);
    ctx_->Draw(3, 0);
    ID3D11ShaderResourceView* none_srv = nullptr;
    ctx_->PSSetShaderResources(7, 1, &none_srv);
    ctx_->OMSetRenderTargets(1, post_rtv_.GetAddressOf(), nullptr);
    // A ring of readbacks, so every frame is copied (one copy in flight at a time skipped every other
    // frame, which would hide a state alternating per frame).
    UwpStaging& st = uwp_staging_[uwp_next_ % 4];
    if (!st.pending) {
      ctx_->CopyResource(st.buf.Get(), uwp_buf_.Get());
      st.pending = true;
      st.frame = frame_index();
      ++uwp_next_;
    }
  } else {
    post_pass(post_rtv_.Get(), ms ? ps_post_fog_ms_.Get() : ps_post_fog_.Get(),
              ssao ? (hbao || xg ? ao_[0].ao_srv.Get() : at.ao_srv.Get()) : nullptr);
  }
  if (dump_active_) dump_pixel_from("post composite", post_.Get());
  // Read the copies in order, without stalling.
  while (uwp_read_ < uwp_next_) {
    UwpStaging& st = uwp_staging_[uwp_read_ % 4];
    D3D11_MAPPED_SUBRESOURCE m;
    if (!st.pending || FAILED(ctx_->Map(st.buf.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) break;
    std::memcpy(uw_probe_, m.pData, sizeof(uw_probe_));
    ctx_->Unmap(st.buf.Get(), 0);
    st.pending = false;
    ++uwp_read_;
    uw_probe_valid_ = true;
    if (uw_probe_seq_ > 0) {
      --uw_probe_seq_;
      const float* a = uw_probe_[16 + 15];  // mid-low: game color in
      const float* b = uw_probe_[16 + 0];   // mid-low: h in, depth
      const float* k = uw_probe_[16 + 3];   // mid-low: classes, mark
      U9R_LOG("uw probe seq frame %u: mid-low scene %.4f %.4f %.4f depth %.1f mark %.4f | center scene %.4f %.4f %.4f",
              st.frame, a[0], a[1], a[2], b[3], k[3], uw_probe_[15][0], uw_probe_[15][1], uw_probe_[15][2]);
    }
  }
  {
    ID3D11ShaderResourceView* none_point[2] = {};
    ctx_->PSSetShaderResources(28, 2, none_point);
  }
  post_time(kPmComposite);
  ID3D11ShaderResourceView* none[21] = {};
  ctx_->PSSetShaderResources(5, 21, none);
  ctx_->PSSetShaderResources(33, 13, none);  // Through t45: the caustic tile is a UAV next frame.
  pipeline_bound_ = false;
  snap_ = Snapshot{};
  dirty_ = true;
  return true;
}

// Bitmask GI passes at half the scene size (shaders.h ps_gib_*): inputs, scan, temporal history with
// TAA on (reprojected with the TAA constants), 3x3 smoothing into gib_out_. Returns the normal/depth
// input the composite's upsample reads.
ID3D11ShaderResourceView* Renderer::gib_frame(bool ms) {
  const Config& cfg = config();
  D3D11_VIEWPORT vp{0, 0, float(gib_w_), float(gib_h_), 0, 1};
  ctx_->RSSetViewports(1, &vp);
  ID3D11RenderTargetView* prep[2] = {gib_col_.rtv.Get(), gib_nd_.rtv.Get()};
  ctx_->OMSetRenderTargets(2, prep, nullptr);
  ctx_->PSSetShader(ms ? ps_gib_prep_ms_.Get() : ps_gib_prep_.Get(), nullptr, 0);
  ctx_->Draw(3, 0);
  ctx_->OMSetRenderTargets(0, nullptr, nullptr);
  ID3D11ShaderResourceView* in[2] = {gib_nd_.srv.Get(), gib_col_.srv.Get()};
  ctx_->PSSetShaderResources(35, 2, in);
  post_pass(gib_raw_.rtv.Get(), ps_gib_.Get(), nullptr);
  ID3D11ShaderResourceView* smooth_in = gib_raw_.srv.Get();
  bool cam = false;
  if (cfg.taa && cfg.gi_history > 0.0f && taa_jittered_ && cb_taa_ &&
      taa_upload(0.0f, 0.0f, &cam, gib_hist_valid_ ? cfg.gi_history : 0.0f)) {
    const FxTarget& out = gib_hist_[gib_cur_];
    // gib_raw_ is still the bound render target: D3D11 silently drops an SRV of it (all black).
    ctx_->OMSetRenderTargets(1, out.rtv.GetAddressOf(), nullptr);
    ID3D11ShaderResourceView* acc[2] = {gib_raw_.srv.Get(), gib_hist_[gib_cur_ ^ 1].srv.Get()};
    ctx_->PSSetShaderResources(33, 2, acc);
    ctx_->PSSetConstantBuffers(8, 1, cb_taa_.GetAddressOf());
    post_pass(out.rtv.Get(), ps_gib_accum_.Get(), nullptr);
    ID3D11ShaderResourceView* none2[2] = {};
    ctx_->PSSetShaderResources(33, 2, none2);
    smooth_in = out.srv.Get();
    gib_cur_ ^= 1;
    gib_hist_valid_ = true;
  } else {
    gib_hist_valid_ = false;
  }
  ctx_->OMSetRenderTargets(1, gib_out_.rtv.GetAddressOf(), nullptr);
  ctx_->PSSetShaderResources(11, 1, &smooth_in);
  post_pass(gib_out_.rtv.Get(), ps_gib_blur_.Get(), nullptr);
  ID3D11ShaderResourceView* none = nullptr;
  ctx_->PSSetShaderResources(11, 1, &none);
  ID3D11ShaderResourceView* none2[2] = {};
  ctx_->PSSetShaderResources(35, 2, none2);
  return gib_nd_.srv.Get();
}

void Renderer::post_frame_end() {
  night_lights::frame(interior());
  if (config().trace_lighting && frame_index_ % 60 == 0) {
    const auto* spaces = *reinterpret_cast<const uint8_t* const*>(uintptr_t(0xad1340));
    const auto* lt = *reinterpret_cast<const uint8_t* const*>(uintptr_t(0x78a978));
    const float* amb = lt ? reinterpret_cast<const float*>(lt + 0x6c) : nullptr;
    if (spaces)
      U9R_LOG("space: camera %d, point lights %d, ambient %.0f %.0f %.0f, sun strength %.2f",
              *reinterpret_cast<const int32_t*>(spaces + 0x10020), light_count_, amb ? amb[0] : -1.0f,
              amb ? amb[1] : -1.0f, amb ? amb[2] : -1.0f, sun_strength());
    // Lamp diagnosis (2026-11-16): 0x5bc6f0 sets lighting +0x90 (range scale of lights with flag 0x10:
    // house lamps, street lamps) = 1 - sky +0x9c x daylight + sky +0x6c, daylight from sky +4 (seconds:
    // 0 at night, 1 from 7:30 to 16:30, ramps between); sky +0x1c != 0 forces 1.
    const auto* sky = reinterpret_cast<const uint8_t*>(uintptr_t(0x13206d8));
    if (lt)
      U9R_LOG("light scale: lighting +90 %.3f +94 %.3f, sky time %d (%02d:%02d) +1c %d +6c %.3f +9c %.3f",
              *reinterpret_cast<const float*>(lt + 0x90), *reinterpret_cast<const float*>(lt + 0x94),
              *reinterpret_cast<const int32_t*>(sky + 4), *reinterpret_cast<const int32_t*>(sky + 4) / 3600,
              *reinterpret_cast<const int32_t*>(sky + 4) / 60 % 60, *reinterpret_cast<const int32_t*>(sky + 0x1c),
              *reinterpret_cast<const float*>(sky + 0x6c), *reinterpret_cast<const float*>(sky + 0x9c));
  }
  if (config().trace_lighting && frame_index_ % 15 == 0) {
    lights_trace();
    mesh_light_census(view_valid_ ? view_.pos : nullptr);
  }
  // The first batch of a frame reused the last snapshot of the previous one when its state matched
  // (same water texture), keeping the water mark from before proj_valid_ was reset (F10 dump 2026-11-14).
  dirty_ = true;
  planar_frame_end();
  fx_mask_drawn_ = false;
  over_drawn_ = false;
  world_drawing_ = false;
  world_depth_saved_ = false;
  if (depth_snapshot_frames_ >= 600) {
    if (depth_writes_after_ui_ && config().trace_post)
      U9R_LOG("post: %u world depth-writing batches after the UI depth snapshot in %u frames (live depth kept there)",
              depth_writes_after_ui_, depth_snapshot_frames_);
    depth_writes_after_ui_ = depth_snapshot_frames_ = 0;
  }
  if (journal_live_) {
    journal_live_ = false;
    set_no_fx(false);
  }
  water_seen_ = false;
  if (water_frames_ >= 600) {
    U9R_LOG("water order: %u frames with near translucent water; after its first batch: %u resident, %u depth-writing, "
            "%u translucent non-water batches (%u split at the water surface)",
            water_frames_, after_water_res_, after_water_depth_, after_water_blend_, over_batches_);
    water_frames_ = after_water_res_ = after_water_depth_ = after_water_blend_ = over_batches_ = 0;
  }
  view_valid_ = false;
  proj_valid_ = false;
}

void Renderer::post_poll_key() {
  if (const int dk = config().ssao_debug_key; dk && (config().ssao || config().gi > 0.0f)) {
    const bool down = key_down_in_game(dk);
    if (down && !ssao_debug_key_down_) {
      ssao_debug_ = (ssao_debug_ + 1) % 10;
      static const char* const kViews[] = {"off",         "occlusion",       "bounce light",
                                           "depth normals", "sun shadows",   "contact shadows",
                                           "point lights",  "reflections",   "water sim",
                                           "under water classes"};
      U9R_LOG("post: debug view %s (hotkey)", kViews[ssao_debug_]);
    }
    ssao_debug_key_down_ = down;
  }
  const int k = config().post_key;
  if (!k || (!config().post_fog && !config().ssao)) return;
  const bool down = key_down_in_game(k);
  if (down && !post_key_down_) {
    post_on_ = !post_on_;
    if (post_on_) reload_post_config();  // Tuning without a restart: edit the INI, press the key twice.
    post_sync_fog();
    U9R_LOG("post: %s (hotkey)", post_on_ ? "on" : "off");
  }
  post_key_down_ = down;
}

bool Renderer::journal_live_possible() const {
  const Config& cfg = config();
  return cfg.journal_live && cfg.voodoo_depth && post_active() && world_depth_srv_;
}

bool Renderer::journal_world_begin() const {
  // backdrop_valid_: the journal took its capture (read_back) and draws it every frame.
  return journal_live_possible() && backdrop_valid_;
}

// The book sits farther than the world (1/w 6.6e-5..8.1e-5, RE_NOTES "Journal/book"), so the world's
// depth would hide it: the post passes read the world from world_depth_ instead (p_sky2.w = 2) and the
// live depth only holds the book, whose NO_FX mark keeps every screen effect off it.
void Renderer::journal_world_end() {
  flush();
  ctx_->CopyResource(world_depth_.Get(), depth_.Get());
  world_depth_saved_ = true;
  ctx_->ClearDepthStencilView(dsv_.Get(), D3D11_CLEAR_DEPTH, scene_clear_depth_, 0);
  journal_live_ = true;
  set_no_fx(true);
}

ID3D11ShaderResourceView* Renderer::journal_dof(ID3D11ShaderResourceView* color) {
  const Config& cfg = config();
  if ((cfg.journal_blur <= 0.0f && cfg.journal_dim <= 0.0f) || !ps_journal_dof_ || !ps_journal_dof_ms_ || !cb_jdof_)
    return color;
  Com<ID3D11Resource> res;
  color->GetResource(&res);
  Com<ID3D11Texture2D> src;
  if (FAILED(res.As(&src))) return color;
  D3D11_TEXTURE2D_DESC sd;
  src->GetDesc(&sd);
  D3D11_TEXTURE2D_DESC cur{};
  if (jdof_tex_) jdof_tex_->GetDesc(&cur);
  if (!jdof_tex_ || cur.Width != sd.Width || cur.Height != sd.Height || cur.Format != sd.Format) {
    jdof_tex_.Reset(), jdof_rtv_.Reset(), jdof_srv_.Reset();
    D3D11_TEXTURE2D_DESC td = sd;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.SampleDesc = {1, 0};
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = td.MiscFlags = 0;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &jdof_tex_)) ||
        FAILED(device_->CreateRenderTargetView(jdof_tex_.Get(), nullptr, &jdof_rtv_)) ||
        FAILED(device_->CreateShaderResourceView(jdof_tex_.Get(), nullptr, &jdof_srv_))) {
      jdof_tex_.Reset(), jdof_rtv_.Reset(), jdof_srv_.Reset();
      return color;
    }
  }
  // jdof2: scale from the scene to the background UI layer (output size), and whether it was drawn.
  const float k[8] = {cfg.journal_blur * float(sd.Height) / 1080.0f, cfg.journal_dim, 0, 0,
                      float(scene_w_) / float(sd.Width), float(scene_h_) / float(sd.Height), ui_bg_used_ ? 1.0f : 0.0f, 0};
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(ctx_->Map(cb_jdof_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return color;
  std::memcpy(m.pData, k, sizeof(k));
  ctx_->Unmap(cb_jdof_.Get(), 0);
  D3D11_VIEWPORT vp{0, 0, float(sd.Width), float(sd.Height), 0, 1};
  ctx_->OMSetRenderTargets(1, jdof_rtv_.GetAddressOf(), nullptr);  // Also unbinds the depth for reading.
  ctx_->RSSetViewports(1, &vp);
  ctx_->IASetInputLayout(nullptr);
  ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx_->VSSetShader(vs_present_.Get(), nullptr, 0);
  ctx_->PSSetShader(msaa_ > 1 ? ps_journal_dof_ms_.Get() : ps_journal_dof_.Get(), nullptr, 0);
  ctx_->PSSetConstantBuffers(10, 1, cb_jdof_.GetAddressOf());
  ctx_->PSSetShaderResources(11, 1, &color);
  ctx_->PSSetShaderResources(6, 1, depth_srv_.GetAddressOf());
  ctx_->PSSetShaderResources(41, 1, ui_bg_srv_.GetAddressOf());
  ctx_->Draw(3, 0);
  ID3D11ShaderResourceView* none = nullptr;
  ctx_->PSSetShaderResources(11, 1, &none);
  ctx_->PSSetShaderResources(6, 1, &none);
  ctx_->PSSetShaderResources(41, 1, &none);
  pipeline_bound_ = false;
  return jdof_srv_.Get();
}

// Logs the under water probe (shaders.h PR slots) for the last read frame: per point, the game's
// color, uw_apply's class, relight and medium terms. Called with each screenshot.
void Renderer::uw_probe_log() {
  if (!underwater_ || !uw_probe_valid_) return;
  uw_probe_seq_ = 60;
  static const char* const kPoint[] = {"center", "mid-low", "right-low"};
  static const char* const kRow[] = {"h in, depth", "L0, storm w", "Pw, zo", "above, actor, object, mark",
                                     "albedo, lit_k", "relit h, light", "T, run", "in-scatter, exits",
                                     "beyond, t", "result, tw", "uw3", "uw4", "uw2", "sig, vis", "kd, zc",
                                     "scene rgb, ao"};
  for (int s = 0; s < 3; ++s)
    for (int i = 0; i < 16; ++i) {
      const float* v = uw_probe_[s * 16 + i];
      U9R_LOG("uw probe %s [%2d] %-26s %.4f %.4f %.4f %.4f", kPoint[s], i, kRow[i], v[0], v[1], v[2], v[3]);
    }
}

}  // namespace u9r::glide
