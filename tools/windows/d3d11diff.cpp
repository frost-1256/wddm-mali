// SPDX-License-Identifier: GPL-2.0
//
// d3d11diff: the same scenes drawn on the Mali and on WARP, compared pixel
// by pixel. The scenes are the operations XAML, DirectComposition and DWM
// build a desktop from.
//
//   d3d11diff.exe [filter] [-o dir] [-n iterations] [-a adapter-substring]
//                 [-b] (WARP against WARP, to check the program itself)
//
// filter: run only cases whose name contains it. -o: where a failing
// case's images go (default .\d3d11diff-out): <case>-hw.bmp, -warp.bmp and
// -diff.bmp (white where they differ). -n: run each case that many times
// on each device (resources are made and freed each time).
//
// Exit code: the number of cases that differ; 100 on a setup error.
//
#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;

static const char kHlsl[] =
    "cbuffer C : register(b0) { float4 rect; float4 uvr; float4 col; float4 misc; };\n"
    "struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; float4 c : COLOR0; };\n"
    "Texture2D t0 : register(t0);\n"
    "Texture2DArray ta : register(t1);\n"
    "Buffer<float4> tb : register(t2);\n"
    "Buffer<uint> tu : register(t3);\n"
    "SamplerState s0 : register(s0);\n"
    "V vs_quad(uint id : SV_VertexID) {\n"
    "  float2 t = float2(id & 1, id >> 1); V o;\n"
    "  o.p = float4(lerp(rect.x, rect.z, t.x), lerp(rect.y, rect.w, t.y), misc.w, 1);\n"
    "  o.uv = lerp(uvr.xy, uvr.zw, t); o.c = col; return o; }\n"
    "V vs_vb(float2 p : POSITION, float4 c : COLOR) {\n"
    "  V o; o.p = float4(p, 0, 1); o.uv = p * 0.5 + 0.5; o.c = c; return o; }\n"
    "float4 ps_tex(V i) : SV_Target { return t0.Sample(s0, i.uv); }\n"
    "float4 ps_tex_mod(V i) : SV_Target { return t0.Sample(s0, i.uv) * col; }\n"
    "float4 ps_lvl(V i) : SV_Target { return t0.SampleLevel(s0, i.uv, misc.x); }\n"
    "float4 ps_arr(V i) : SV_Target { return ta.SampleLevel(s0, float3(i.uv, misc.y), misc.x); }\n"
    "float4 ps_col(V i) : SV_Target { return col; }\n"
    "float4 ps_vcol(V i) : SV_Target { return i.c; }\n"
    "float4 ps_mask(V i) : SV_Target { return col * t0.Sample(s0, i.uv).a; }\n"
    "float4 ps_a2rgb(V i) : SV_Target { float4 t = t0.Sample(s0, i.uv); return float4(t.a, t.r, t.g, 1); }\n"
    "float4 ps_buf(V i) : SV_Target { return tb.Load(int(i.uv.x * misc.z) + int(misc.z) * int(i.uv.y * misc.z)); }\n"
    // DWM's batched vertex shaders: a per-vertex integer picks entries of a
    // 250-entry constant array (colour, then a texture transform).
    "cbuffer D0 : register(b2) { float4 xf; };\n"
    "cbuffer D1 : register(b1) { float4 pal[250]; };\n"
    "V vs_dwm(float2 p : POSITION, int2 k : KEY) {\n"
    "  V o; o.p = float4(p * xf.xz + xf.yw, 0, 1);\n"
    "  o.c = pal[k.x] * (k.y * (1.0 / 255));\n"
    "  o.uv = float2(dot(p, pal[k.x + 1].xy) + pal[k.x + 1].z, dot(p, pal[k.x + 2].xy) + pal[k.x + 2].z);\n"
    "  return o; }\n"
    "float4 ps_dwm_tex(V i) : SV_Target { return t0.Sample(s0, i.uv) * i.c.a; }\n"
    // Instanced quads: corner per vertex, rectangle and colour per instance.
    "V vs_inst(float2 c : CORNER, float4 r : RECT, float4 col : COLOR, uint id : SV_InstanceID) {\n"
    "  V o; o.p = float4(lerp(r.xy, r.zw, c), 0, 1); o.uv = float2(id / 16.0, 0); o.c = col; return o; }\n"
    // A big Buffer<uint> read at misc.x + pixel index (D2D's glyph and
    // geometry data is such a buffer, 512 KiB in LogonUI).
    "float4 ps_bigbuf(V i) : SV_Target { uint k = (uint)misc.x + (uint)i.p.x + 256u * (uint)i.p.y;\n"
    "  uint v = tu.Load(k); return float4((v & 255) / 255.0, ((v >> 8) & 255) / 255.0, ((v >> 16) & 255) / 255.0, 1); }\n";

#define W 256
#define H 256

// ---------------------------------------------------------------------------

struct Img {
    int w = 0, h = 0;
    std::vector<UINT> px; // RGBA8, R in the low byte
};

struct Result {
    std::string name;
    Img img;
    int tol;
};

struct Dev {
    const char *name;
    ComPtr<ID3D11Device> d;
    ComPtr<ID3D11DeviceContext> c;
    ComPtr<ID3D11DeviceContext1> c1;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D11VertexShader> vs_quad, vs_vb, vs_dwm, vs_inst;
    ComPtr<ID3D11InputLayout> il_vb, il_dwm, il_inst;
    bool clearview = false;
    ComPtr<ID3D11PixelShader> ps_tex, ps_tex_mod, ps_lvl, ps_arr, ps_col, ps_vcol, ps_mask, ps_a2rgb, ps_buf, ps_dwm_tex, ps_bigbuf;
    ComPtr<ID3D11SamplerState> s_point, s_linear, s_wrap, s_border, s_mip;
    ComPtr<ID3D11BlendState> b_none, b_premul, b_straight, b_add, b_mask_rgb, b_factor;
    ComPtr<ID3D11RasterizerState> rs, rs_scissor, rs_ms;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11DepthStencilState> ds_off;
};

static std::vector<Result> *g_out;
static bool g_fatal;
static bool g_clearview; // the runtime offers ClearView on both devices
static char g_err[512];

#define HR(x)                                                                   \
    do {                                                                        \
        HRESULT hr_ = (x);                                                      \
        if (FAILED(hr_)) {                                                      \
            snprintf(g_err, sizeof(g_err), "%s:%d %s = 0x%08lx", __FILE__,     \
                     __LINE__, #x, (unsigned long)hr_);                         \
            g_fatal = true;                                                     \
            return;                                                             \
        }                                                                       \
    } while (0)

static unsigned g_seed;
static unsigned rnd(void)
{
    g_seed = g_seed * 1664525u + 1013904223u;
    return g_seed >> 8;
}

static void fill_rand(std::vector<BYTE> &v, unsigned seed)
{
    g_seed = seed;
    for (auto &b : v)
        b = (BYTE)rnd();
}

static ComPtr<ID3DBlob> compile(const char *entry, const char *target)
{
    ComPtr<ID3DBlob> code, err;
    HRESULT hr = D3DCompile(kHlsl, sizeof(kHlsl) - 1, "d3d11diff", nullptr, nullptr, entry, target, 0, 0,
                            &code, &err);
    if (FAILED(hr)) {
        printf("compile %s: 0x%08lx %s\n", entry, (unsigned long)hr,
               err ? (const char *)err->GetBufferPointer() : "");
        exit(100);
    }
    return code;
}

static bool make_shaders(Dev &v);

static bool make_dev(Dev &v, bool warp, const char *match)
{
    D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0}, got;
    HRESULT hr;
    if (warp) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, fls, 2, D3D11_SDK_VERSION, &v.d, &got,
                               &v.c);
    } else {
        ComPtr<IDXGIFactory1> fac;
        ComPtr<IDXGIAdapter1> a, pick;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))))
            return false;
        wchar_t wm[128];
        MultiByteToWideChar(CP_UTF8, 0, match, -1, wm, 128);
        for (UINT i = 0; fac->EnumAdapters1(i, &a) == S_OK; i++) {
            DXGI_ADAPTER_DESC1 d;
            a->GetDesc1(&d);
            if (!pick && wcsstr(d.Description, wm))
                pick = a;
            a.Reset();
        }
        if (!pick) {
            printf("no adapter whose name contains \"%s\"\n", match);
            return false;
        }
        hr = D3D11CreateDevice(pick.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, fls, 2, D3D11_SDK_VERSION, &v.d,
                               &got, &v.c);
    }
    if (FAILED(hr)) {
        printf("D3D11CreateDevice(%s): 0x%08lx\n", v.name, (unsigned long)hr);
        return false;
    }
    v.c.As(&v.c1);
    {
        ComPtr<IDXGIDevice> dd;
        v.d.As(&dd);
        dd->GetAdapter(&v.adapter);
        DXGI_ADAPTER_DESC d;
        v.adapter->GetDesc(&d);
        printf("%s: %ls, feature level 0x%x\n", v.name, d.Description, got);
    }
    return make_shaders(v);
}

static bool make_shaders(Dev &v)
{
    auto vq = compile("vs_quad", "vs_4_0"), vb = compile("vs_vb", "vs_4_0");
    v.d->CreateVertexShader(vq->GetBufferPointer(), vq->GetBufferSize(), nullptr, &v.vs_quad);
    v.d->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &v.vs_vb);
    D3D11_INPUT_ELEMENT_DESC el[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    v.d->CreateInputLayout(el, 2, vb->GetBufferPointer(), vb->GetBufferSize(), &v.il_vb);
    auto vd = compile("vs_dwm", "vs_4_0");
    v.d->CreateVertexShader(vd->GetBufferPointer(), vd->GetBufferSize(), nullptr, &v.vs_dwm);
    D3D11_INPUT_ELEMENT_DESC eld[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"KEY", 0, DXGI_FORMAT_R16G16_SINT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    v.d->CreateInputLayout(eld, 2, vd->GetBufferPointer(), vd->GetBufferSize(), &v.il_dwm);
    auto vi = compile("vs_inst", "vs_4_0");
    v.d->CreateVertexShader(vi->GetBufferPointer(), vi->GetBufferSize(), nullptr, &v.vs_inst);
    D3D11_INPUT_ELEMENT_DESC eli[] = {
        {"CORNER", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"RECT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1},
    };
    v.d->CreateInputLayout(eli, 3, vi->GetBufferPointer(), vi->GetBufferSize(), &v.il_inst);
    {
        D3D11_FEATURE_DATA_D3D11_OPTIONS o = {};
        if (SUCCEEDED(v.d->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &o, sizeof(o))))
            v.clearview = o.ClearView != 0;
    }
    struct {
        const char *n;
        ComPtr<ID3D11PixelShader> *p;
    } pss[] = {{"ps_tex", &v.ps_tex}, {"ps_tex_mod", &v.ps_tex_mod}, {"ps_lvl", &v.ps_lvl},
               {"ps_arr", &v.ps_arr}, {"ps_col", &v.ps_col},         {"ps_vcol", &v.ps_vcol},
               {"ps_mask", &v.ps_mask}, {"ps_a2rgb", &v.ps_a2rgb},   {"ps_buf", &v.ps_buf},
               {"ps_dwm_tex", &v.ps_dwm_tex}, {"ps_bigbuf", &v.ps_bigbuf}};
    for (auto &p : pss) {
        auto b = compile(p.n, "ps_4_0");
        if (FAILED(v.d->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &*p.p))) {
            printf("CreatePixelShader %s failed on %s\n", p.n, v.name);
            return false;
        }
    }
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    v.d->CreateSamplerState(&sd, &v.s_point);
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    v.d->CreateSamplerState(&sd, &v.s_linear);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    v.d->CreateSamplerState(&sd, &v.s_mip);
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    v.d->CreateSamplerState(&sd, &v.s_wrap);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
    sd.BorderColor[0] = 1, sd.BorderColor[1] = 0.5f, sd.BorderColor[2] = 0, sd.BorderColor[3] = 1;
    v.d->CreateSamplerState(&sd, &v.s_border);

    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0].RenderTargetWriteMask = 0xf;
    v.d->CreateBlendState(&bd, &v.b_none);
    auto &r = bd.RenderTarget[0];
    r.BlendEnable = TRUE;
    r.BlendOp = r.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    r.SrcBlend = D3D11_BLEND_ONE, r.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    r.SrcBlendAlpha = D3D11_BLEND_ONE, r.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    v.d->CreateBlendState(&bd, &v.b_premul);
    r.SrcBlend = D3D11_BLEND_SRC_ALPHA, r.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    r.SrcBlendAlpha = D3D11_BLEND_ONE, r.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    v.d->CreateBlendState(&bd, &v.b_straight);
    r.SrcBlend = D3D11_BLEND_ONE, r.DestBlend = D3D11_BLEND_ONE;
    r.SrcBlendAlpha = D3D11_BLEND_ZERO, r.DestBlendAlpha = D3D11_BLEND_ONE;
    v.d->CreateBlendState(&bd, &v.b_add);
    r.SrcBlend = D3D11_BLEND_ONE, r.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    r.SrcBlendAlpha = D3D11_BLEND_ONE, r.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    r.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN |
                              D3D11_COLOR_WRITE_ENABLE_BLUE;
    v.d->CreateBlendState(&bd, &v.b_mask_rgb);
    r.RenderTargetWriteMask = 0xf;
    r.SrcBlend = D3D11_BLEND_BLEND_FACTOR, r.DestBlend = D3D11_BLEND_INV_BLEND_FACTOR;
    r.SrcBlendAlpha = D3D11_BLEND_ONE, r.DestBlendAlpha = D3D11_BLEND_ZERO;
    v.d->CreateBlendState(&bd, &v.b_factor);

    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    v.d->CreateRasterizerState(&rd, &v.rs);
    rd.ScissorEnable = TRUE;
    v.d->CreateRasterizerState(&rd, &v.rs_scissor);
    rd.ScissorEnable = FALSE;
    rd.MultisampleEnable = TRUE;
    v.d->CreateRasterizerState(&rd, &v.rs_ms);

    D3D11_BUFFER_DESC b = {};
    b.ByteWidth = 64;
    b.Usage = D3D11_USAGE_DEFAULT;
    b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    v.d->CreateBuffer(&b, nullptr, &v.cb);
    D3D11_DEPTH_STENCIL_DESC dsd = {};
    v.d->CreateDepthStencilState(&dsd, &v.ds_off);
    return true;
}

// ---------------------------------------------------------------------------
// Helpers

static ComPtr<ID3D11Texture2D> tex2d(Dev &v, int w, int h, DXGI_FORMAT f, UINT bind, D3D11_USAGE u = D3D11_USAGE_DEFAULT,
                                     UINT mips = 1, UINT arr = 1, const D3D11_SUBRESOURCE_DATA *init = nullptr,
                                     UINT misc = 0, UINT samples = 1, UINT cpu = 0)
{
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w, d.Height = h, d.MipLevels = mips, d.ArraySize = arr, d.Format = f;
    d.SampleDesc.Count = samples;
    d.Usage = u, d.BindFlags = bind, d.MiscFlags = misc, d.CPUAccessFlags = cpu;
    if (u == D3D11_USAGE_DYNAMIC)
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (u == D3D11_USAGE_STAGING)
        d.CPUAccessFlags = cpu ? cpu : D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> t;
    HRESULT hr = v.d->CreateTexture2D(&d, init, &t);
    if (FAILED(hr)) {
        snprintf(g_err, sizeof(g_err), "CreateTexture2D %dx%d fmt %d bind 0x%x usage %d mips %u arr %u misc 0x%x: 0x%08lx",
                 w, h, f, bind, u, mips, arr, misc, (unsigned long)hr);
        g_fatal = true;
    }
    return t;
}

static ComPtr<ID3D11RenderTargetView> rtv(Dev &v, ID3D11Resource *r, int mip = 0, int slice = -1,
                                          DXGI_FORMAT f = DXGI_FORMAT_UNKNOWN)
{
    ComPtr<ID3D11RenderTargetView> o;
    if (!r)
        return o;
    D3D11_RENDER_TARGET_VIEW_DESC d = {};
    d.Format = f;
    if (slice >= 0) {
        d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray.MipSlice = mip, d.Texture2DArray.FirstArraySlice = slice, d.Texture2DArray.ArraySize = 1;
    } else {
        d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipSlice = mip;
    }
    if (FAILED(v.d->CreateRenderTargetView(r, &d, &o))) {
        snprintf(g_err, sizeof(g_err), "CreateRenderTargetView mip %d", mip);
        g_fatal = true;
    }
    return o;
}

static ComPtr<ID3D11ShaderResourceView> srv(Dev &v, ID3D11Resource *r, DXGI_FORMAT f = DXGI_FORMAT_UNKNOWN)
{
    ComPtr<ID3D11ShaderResourceView> o;
    if (!r)
        return o;
    D3D11_SHADER_RESOURCE_VIEW_DESC *pd = nullptr, d = {};
    if (f != DXGI_FORMAT_UNKNOWN) {
        ComPtr<ID3D11Texture2D> t;
        r->QueryInterface(IID_PPV_ARGS(&t));
        D3D11_TEXTURE2D_DESC td;
        t->GetDesc(&td);
        d.Format = f;
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipLevels = td.MipLevels;
        pd = &d;
    }
    HRESULT hr = v.d->CreateShaderResourceView(r, pd, &o);
    if (FAILED(hr)) {
        snprintf(g_err, sizeof(g_err), "CreateShaderResourceView: 0x%08lx", (unsigned long)hr);
        g_fatal = true;
    }
    return o;
}

struct Quad {
    float x0 = 0, y0 = 0, x1 = W, y1 = H; // pixels in the target
    float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
    float col[4] = {1, 1, 1, 1};
    float lod = 0, slice = 0, n = 0, z = 0;
};

// One quad. tw/th: the size of the target, for the pixel to NDC mapping.
static void draw(Dev &v, ID3D11RenderTargetView *rt, int tw, int th, const Quad &q, ID3D11PixelShader *ps,
                 ID3D11ShaderResourceView *t = nullptr, ID3D11SamplerState *s = nullptr,
                 ID3D11BlendState *bs = nullptr, const D3D11_RECT *sc = nullptr, int slot = 0,
                 ID3D11DepthStencilView *dsv = nullptr, ID3D11DepthStencilState *dss = nullptr, UINT sref = 0,
                 const float *factor = nullptr, ID3D11RasterizerState *rs = nullptr)
{
    float cb[16] = {q.x0 / tw * 2 - 1, 1 - q.y0 / th * 2, q.x1 / tw * 2 - 1, 1 - q.y1 / th * 2,
                    q.u0, q.v0, q.u1, q.v1,
                    q.col[0], q.col[1], q.col[2], q.col[3],
                    q.lod, q.slice, q.n, q.z};
    v.c->UpdateSubresource(v.cb.Get(), 0, nullptr, cb, 0, 0);
    v.c->OMSetRenderTargets(1, &rt, dsv);
    D3D11_VIEWPORT vp = {0, 0, (float)tw, (float)th, 0, 1};
    v.c->RSSetViewports(1, &vp);
    v.c->RSSetState(rs ? rs : sc ? v.rs_scissor.Get() : v.rs.Get());
    if (sc)
        v.c->RSSetScissorRects(1, sc);
    v.c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    v.c->IASetInputLayout(nullptr);
    v.c->VSSetShader(v.vs_quad.Get(), nullptr, 0);
    v.c->VSSetConstantBuffers(0, 1, v.cb.GetAddressOf());
    v.c->PSSetShader(ps, nullptr, 0);
    v.c->PSSetConstantBuffers(0, 1, v.cb.GetAddressOf());
    ID3D11ShaderResourceView *none[4] = {};
    v.c->PSSetShaderResources(0, 4, none);
    if (t)
        v.c->PSSetShaderResources(slot, 1, &t);
    ID3D11SamplerState *ss = s ? s : v.s_point.Get();
    v.c->PSSetSamplers(0, 1, &ss);
    float one[4] = {1, 1, 1, 1};
    v.c->OMSetBlendState(bs ? bs : v.b_none.Get(), factor ? factor : one, 0xffffffff);
    v.c->OMSetDepthStencilState(dss ? dss : v.ds_off.Get(), sref);
    v.c->Draw(4, 0);
    v.c->PSSetShaderResources(0, 4, none);
    ID3D11RenderTargetView *nrt = nullptr;
    v.c->OMSetRenderTargets(1, &nrt, nullptr);
}

// Reads subresource sub of a 2D texture back. 4-byte formats come back as
// they are; 1-byte formats as (v, v, v, 255); 2-byte as (lo, hi, 0, 255);
// 8-byte (RGBA16F) through float conversion; block formats as their raw
// bytes, 4 per pixel.
static float half2f(USHORT h)
{
    unsigned s = h >> 15, e = (h >> 10) & 31, m = h & 1023;
    float f = e == 0 ? ldexpf((float)m, -24) : e == 31 ? 65504.f : ldexpf((float)(m | 1024), (int)e - 25);
    return s ? -f : f;
}

static void gpu_idle(Dev &v);
static bool g_idle_before_map;

static Img readback(Dev &v, ID3D11Texture2D *t, UINT sub = 0)
{
    Img im;
    if (!t)
        return im;
    D3D11_TEXTURE2D_DESC d;
    t->GetDesc(&d);
    UINT mip = sub % d.MipLevels;
    int w = max(1u, d.Width >> mip), h = max(1u, d.Height >> mip);
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Width = w, sd.Height = h, sd.MipLevels = 1, sd.ArraySize = 1;
    sd.Usage = D3D11_USAGE_STAGING, sd.BindFlags = 0, sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ, sd.MiscFlags = 0;
    sd.SampleDesc.Count = 1, sd.SampleDesc.Quality = 0;
    ComPtr<ID3D11Texture2D> st;
    if (FAILED(v.d->CreateTexture2D(&sd, nullptr, &st))) {
        snprintf(g_err, sizeof(g_err), "staging %dx%d fmt %d", w, h, d.Format);
        g_fatal = true;
        return im;
    }
    v.c->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, t, sub, nullptr);
    if (g_idle_before_map)
        gpu_idle(v);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(v.c->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        snprintf(g_err, sizeof(g_err), "Map READ");
        g_fatal = true;
        return im;
    }
    bool bc = d.Format >= DXGI_FORMAT_BC1_TYPELESS && d.Format <= DXGI_FORMAT_BC5_SNORM;
    if (bc) {
        int bpb = (d.Format <= DXGI_FORMAT_BC1_UNORM_SRGB || (d.Format >= DXGI_FORMAT_BC4_TYPELESS && d.Format <= DXGI_FORMAT_BC4_SNORM)) ? 8 : 16;
        int bw = (w + 3) / 4, bh = (h + 3) / 4;
        im.w = bw * bpb / 4, im.h = bh;
        im.px.resize(im.w * im.h);
        for (int y = 0; y < bh; y++)
            memcpy(&im.px[y * im.w], (BYTE *)m.pData + y * m.RowPitch, bw * bpb);
    } else {
        im.w = w, im.h = h;
        im.px.resize(w * h);
        for (int y = 0; y < h; y++) {
            BYTE *row = (BYTE *)m.pData + y * m.RowPitch;
            for (int x = 0; x < w; x++) {
                UINT p;
                switch (d.Format) {
                case DXGI_FORMAT_A8_UNORM:
                case DXGI_FORMAT_R8_UNORM:
                    p = row[x] * 0x010101u | 0xff000000u;
                    break;
                case DXGI_FORMAT_R8G8_UNORM:
                case DXGI_FORMAT_B5G6R5_UNORM:
                case DXGI_FORMAT_B5G5R5A1_UNORM:
                    p = row[2 * x] | row[2 * x + 1] << 8 | 0xff000000u;
                    break;
                case DXGI_FORMAT_R16G16B16A16_FLOAT: {
                    USHORT *hp = (USHORT *)row + 4 * x;
                    p = 0;
                    for (int c = 0; c < 4; c++) {
                        float f = half2f(hp[c]);
                        int b = (int)(f * 255.f + 0.5f);
                        b = b < 0 ? 0 : b > 255 ? 255 : b;
                        p |= (UINT)b << (8 * c);
                    }
                    break;
                }
                default:
                    p = ((UINT *)row)[x];
                }
                im.px[y * w + x] = p;
            }
        }
    }
    v.c->Unmap(st.Get(), 0);
    return im;
}

static void out(const char *name, Img im, int tol = 2)
{
    if (g_fatal)
        return;
    g_out->push_back({name, std::move(im), tol});
}

static void clear(Dev &v, ID3D11RenderTargetView *rt, float r, float g, float b, float a)
{
    float c[4] = {r, g, b, a};
    v.c->ClearRenderTargetView(rt, c);
}

// A 256x256 RGBA8 target, cleared to grey.
struct Target {
    ComPtr<ID3D11Texture2D> t;
    ComPtr<ID3D11RenderTargetView> rt;
    Target(Dev &v, DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM, int w = W, int h = H)
    {
        t = tex2d(v, w, h, f, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        if (t) {
            rt = rtv(v, t.Get());
            clear(v, rt.Get(), 0.25f, 0.25f, 0.25f, 1);
        }
    }
};

static UINT fmt_bytes(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_A8_UNORM:
    case DXGI_FORMAT_R8_UNORM:
        return 1;
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
        return 2;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return 8;
    default:
        return 4;
    }
}

static bool is_bc(DXGI_FORMAT f) { return f >= DXGI_FORMAT_BC1_TYPELESS && f <= DXGI_FORMAT_BC5_SNORM; }
static UINT bc_block(DXGI_FORMAT f) { return f <= DXGI_FORMAT_BC1_UNORM_SRGB || f == DXGI_FORMAT_BC4_UNORM ? 8 : 16; }

// Row bytes of a w-wide row (a row of blocks for BC).
static UINT row_bytes(DXGI_FORMAT f, int w) { return is_bc(f) ? (w + 3) / 4 * bc_block(f) : w * fmt_bytes(f); }
static UINT rows(DXGI_FORMAT f, int h) { return is_bc(f) ? (h + 3) / 4 : h; }

// Random texel data, with RGBA16F made of halves in [0, 1].
static std::vector<BYTE> pattern(DXGI_FORMAT f, int w, int h, UINT pitch, unsigned seed)
{
    std::vector<BYTE> v(pitch * rows(f, h));
    fill_rand(v, seed);
    if (f == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        for (size_t i = 0; i + 1 < v.size(); i += 2) {
            USHORT hv = (USHORT)(0x3800 + (v[i] | v[i + 1] << 8) % 0x800); // 0.5 .. 1
            v[i] = hv & 0xff, v[i + 1] = hv >> 8;
        }
    }
    return v;
}

static const char *fmt_name(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "bgra8";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "rgba8";
    case DXGI_FORMAT_B8G8R8X8_UNORM: return "bgrx8";
    case DXGI_FORMAT_A8_UNORM: return "a8";
    case DXGI_FORMAT_R8_UNORM: return "r8";
    case DXGI_FORMAT_R8G8_UNORM: return "rg8";
    case DXGI_FORMAT_B5G6R5_UNORM: return "b5g6r5";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "rgb10a2";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "rgba16f";
    case DXGI_FORMAT_BC1_UNORM: return "bc1";
    case DXGI_FORMAT_BC2_UNORM: return "bc2";
    case DXGI_FORMAT_BC3_UNORM: return "bc3";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "bgra8srgb";
    default: return "fmt";
    }
}

static bool fmt_ok(Dev &v, DXGI_FORMAT f, UINT need)
{
    UINT s = 0;
    return SUCCEEDED(v.d->CheckFormatSupport(f, &s)) && (s & need) == need;
}

// ---------------------------------------------------------------------------
// Cases. Each puts one or more images through out().

static void c_clear(Dev &v)
{
    Target T(v);
    clear(v, T.rt.Get(), 0.1f, 0.6f, 0.9f, 0.5f);
    out("clear", readback(v, T.t.Get()));
    Target B(v, DXGI_FORMAT_B8G8R8A8_UNORM, 333, 77);
    clear(v, B.rt.Get(), 0.9f, 0.3f, 0.2f, 1);
    out("clear_bgra_odd", readback(v, B.t.Get()));
}

static void c_clearview(Dev &v)
{
    if (!v.c1 || !g_clearview) {
        out("clearview_rects", Img());
        return;
    }
    Target T(v, DXGI_FORMAT_B8G8R8A8_UNORM);
    D3D11_RECT r[3] = {{10, 10, 50, 40}, {100, 7, 255, 33}, {3, 200, 251, 251}};
    float c[4] = {1, 0, 0.5f, 1};
    v.c1->ClearView(T.rt.Get(), c, r, 3);
    float c2[4] = {0, 1, 0, 0.5f};
    D3D11_RECT r2 = {40, 30, 120, 150};
    v.c1->ClearView(T.rt.Get(), c2, &r2, 1);
    out("clearview_rects", readback(v, T.t.Get()));
}

// Texture creation with initial data, point-sampled 4:1 into the target.
static void c_formats(Dev &v)
{
    DXGI_FORMAT fs[] = {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8X8_UNORM,
                        DXGI_FORMAT_A8_UNORM, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8G8_UNORM,
                        DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM,
                        DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC2_UNORM,
                        DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB};
    struct { int w, h; } sizes[] = {{64, 64}, {61, 37}, {20, 12}};
    for (auto f : fs) {
        for (auto s : sizes) {
            if (is_bc(f) && (s.w % 4 || s.h % 4))
                continue;
            char name[64];
            snprintf(name, sizeof(name), "init_%s_%dx%d", fmt_name(f), s.w, s.h);
            if (!fmt_ok(v, f, D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)) {
                printf("  %s: %s cannot sample it\n", name, v.name);
                out(name, Img());
                if (!is_bc(f) && f != DXGI_FORMAT_B8G8R8X8_UNORM)
                    out(name, Img());
                continue;
            }
            UINT pitch = row_bytes(f, s.w) + (s.w & 1 ? 12 : 0);
            auto data = pattern(f, s.w, s.h, pitch, 1234 + s.w + f);
            D3D11_SUBRESOURCE_DATA init = {data.data(), pitch, 0};
            auto t = tex2d(v, s.w, s.h, f, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 1, 1, &init);
            if (!t)
                return;
            auto sv = srv(v, t.Get());
            Target T(v);
            Quad q;
            draw(v, T.rt.Get(), W, H, q, f == DXGI_FORMAT_A8_UNORM ? v.ps_a2rgb.Get() : v.ps_tex.Get(), sv.Get());
            out(name, readback(v, T.t.Get()), is_bc(f) || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ? 6 : 2);
            if (!is_bc(f) && f != DXGI_FORMAT_B8G8R8X8_UNORM) {
                snprintf(name, sizeof(name), "init_%s_%dx%d_raw", fmt_name(f), s.w, s.h);
                out(name, readback(v, t.Get()), 0);
            }
        }
    }
}

// UpdateSubresource of the whole texture, then of odd boxes with odd row
// pitches; sampled and read back raw.
static void c_update(Dev &v)
{
    DXGI_FORMAT fs[] = {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_A8_UNORM,
                        DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC3_UNORM};
    for (auto f : fs) {
        int w = is_bc(f) ? 96 : 97, h = is_bc(f) ? 60 : 61;
        char name[64];
        auto t = tex2d(v, w, h, f, D3D11_BIND_SHADER_RESOURCE);
        if (!t)
            return;
        UINT pitch = row_bytes(f, w) + 7;
        auto a = pattern(f, w, h, pitch, 77 + f);
        v.c->UpdateSubresource(t.Get(), 0, nullptr, a.data(), pitch, 0);
        struct { int x, y, w, h; } boxes[] = {{1, 3, 17, 9}, {40, 0, 57, 1}, {0, 59, 97, 2}, {63, 20, 5, 33}};
        struct { int x, y, w, h; } bcb[] = {{4, 4, 16, 8}, {40, 0, 56, 4}, {0, 56, 96, 4}, {60, 20, 8, 32}};
        for (int i = 0; i < 4; i++) {
            D3D11_BOX b;
            if (is_bc(f))
                b = {(UINT)bcb[i].x, (UINT)bcb[i].y, 0, (UINT)(bcb[i].x + bcb[i].w), (UINT)(bcb[i].y + bcb[i].h), 1};
            else
                b = {(UINT)boxes[i].x, (UINT)boxes[i].y, 0, (UINT)(boxes[i].x + boxes[i].w),
                     (UINT)(boxes[i].y + boxes[i].h), 1};
            int bw = b.right - b.left, bh = b.bottom - b.top;
            UINT p = row_bytes(f, bw) + 3 + 2 * i;
            auto d = pattern(f, bw, bh, p, 900 + i * 31 + f);
            v.c->UpdateSubresource(t.Get(), 0, &b, d.data(), p, 0);
        }
        auto sv = srv(v, t.Get());
        Target T(v);
        Quad q;
        draw(v, T.rt.Get(), W, H, q, f == DXGI_FORMAT_A8_UNORM ? v.ps_a2rgb.Get() : v.ps_tex.Get(), sv.Get());
        snprintf(name, sizeof(name), "update_%s", fmt_name(f));
        out(name, readback(v, T.t.Get()), is_bc(f) ? 6 : 2);
        snprintf(name, sizeof(name), "update_%s_raw", fmt_name(f));
        out(name, readback(v, t.Get()), 0);
    }
}

// Draw, UpdateSubresource, draw, ... on one texture in one batch: each draw
// must see the contents it was given at its time.
static void c_update_between_draws(Dev &v)
{
    for (int fi = 0; fi < 2; fi++) {
        DXGI_FORMAT f = fi ? DXGI_FORMAT_A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
        auto t = tex2d(v, 32, 32, f, D3D11_BIND_SHADER_RESOURCE);
        if (!t)
            return;
        auto sv = srv(v, t.Get());
        Target T(v);
        for (int i = 0; i < 16; i++) {
            UINT pitch = row_bytes(f, 32);
            auto d = pattern(f, 32, 32, pitch, 4000 + i);
            if (i & 1) {
                D3D11_BOX b = {4, 4, 0, 28, 20, 1};
                v.c->UpdateSubresource(t.Get(), 0, &b, d.data(), pitch, 0);
            } else {
                v.c->UpdateSubresource(t.Get(), 0, nullptr, d.data(), pitch, 0);
            }
            Quad q;
            q.x0 = (float)(i % 4) * 64, q.y0 = (float)(i / 4) * 64, q.x1 = q.x0 + 64, q.y1 = q.y0 + 64;
            draw(v, T.rt.Get(), W, H, q, fi ? v.ps_a2rgb.Get() : v.ps_tex.Get(), sv.Get());
        }
        out(fi ? "update_between_draws_a8" : "update_between_draws_bgra8", readback(v, T.t.Get()));
    }
}

// Dynamic textures, WRITE_DISCARD before each draw.
static void c_map_discard(Dev &v)
{
    DXGI_FORMAT fs[] = {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM};
    for (auto f : fs) {
        int tw = 45, th = 29;
        auto t = tex2d(v, tw, th, f, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DYNAMIC);
        if (!t)
            return;
        auto sv = srv(v, t.Get());
        Target T(v);
        for (int i = 0; i < 16; i++) {
            D3D11_MAPPED_SUBRESOURCE m;
            HR(v.c->Map(t.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m));
            UINT rb = row_bytes(f, tw);
            auto d = pattern(f, tw, th, rb, 7000 + i);
            for (int y = 0; y < th; y++)
                memcpy((BYTE *)m.pData + y * m.RowPitch, &d[y * rb], rb);
            v.c->Unmap(t.Get(), 0);
            Quad q;
            q.x0 = (float)(i % 4) * 64, q.y0 = (float)(i / 4) * 64, q.x1 = q.x0 + 64, q.y1 = q.y0 + 64;
            draw(v, T.rt.Get(), W, H, q, f == DXGI_FORMAT_A8_UNORM ? v.ps_a2rgb.Get() : v.ps_tex.Get(), sv.Get());
        }
        char name[64];
        snprintf(name, sizeof(name), "map_discard_%s", fmt_name(f));
        out(name, readback(v, T.t.Get()));
    }
}

// A dynamic vertex buffer filled with NO_OVERWRITE between draws, and a
// dynamic constant buffer with DISCARD per draw.
static void c_map_buffers(Dev &v)
{
    struct Vtx { float x, y; UINT c; };
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 4096;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Buffer> vb;
    HR(v.d->CreateBuffer(&bd, nullptr, &vb));
    Target T(v);
    UINT off = 0;
    for (int i = 0; i < 40; i++) {
        UINT need = 6 * sizeof(Vtx);
        bool wrap = off + need > bd.ByteWidth;
        if (wrap)
            off = 0;
        D3D11_MAPPED_SUBRESOURCE m;
        HR(v.c->Map(vb.Get(), 0, (i == 0 || wrap) ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m));
        Vtx *p = (Vtx *)((BYTE *)m.pData + off);
        float x0 = (i % 8) / 4.f - 1, y0 = 1 - (i / 8) / 2.5f, x1 = x0 + 0.24f, y1 = y0 - 0.38f;
        UINT c = 0xff000000u | (i * 37 & 0xff) | (i * 91 & 0xff) << 8 | (255 - i * 5) << 16;
        Vtx q[6] = {{x0, y0, c}, {x1, y0, c}, {x0, y1, c}, {x1, y0, c}, {x1, y1, c}, {x0, y1, c}};
        memcpy(p, q, sizeof(q));
        v.c->Unmap(vb.Get(), 0);
        UINT stride = sizeof(Vtx), o = off;
        v.c->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &o);
        v.c->IASetInputLayout(v.il_vb.Get());
        v.c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        v.c->VSSetShader(v.vs_vb.Get(), nullptr, 0);
        v.c->PSSetShader(v.ps_vcol.Get(), nullptr, 0);
        v.c->OMSetRenderTargets(1, T.rt.GetAddressOf(), nullptr);
        D3D11_VIEWPORT vp = {0, 0, W, H, 0, 1};
        v.c->RSSetViewports(1, &vp);
        v.c->RSSetState(v.rs.Get());
        v.c->OMSetBlendState(v.b_none.Get(), nullptr, 0xffffffff);
        v.c->OMSetDepthStencilState(v.ds_off.Get(), 0);
        v.c->Draw(6, 0);
        off += need;
    }
    out("map_nooverwrite_vb", readback(v, T.t.Get()));

    D3D11_BUFFER_DESC cd = {};
    cd.ByteWidth = 64;
    cd.Usage = D3D11_USAGE_DYNAMIC;
    cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Buffer> cb;
    HR(v.d->CreateBuffer(&cd, nullptr, &cb));
    Target T2(v);
    for (int i = 0; i < 64; i++) {
        D3D11_MAPPED_SUBRESOURCE m;
        HR(v.c->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m));
        float x0 = (i % 8) * 32.f, y0 = (i / 8) * 32.f;
        float d[16] = {x0 / W * 2 - 1, 1 - y0 / H * 2, (x0 + 30) / W * 2 - 1, 1 - (y0 + 30) / H * 2,
                       0, 0, 1, 1, (i & 7) / 7.f, (i >> 3) / 7.f, 0.5f, 1, 0, 0, 0, 0};
        memcpy(m.pData, d, sizeof(d));
        v.c->Unmap(cb.Get(), 0);
        v.c->OMSetRenderTargets(1, T2.rt.GetAddressOf(), nullptr);
        D3D11_VIEWPORT vp = {0, 0, W, H, 0, 1};
        v.c->RSSetViewports(1, &vp);
        v.c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        v.c->IASetInputLayout(nullptr);
        v.c->VSSetShader(v.vs_quad.Get(), nullptr, 0);
        v.c->VSSetConstantBuffers(0, 1, cb.GetAddressOf());
        v.c->PSSetShader(v.ps_col.Get(), nullptr, 0);
        v.c->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        v.c->Draw(4, 0);
    }
    out("map_discard_cb", readback(v, T2.t.Get()));
}

// CopySubresourceRegion: from a texture, from a render target just drawn,
// chains between render targets (DWM's dirty rectangles), and back.
static void c_copy(Dev &v)
{
    UINT pitch = 100 * 4;
    auto a = pattern(DXGI_FORMAT_B8G8R8A8_UNORM, 100, 80, pitch, 31337);
    D3D11_SUBRESOURCE_DATA init = {a.data(), pitch, 0};
    auto src = tex2d(v, 100, 80, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 1, 1,
                     &init);
    Target D(v, DXGI_FORMAT_B8G8R8A8_UNORM);
    if (g_fatal)
        return;
    D3D11_BOX b1 = {3, 5, 0, 60, 47, 1}, b2 = {0, 0, 0, 100, 80, 1}, b3 = {99, 79, 0, 100, 80, 1};
    v.c->CopySubresourceRegion(D.t.Get(), 0, 7, 9, 0, src.Get(), 0, &b1);
    v.c->CopySubresourceRegion(D.t.Get(), 0, 150, 170, 0, src.Get(), 0, &b2);
    v.c->CopySubresourceRegion(D.t.Get(), 0, 255, 0, 0, src.Get(), 0, &b3);
    out("copy_from_texture", readback(v, D.t.Get()));

    // Render target A drawn, copied into B, B drawn over, copied back into A.
    Target A(v, DXGI_FORMAT_B8G8R8A8_UNORM), B(v, DXGI_FORMAT_B8G8R8A8_UNORM);
    Quad q;
    q.x0 = 20, q.y0 = 20, q.x1 = 200, q.y1 = 120;
    q.col[0] = 1, q.col[1] = 0, q.col[2] = 0;
    draw(v, A.rt.Get(), W, H, q, v.ps_col.Get());
    D3D11_BOX ba = {0, 0, 0, 256, 128, 1};
    v.c->CopySubresourceRegion(B.t.Get(), 0, 0, 100, 0, A.t.Get(), 0, &ba);
    q.x0 = 60, q.y0 = 150, q.x1 = 120, q.y1 = 250, q.col[0] = 0, q.col[1] = 1;
    draw(v, B.rt.Get(), W, H, q, v.ps_col.Get());
    D3D11_BOX bb = {50, 140, 0, 130, 256, 1};
    v.c->CopySubresourceRegion(A.t.Get(), 0, 170, 10, 0, B.t.Get(), 0, &bb);
    q.x0 = 0, q.y0 = 0, q.x1 = 40, q.y1 = 256, q.col[1] = 0, q.col[2] = 1;
    draw(v, A.rt.Get(), W, H, q, v.ps_col.Get());
    out("copy_rt_chain_a", readback(v, A.t.Get()));
    out("copy_rt_chain_b", readback(v, B.t.Get()));

    // Within one texture, non-overlapping.
    D3D11_BOX bs = {0, 0, 0, 128, 128, 1};
    v.c->CopySubresourceRegion(A.t.Get(), 0, 128, 128, 0, A.t.Get(), 0, &bs);
    out("copy_same_resource", readback(v, A.t.Get()));

    // A copy into a texture that a draw sampled before it.
    Target C(v);
    auto bsv = srv(v, B.t.Get());
    Quad full;
    full.x1 = 128;
    draw(v, C.rt.Get(), W, H, full, v.ps_tex.Get(), bsv.Get());
    D3D11_BOX bc = {0, 0, 0, 100, 80, 1};
    v.c->CopySubresourceRegion(B.t.Get(), 0, 0, 0, 0, src.Get(), 0, &bc);
    full.x0 = 128, full.x1 = 256;
    draw(v, C.rt.Get(), W, H, full, v.ps_tex.Get(), bsv.Get());
    out("copy_after_sample", readback(v, C.t.Get()));

    // CopyResource of a whole render target.
    Target E(v, DXGI_FORMAT_B8G8R8A8_UNORM);
    v.c->CopyResource(E.t.Get(), A.t.Get());
    out("copy_resource", readback(v, E.t.Get()));

    // BC1 region copies.
    UINT bp = row_bytes(DXGI_FORMAT_BC1_UNORM, 64);
    auto bcd = pattern(DXGI_FORMAT_BC1_UNORM, 64, 64, bp, 555);
    D3D11_SUBRESOURCE_DATA bi = {bcd.data(), bp, 0};
    auto bcs = tex2d(v, 64, 64, DXGI_FORMAT_BC1_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 1, 1, &bi);
    std::vector<BYTE> bz(row_bytes(DXGI_FORMAT_BC1_UNORM, 128) * 16, 0);
    D3D11_SUBRESOURCE_DATA bzi = {bz.data(), row_bytes(DXGI_FORMAT_BC1_UNORM, 128), 0};
    auto bcdst = tex2d(v, 128, 64, DXGI_FORMAT_BC1_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 1, 1, &bzi);
    if (g_fatal)
        return;
    D3D11_BOX bb1 = {8, 4, 0, 40, 36, 1};
    v.c->CopySubresourceRegion(bcdst.Get(), 0, 64, 16, 0, bcs.Get(), 0, &bb1);
    v.c->CopySubresourceRegion(bcdst.Get(), 0, 0, 0, 0, bcs.Get(), 0, nullptr);
    out("copy_bc1_raw", readback(v, bcdst.Get()), 0);
}

// GenerateMips, then each level sampled.
static void c_genmips(Dev &v)
{
    DXGI_FORMAT fs[] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM};
    for (auto f : fs) {
        int s = 128;
        auto t = tex2d(v, s, s, f, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 0, 1,
                       nullptr, D3D11_RESOURCE_MISC_GENERATE_MIPS);
        if (!t)
            return;
        // Smooth content so that filter differences stay small.
        std::vector<UINT> d(s * s);
        for (int y = 0; y < s; y++)
            for (int x = 0; x < s; x++)
                d[y * s + x] = 0xff000000u | (x * 2) | (y * 2) << 8 | ((x + y) & 0xff) << 16;
        v.c->UpdateSubresource(t.Get(), 0, nullptr, d.data(), s * 4, 0);
        auto sv = srv(v, t.Get());
        v.c->GenerateMips(sv.Get());
        Target T(v);
        for (int l = 0; l < 8; l++) {
            Quad q;
            q.x0 = (float)(l % 4) * 64, q.y0 = (float)(l / 4) * 64, q.x1 = q.x0 + 64, q.y1 = q.y0 + 64;
            q.lod = (float)l;
            draw(v, T.rt.Get(), W, H, q, v.ps_lvl.Get(), sv.Get(), v.s_point.Get());
        }
        char name[64];
        snprintf(name, sizeof(name), "genmips_%s", fmt_name(f));
        out(name, readback(v, T.t.Get()), 8);
        snprintf(name, sizeof(name), "genmips_%s_level3_raw", fmt_name(f));
        out(name, readback(v, t.Get(), 3), 8);
    }
}

// Levels filled one by one (UpdateSubresource and initial data), sampled
// with point and trilinear filtering.
static void c_mips(Dev &v)
{
    for (int mode = 0; mode < 2; mode++) {
        const int s = 64, n = 7;
        std::vector<std::vector<BYTE>> lv(n);
        D3D11_SUBRESOURCE_DATA init[n];
        for (int l = 0; l < n; l++) {
            int w = max(1, s >> l);
            lv[l] = pattern(DXGI_FORMAT_B8G8R8A8_UNORM, w, w, w * 4, 100 + l);
            init[l] = {lv[l].data(), (UINT)w * 4, 0};
        }
        auto t = tex2d(v, s, s, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, n, 1,
                       mode ? init : nullptr);
        if (!t)
            return;
        if (!mode)
            for (int l = 0; l < n; l++)
                v.c->UpdateSubresource(t.Get(), l, nullptr, lv[l].data(), init[l].SysMemPitch, 0);
        auto sv = srv(v, t.Get());
        Target T(v);
        for (int l = 0; l < n; l++) {
            Quad q;
            q.x0 = (float)(l % 4) * 64, q.y0 = (float)(l / 4) * 64, q.x1 = q.x0 + 64, q.y1 = q.y0 + 64;
            q.lod = (float)l;
            draw(v, T.rt.Get(), W, H, q, v.ps_lvl.Get(), sv.Get(), v.s_point.Get());
        }
        // Minified with trilinear filtering: the hardware picks the levels.
        Quad q;
        q.x0 = 192, q.y0 = 192, q.x1 = 192 + 21, q.y1 = 192 + 21;
        draw(v, T.rt.Get(), W, H, q, v.ps_tex.Get(), sv.Get(), v.s_mip.Get());
        q.x0 = 220, q.y0 = 220, q.x1 = 220 + 7, q.y1 = 220 + 7;
        draw(v, T.rt.Get(), W, H, q, v.ps_tex.Get(), sv.Get(), v.s_mip.Get());
        out(mode ? "mips_init" : "mips_update", readback(v, T.t.Get()), 6);
        for (int l = 1; l < 4; l++) {
            char name[64];
            snprintf(name, sizeof(name), "mips_%s_level%d_raw", mode ? "init" : "update", l);
            out(name, readback(v, t.Get(), l), 0);
        }
    }
}

// Texture arrays: slices with initial data, a slice updated, a slice
// copied into, an array with levels.
static void c_array(Dev &v)
{
    const int s = 32, n = 4, mips = 2;
    std::vector<std::vector<BYTE>> lv(n * mips);
    std::vector<D3D11_SUBRESOURCE_DATA> init(n * mips);
    for (int i = 0; i < n; i++)
        for (int l = 0; l < mips; l++) {
            int w = s >> l, k = i * mips + l;
            lv[k] = pattern(DXGI_FORMAT_B8G8R8A8_UNORM, w, w, w * 4, 200 + k);
            init[k] = {lv[k].data(), (UINT)w * 4, 0};
        }
    auto t = tex2d(v, s, s, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, mips, n,
                   init.data());
    if (!t)
        return;
    auto upd = pattern(DXGI_FORMAT_B8G8R8A8_UNORM, 13, 11, 13 * 4 + 4, 300);
    D3D11_BOX b = {5, 7, 0, 18, 18, 1};
    v.c->UpdateSubresource(t.Get(), D3D11CalcSubresource(0, 2, mips), &b, upd.data(), 13 * 4 + 4, 0);
    auto c = pattern(DXGI_FORMAT_B8G8R8A8_UNORM, 16, 16, 64, 301);
    D3D11_SUBRESOURCE_DATA ci = {c.data(), 64, 0};
    auto cs = tex2d(v, 16, 16, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 1, 1, &ci);
    if (!cs)
        return;
    v.c->CopySubresourceRegion(t.Get(), D3D11CalcSubresource(0, 3, mips), 8, 8, 0, cs.Get(), 0, nullptr);
    v.c->CopySubresourceRegion(t.Get(), D3D11CalcSubresource(1, 1, mips), 0, 0, 0, cs.Get(), 0, nullptr);
    auto sv = srv(v, t.Get());
    Target T(v);
    for (int i = 0; i < n; i++)
        for (int l = 0; l < mips; l++) {
            Quad q;
            int k = i * mips + l;
            q.x0 = (float)(k % 4) * 64, q.y0 = (float)(k / 4) * 64, q.x1 = q.x0 + 64, q.y1 = q.y0 + 64;
            q.lod = (float)l, q.slice = (float)i;
            draw(v, T.rt.Get(), W, H, q, v.ps_arr.Get(), sv.Get(), v.s_point.Get(), nullptr, nullptr, 1);
        }
    out("array_slices", readback(v, T.t.Get()));
    for (int i = 0; i < n; i++) {
        char name[64];
        snprintf(name, sizeof(name), "array_slice%d_raw", i);
        out(name, readback(v, t.Get(), D3D11CalcSubresource(0, i, mips)), 0);
    }
    out("array_slice1_mip1_raw", readback(v, t.Get(), D3D11CalcSubresource(1, 1, mips)), 0);

    // Render into one slice of an array, then sample it.
    auto rta = tex2d(v, 64, 64, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                     D3D11_USAGE_DEFAULT, 1, 3);
    if (!rta)
        return;
    for (int i = 0; i < 3; i++) {
        auto r = rtv(v, rta.Get(), 0, i);
        clear(v, r.Get(), i == 0, i == 1, i == 2, 1);
        Quad q;
        q.x0 = 10.f * i, q.y0 = 5, q.x1 = 40, q.y1 = 50, q.col[0] = 1, q.col[1] = 1, q.col[2] = 0.5f * i;
        draw(v, r.Get(), 64, 64, q, v.ps_col.Get());
    }
    auto asv = srv(v, rta.Get());
    Target T2(v);
    for (int i = 0; i < 3; i++) {
        Quad q;
        q.x0 = 64.f * i, q.y0 = 0, q.x1 = q.x0 + 64, q.y1 = 64, q.slice = (float)i;
        draw(v, T2.rt.Get(), W, H, q, v.ps_arr.Get(), asv.Get(), v.s_point.Get(), nullptr, nullptr, 1);
    }
    out("array_render_slices", readback(v, T2.t.Get()));
}

// An atlas sampled in parts with bilinear filtering and the address modes.
static void c_atlas(Dev &v)
{
    const int s = 256;
    std::vector<UINT> d(s * s);
    for (int y = 0; y < s; y++)
        for (int x = 0; x < s; x++) {
            int cell = (x / 32) + 8 * (y / 32);
            d[y * s + x] = 0xff000000u | ((cell * 53) & 0xff) | ((x * 8) & 0xff) << 8 | ((y * 8) & 0xff) << 16;
        }
    D3D11_SUBRESOURCE_DATA init = {d.data(), s * 4, 0};
    auto t = tex2d(v, s, s, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 1, 1, &init);
    if (!t)
        return;
    auto sv = srv(v, t.Get());
    Target T(v);
    struct { float x0, y0, x1, y1, u0, v0, u1, v1; ID3D11SamplerState *s; } q[] = {
        {0, 0, 64, 64, 0, 0, 0.125f, 0.125f, v.s_linear.Get()},
        {64, 0, 160, 96, 0.25f, 0.25f, 0.375f, 0.375f, v.s_linear.Get()},
        {160, 0, 256, 48, 0.5f, 0.5f, 0.875f, 0.625f, v.s_linear.Get()},
        {0, 100, 128, 228, -0.5f, -0.5f, 1.5f, 1.5f, v.s_wrap.Get()},
        {128, 100, 256, 228, -0.5f, -0.5f, 1.5f, 1.5f, v.s_border.Get()},
        {0, 230, 256, 256, 0.1f, 0.1f, 0.9f, 0.15f, v.s_point.Get()},
    };
    for (auto &e : q) {
        Quad qq;
        qq.x0 = e.x0, qq.y0 = e.y0, qq.x1 = e.x1, qq.y1 = e.y1, qq.u0 = e.u0, qq.v0 = e.v0, qq.u1 = e.u1, qq.v1 = e.v1;
        draw(v, T.rt.Get(), W, H, qq, v.ps_tex.Get(), sv.Get(), e.s);
    }
    out("atlas_filtering", readback(v, T.t.Get()), 6);
}

// Blending as DWM and XAML use it, over a patterned background.
static void c_blend(Dev &v)
{
    auto bgd = pattern(DXGI_FORMAT_B8G8R8A8_UNORM, 64, 64, 256, 42);
    for (size_t i = 3; i < bgd.size(); i += 4)
        bgd[i] = 255;
    D3D11_SUBRESOURCE_DATA bi = {bgd.data(), 256, 0};
    auto bg = tex2d(v, 64, 64, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 1, 1, &bi);
    // A premultiplied BGRA8 texture: colour <= alpha.
    auto fg = pattern(DXGI_FORMAT_B8G8R8A8_UNORM, 32, 32, 128, 43);
    for (size_t i = 0; i < fg.size(); i += 4)
        for (int c = 0; c < 3; c++)
            fg[i + c] = (BYTE)(fg[i + c] * fg[i + 3] / 255);
    D3D11_SUBRESOURCE_DATA fi = {fg.data(), 128, 0};
    auto ft = tex2d(v, 32, 32, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 1, 1, &fi);
    if (g_fatal)
        return;
    auto bsv = srv(v, bg.Get()), fsv = srv(v, ft.Get());
    for (int fmt = 0; fmt < 2; fmt++) {
        Target T(v, fmt ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM);
        Quad full;
        draw(v, T.rt.Get(), W, H, full, v.ps_tex.Get(), bsv.Get());
        ID3D11BlendState *bs[] = {v.b_premul.Get(), v.b_straight.Get(), v.b_add.Get(), v.b_mask_rgb.Get(),
                                  v.b_factor.Get()};
        float factor[4] = {0.25f, 0.5f, 0.75f, 1};
        for (int i = 0; i < 5; i++) {
            Quad q;
            q.x0 = (float)(i % 3) * 85, q.y0 = (float)(i / 3) * 85, q.x1 = q.x0 + 64, q.y1 = q.y0 + 64;
            draw(v, T.rt.Get(), W, H, q, v.ps_tex.Get(), fsv.Get(), v.s_point.Get(), bs[i], nullptr, 0, nullptr,
                 nullptr, 0, factor);
        }
        // A solid colour with alpha 0.5 premultiplied, twice overlapping.
        Quad q;
        q.x0 = 180, q.y0 = 180, q.x1 = 250, q.y1 = 250, q.col[0] = 0.4f, q.col[1] = 0.1f, q.col[2] = 0.2f, q.col[3] = 0.5f;
        draw(v, T.rt.Get(), W, H, q, v.ps_col.Get(), nullptr, nullptr, v.b_premul.Get());
        q.x0 = 200, q.y0 = 200, q.x1 = 256, q.y1 = 256;
        draw(v, T.rt.Get(), W, H, q, v.ps_col.Get(), nullptr, nullptr, v.b_premul.Get());
        out(fmt ? "blend_bgra8" : "blend_rgba8", readback(v, T.t.Get()), 2);
    }
}

// A8 coverage times a colour, premultiplied: text and masks.
static void c_mask(Dev &v)
{
    const int gw = 23, gh = 31;
    auto atlas = tex2d(v, 256, 256, DXGI_FORMAT_A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
    if (!atlas)
        return;
    std::vector<BYTE> z(256 * 256, 0);
    v.c->UpdateSubresource(atlas.Get(), 0, nullptr, z.data(), 256, 0);
    auto sv = srv(v, atlas.Get());
    Target T(v, DXGI_FORMAT_B8G8R8A8_UNORM);
    clear(v, T.rt.Get(), 1, 1, 1, 1);
    // Glyphs added to the atlas one by one, each drawn right after.
    for (int i = 0; i < 60; i++) {
        int ax = (i % 10) * gw, ay = (i / 10) * gh;
        auto g = pattern(DXGI_FORMAT_A8_UNORM, gw, gh, gw + 1, 500 + i);
        D3D11_BOX b = {(UINT)ax, (UINT)ay, 0, (UINT)(ax + gw), (UINT)(ay + gh), 1};
        v.c->UpdateSubresource(atlas.Get(), 0, &b, g.data(), gw + 1, 0);
        Quad q;
        q.x0 = (float)(i % 10) * 25, q.y0 = (float)(i / 10) * 40, q.x1 = q.x0 + gw, q.y1 = q.y0 + gh;
        q.u0 = ax / 256.f, q.v0 = ay / 256.f, q.u1 = (ax + gw) / 256.f, q.v1 = (ay + gh) / 256.f;
        q.col[0] = 0.1f * (i % 10), q.col[1] = 0, q.col[2] = 0.5f, q.col[3] = 1;
        for (int c = 0; c < 3; c++)
            q.col[c] *= q.col[3];
        draw(v, T.rt.Get(), W, H, q, v.ps_mask.Get(), sv.Get(), v.s_point.Get(), v.b_premul.Get());
    }
    out("a8_glyph_atlas", readback(v, T.t.Get()));
    out("a8_glyph_atlas_raw", readback(v, atlas.Get()), 0);
}

static void c_scissor(Dev &v)
{
    Target T(v);
    D3D11_RECT r[] = {{10, 10, 100, 60}, {50, 40, 250, 41}, {200, 100, 256, 256}, {0, 0, 0, 0}};
    for (int i = 0; i < 4; i++) {
        Quad q;
        q.col[0] = i * 0.3f, q.col[1] = 1 - i * 0.3f, q.col[2] = 0.5f;
        draw(v, T.rt.Get(), W, H, q, v.ps_col.Get(), nullptr, nullptr, nullptr, &r[i]);
    }
    Quad q;
    q.x0 = 120, q.y0 = 120, q.x1 = 180, q.y1 = 180, q.col[0] = 1, q.col[1] = 1, q.col[2] = 0;
    draw(v, T.rt.Get(), W, H, q, v.ps_col.Get());
    out("scissor", readback(v, T.t.Get()));
}

// Render to a texture, then sample it: point, linear, and a level of a
// mipmapped render target.
static void c_rtt(Dev &v)
{
    Target R(v, DXGI_FORMAT_B8G8R8A8_UNORM, 128, 96);
    for (int i = 0; i < 6; i++) {
        Quad q;
        q.x0 = i * 20.f, q.y0 = i * 13.f, q.x1 = q.x0 + 30, q.y1 = q.y0 + 25;
        q.col[0] = i / 5.f, q.col[1] = 1 - i / 5.f, q.col[2] = 0.3f, q.col[3] = 1;
        draw(v, R.rt.Get(), 128, 96, q, v.ps_col.Get());
    }
    auto sv = srv(v, R.t.Get());
    Target T(v);
    Quad a;
    a.x1 = 128, a.y1 = 96;
    draw(v, T.rt.Get(), W, H, a, v.ps_tex.Get(), sv.Get(), v.s_point.Get());
    Quad b;
    b.x0 = 128, b.y0 = 100, b.x1 = 256, b.y1 = 256;
    draw(v, T.rt.Get(), W, H, b, v.ps_tex.Get(), sv.Get(), v.s_linear.Get());
    // Draw into R again after it was sampled; sample again.
    Quad c;
    c.x0 = 0, c.y0 = 0, c.x1 = 128, c.y1 = 10, c.col[0] = 1, c.col[1] = 1, c.col[2] = 1;
    draw(v, R.rt.Get(), 128, 96, c, v.ps_col.Get());
    Quad d;
    d.x0 = 0, d.y0 = 100, d.x1 = 128, d.y1 = 196;
    draw(v, T.rt.Get(), W, H, d, v.ps_tex.Get(), sv.Get(), v.s_point.Get());
    out("render_then_sample", readback(v, T.t.Get()), 4);

    auto m = tex2d(v, 128, 128, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                   D3D11_USAGE_DEFAULT, 3);
    if (!m)
        return;
    for (int l = 0; l < 3; l++) {
        auto r = rtv(v, m.Get(), l);
        clear(v, r.Get(), l == 0, l == 1, l == 2, 1);
        int s = 128 >> l;
        Quad q;
        q.x0 = s / 4.f, q.y0 = s / 4.f, q.x1 = s * 3 / 4.f, q.y1 = s / 2.f, q.col[0] = 1, q.col[1] = 1;
        q.col[2] = 1;
        draw(v, r.Get(), s, s, q, v.ps_col.Get());
    }
    auto msv = srv(v, m.Get());
    Target T2(v);
    for (int l = 0; l < 3; l++) {
        Quad q;
        q.x0 = l * 85.f, q.x1 = q.x0 + 80, q.y0 = 0, q.y1 = 80, q.lod = (float)l;
        draw(v, T2.rt.Get(), W, H, q, v.ps_lvl.Get(), msv.Get(), v.s_point.Get());
    }
    out("render_into_mip_levels", readback(v, T2.t.Get()));
}

// A shared texture drawn on one device, opened and read on another.
// Until the device's work so far is done, with an event query.
static void gpu_idle(Dev &v)
{
    D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
    ComPtr<ID3D11Query> q;
    if (FAILED(v.d->CreateQuery(&qd, &q)))
        return;
    v.c->End(q.Get());
    BOOL done = FALSE;
    for (int i = 0; i < 20000 && v.c->GetData(q.Get(), &done, sizeof(done), 0) != S_OK; i++)
        Sleep(0);
}

// modes: 0 plain shared, read after a Flush only (D3D does not promise
// this is complete); 1 keyed mutex; 2 plain shared, the writer's work
// waited for with an event query first; 3 keyed mutex and that wait.
static void c_shared(Dev &v)
{
    static const char *names[] = {"shared_flush_only", "shared_keyedmutex", "shared_after_query",
                                  "shared_keyedmutex_after_query", "shared_read_by_writer",
                                  "shared_reader_idle_before_map"};
    for (int mode = 0; mode < 6; mode++) {
        int km = mode & 1;
        auto t = tex2d(v, 128, 128, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                       D3D11_USAGE_DEFAULT, 1, 1, nullptr,
                       km ? D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX : D3D11_RESOURCE_MISC_SHARED);
        if (!t)
            return;
        ComPtr<IDXGIKeyedMutex> mx;
        if (km) {
            HR(t.As(&mx));
            HR(mx->AcquireSync(0, 1000));
        }
        auto r = rtv(v, t.Get());
        clear(v, r.Get(), 0.2f, 0.3f, 0.9f, 1);
        for (int i = 0; i < 5; i++) {
            Quad q;
            q.x0 = i * 23.f, q.y0 = i * 19.f, q.x1 = q.x0 + 40, q.y1 = q.y0 + 30;
            q.col[0] = 1, q.col[1] = i / 4.f, q.col[2] = 0, q.col[3] = 1;
            draw(v, r.Get(), 128, 128, q, v.ps_col.Get());
        }
        if (km)
            HR(mx->ReleaseSync(1));
        v.c->Flush();
        if (mode >= 2)
            gpu_idle(v);
        if (mode == 4) {
            // The device that drew it reads it back.
            out(names[mode], readback(v, t.Get()));
            continue;
        }
        ComPtr<IDXGIResource> dr;
        HR(t.As(&dr));
        HANDLE h;
        HR(dr->GetSharedHandle(&h));
        // The second device on the same adapter.
        D3D_FEATURE_LEVEL fl = v.d->GetFeatureLevel();
        ComPtr<ID3D11Device> d2;
        ComPtr<ID3D11DeviceContext> c2;
        DXGI_ADAPTER_DESC ad;
        v.adapter->GetDesc(&ad);
        bool warp = wcsstr(ad.Description, L"Basic Render") != nullptr;
        HR(D3D11CreateDevice(warp ? nullptr : v.adapter.Get(), warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN,
                             nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &d2, nullptr, &c2));
        ComPtr<ID3D11Texture2D> o;
        HR(d2->OpenSharedResource(h, IID_PPV_ARGS(&o)));
        ComPtr<IDXGIKeyedMutex> mx2;
        if (km) {
            HR(o.As(&mx2));
            HR(mx2->AcquireSync(1, 1000));
        }
        Dev v2;
        v2.name = "second";
        v2.d = d2, v2.c = c2;
        g_idle_before_map = mode == 5;
        Img im = readback(v2, o.Get());
        g_idle_before_map = false;
        if (mode == 2) {
            // The same again on the reader: a second read of the same pixels.
            std::string n2 = std::string(names[mode]) + "_second_read";
            g_out->push_back({n2, readback(v2, o.Get()), 2});
            // And through a draw on the reader instead of a copy.
            auto osv = srv(v2, o.Get());
            ComPtr<ID3D11Texture2D> rt2;
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = td.Height = 128, td.MipLevels = td.ArraySize = 1, td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1, td.BindFlags = D3D11_BIND_RENDER_TARGET;
            if (osv && SUCCEEDED(d2->CreateTexture2D(&td, nullptr, &rt2)) && make_shaders(v2)) {
                auto r2 = rtv(v2, rt2.Get());
                Quad fq;
                draw(v2, r2.Get(), 128, 128, fq, v2.ps_tex.Get(), osv.Get(), v2.s_point.Get());
                n2 = std::string(names[mode]) + "_sampled_by_reader";
                g_out->push_back({n2, readback(v2, rt2.Get()), 2});
            }
        }
        if (km)
            mx2->ReleaseSync(0);
        out(names[mode], std::move(im));
    }
}

static void c_msaa(Dev &v)
{
    UINT q = 0;
    v.d->CheckMultisampleQualityLevels(DXGI_FORMAT_B8G8R8A8_UNORM, 4, &q);
    if (!q) {
        printf("  msaa: %s has no 4x BGRA8\n", v.name);
        out("msaa4_resolve", Img());
        return;
    }
    auto ms = tex2d(v, W, H, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 1, 1, nullptr, 0,
                    4);
    if (!ms)
        return;
    ComPtr<ID3D11RenderTargetView> r;
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
    HR(v.d->CreateRenderTargetView(ms.Get(), &rd, &r));
    clear(v, r.Get(), 0, 0, 0, 1);
    for (int i = 0; i < 4; i++) {
        Quad qd;
        qd.x0 = 10.f + i * 50.3f, qd.y0 = 20.5f + i * 30.f, qd.x1 = qd.x0 + 40.5f, qd.y1 = qd.y0 + 100.25f;
        qd.col[0] = 1, qd.col[1] = i / 3.f, qd.col[2] = 0.5f, qd.col[3] = 1;
        draw(v, r.Get(), W, H, qd, v.ps_col.Get(), nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, 0, nullptr,
             v.rs_ms.Get());
    }
    Target T(v, DXGI_FORMAT_B8G8R8A8_UNORM);
    v.c->ResolveSubresource(T.t.Get(), 0, ms.Get(), 0, DXGI_FORMAT_B8G8R8A8_UNORM);
    out("msaa4_resolve", readback(v, T.t.Get()), 2);
}

static void c_depth_stencil(Dev &v)
{
    auto ds = tex2d(v, W, H, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_BIND_DEPTH_STENCIL);
    if (!ds)
        return;
    ComPtr<ID3D11DepthStencilView> dsv;
    HR(v.d->CreateDepthStencilView(ds.Get(), nullptr, &dsv));
    v.c->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    D3D11_DEPTH_STENCIL_DESC d = {};
    d.StencilEnable = TRUE;
    d.StencilReadMask = d.StencilWriteMask = 0xff;
    d.FrontFace.StencilFunc = d.BackFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    d.FrontFace.StencilPassOp = d.BackFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
    d.FrontFace.StencilFailOp = d.BackFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
    d.FrontFace.StencilDepthFailOp = d.BackFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
    ComPtr<ID3D11DepthStencilState> write, test, depth;
    HR(v.d->CreateDepthStencilState(&d, &write));
    d.FrontFace.StencilFunc = d.BackFace.StencilFunc = D3D11_COMPARISON_EQUAL;
    d.FrontFace.StencilPassOp = d.BackFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
    HR(v.d->CreateDepthStencilState(&d, &test));
    D3D11_DEPTH_STENCIL_DESC z = {};
    z.DepthEnable = TRUE;
    z.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    z.DepthFunc = D3D11_COMPARISON_LESS;
    HR(v.d->CreateDepthStencilState(&z, &depth));
    Target T(v);
    // Write stencil 1 in a rectangle (colour writes still happen).
    Quad q;
    q.x0 = 40, q.y0 = 40, q.x1 = 160, q.y1 = 120, q.col[0] = 0.2f, q.col[1] = 0.2f, q.col[2] = 0.6f;
    draw(v, T.rt.Get(), W, H, q, v.ps_col.Get(), nullptr, nullptr, nullptr, nullptr, 0, dsv.Get(), write.Get(), 1);
    // A full quad only where stencil is 1.
    Quad f;
    f.col[0] = 1, f.col[1] = 0.8f, f.col[2] = 0;
    draw(v, T.rt.Get(), W, H, f, v.ps_col.Get(), nullptr, nullptr, nullptr, nullptr, 0, dsv.Get(), test.Get(), 1);
    // Depth: a near quad, then a far quad over it.
    Quad n;
    n.x0 = 100, n.y0 = 130, n.x1 = 220, n.y1 = 250, n.z = 0.3f, n.col[0] = 0, n.col[1] = 1, n.col[2] = 0;
    draw(v, T.rt.Get(), W, H, n, v.ps_col.Get(), nullptr, nullptr, nullptr, nullptr, 0, dsv.Get(), depth.Get());
    Quad fa;
    fa.x0 = 60, fa.y0 = 160, fa.x1 = 256, fa.y1 = 220, fa.z = 0.6f, fa.col[0] = 1, fa.col[1] = 0, fa.col[2] = 1;
    draw(v, T.rt.Get(), W, H, fa, v.ps_col.Get(), nullptr, nullptr, nullptr, nullptr, 0, dsv.Get(), depth.Get());
    out("depth_stencil", readback(v, T.t.Get()));
}

static void c_rgba16f(Dev &v)
{
    if (!fmt_ok(v, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_BLENDABLE)) {
        printf("  rgba16f: %s cannot render or blend it\n", v.name);
        return;
    }
    Target R(v, DXGI_FORMAT_R16G16B16A16_FLOAT);
    for (int i = 0; i < 6; i++) {
        Quad q;
        q.x0 = i * 35.f, q.y0 = i * 30.f, q.x1 = q.x0 + 90, q.y1 = q.y0 + 70;
        q.col[0] = 0.5f * (i & 1), q.col[1] = 0.1f * i, q.col[2] = 0.3f, q.col[3] = 0.6f;
        draw(v, R.rt.Get(), W, H, q, v.ps_col.Get(), nullptr, nullptr, v.b_premul.Get());
    }
    auto sv = srv(v, R.t.Get());
    Target T(v);
    Quad full;
    draw(v, T.rt.Get(), W, H, full, v.ps_tex.Get(), sv.Get());
    out("rgba16f_blend_then_sample", readback(v, T.t.Get()));
    out("rgba16f_raw", readback(v, R.t.Get()));
}

// A staging texture written by the CPU, copied into a default texture.
static void c_staging_upload(Dev &v)
{
    auto st = tex2d(v, 77, 50, DXGI_FORMAT_B8G8R8A8_UNORM, 0, D3D11_USAGE_STAGING, 1, 1, nullptr, 0, 1,
                    D3D11_CPU_ACCESS_WRITE | D3D11_CPU_ACCESS_READ);
    auto dt = tex2d(v, 128, 128, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
    if (g_fatal)
        return;
    std::vector<UINT> z(128 * 128, 0xff102030u);
    v.c->UpdateSubresource(dt.Get(), 0, nullptr, z.data(), 512, 0);
    for (int i = 0; i < 3; i++) {
        D3D11_MAPPED_SUBRESOURCE m;
        HR(v.c->Map(st.Get(), 0, D3D11_MAP_WRITE, 0, &m));
        auto d = pattern(DXGI_FORMAT_B8G8R8A8_UNORM, 77, 50, 77 * 4, 800 + i);
        for (int y = 0; y < 50; y++)
            memcpy((BYTE *)m.pData + y * m.RowPitch, &d[y * 77 * 4], 77 * 4);
        v.c->Unmap(st.Get(), 0);
        v.c->CopySubresourceRegion(dt.Get(), 0, i * 20, i * 30, 0, st.Get(), 0, nullptr);
    }
    out("staging_upload_raw", readback(v, dt.Get()), 0);
}

// Buffer<float4> read in the pixel shader, the buffer updated with boxes
// between draws.
static void c_buffer_srv(Dev &v)
{
    const int n = 16 * 16;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = n * 4;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    auto d = pattern(DXGI_FORMAT_R8G8B8A8_UNORM, n, 1, n * 4, 999);
    D3D11_SUBRESOURCE_DATA init = {d.data(), 0, 0};
    ComPtr<ID3D11Buffer> b;
    HR(v.d->CreateBuffer(&bd, &init, &b));
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0, sd.Buffer.NumElements = n;
    ComPtr<ID3D11ShaderResourceView> sv;
    HR(v.d->CreateShaderResourceView(b.Get(), &sd, &sv));
    Target T(v);
    for (int i = 0; i < 4; i++) {
        if (i) {
            auto u = pattern(DXGI_FORMAT_R8G8B8A8_UNORM, 37, 1, 37 * 4, 1000 + i);
            D3D11_BOX bx = {(UINT)(i * 40 * 4), 0, 0, (UINT)((i * 40 + 37) * 4), 1, 1};
            v.c->UpdateSubresource(b.Get(), 0, &bx, u.data(), 0, 0);
        }
        Quad q;
        q.x0 = (i % 2) * 128.f, q.y0 = (i / 2) * 128.f, q.x1 = q.x0 + 128, q.y1 = q.y0 + 128, q.n = 16;
        draw(v, T.rt.Get(), W, H, q, v.ps_buf.Get(), sv.Get(), nullptr, nullptr, nullptr, 2);
    }
    out("buffer_srv_updates", readback(v, T.t.Get()));
}

// Many textures made with initial data and sampled at once, then freed:
// memory reused from freed textures must not show through.
static void c_recycle(Dev &v)
{
    Target T(v);
    for (int i = 0; i < 64; i++) {
        int s = 64 + (i % 5) * 16;
        auto d = pattern(DXGI_FORMAT_B8G8R8A8_UNORM, s, s, s * 4, 1500 + i);
        D3D11_SUBRESOURCE_DATA init = {d.data(), (UINT)s * 4, 0};
        auto t = tex2d(v, s, s, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 1, 1,
                       &init);
        if (!t)
            return;
        auto sv = srv(v, t.Get());
        Quad q;
        q.x0 = (i % 8) * 32.f, q.y0 = (i / 8) * 32.f, q.x1 = q.x0 + 32, q.y1 = q.y0 + 32;
        draw(v, T.rt.Get(), W, H, q, v.ps_tex.Get(), sv.Get());
        if (i % 16 == 15)
            v.c->Flush();
    }
    out("recycle_textures", readback(v, T.t.Get()));
}

// A large texture (an image or a wallpaper): 2048x1536, parts sampled.
static void c_large(Dev &v)
{
    const int w = 2048, h = 1536;
    auto d = pattern(DXGI_FORMAT_B8G8R8A8_UNORM, w, h, w * 4, 2024);
    D3D11_SUBRESOURCE_DATA init = {d.data(), w * 4, 0};
    auto t = tex2d(v, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 1, 1, &init);
    if (!t)
        return;
    auto sv = srv(v, t.Get());
    Target T(v);
    for (int i = 0; i < 4; i++) {
        Quad q;
        q.x0 = (i % 2) * 128.f, q.y0 = (i / 2) * 128.f, q.x1 = q.x0 + 128, q.y1 = q.y0 + 128;
        float u = (i * 517 % 1900) / (float)w, vv = (i * 311 % 1400) / (float)h;
        q.u0 = u, q.v0 = vv, q.u1 = u + 128.f / w, q.v1 = vv + 128.f / h;
        draw(v, T.rt.Get(), W, H, q, v.ps_tex.Get(), sv.Get());
    }
    out("large_texture_parts", readback(v, T.t.Get()));
}

// DWM's batches: rectangles in one DrawIndexed, each with an integer per
// vertex that picks its colour and texture transform out of a 250-entry
// constant array. The array is a dynamic buffer refilled with DISCARD,
// the vertices appended with NO_OVERWRITE, the indices 16-bit with a base
// vertex; several batches per frame, several frames.
static void c_dwm_batch(Dev &v)
{
    struct Vtx { float x, y; short k, a; };
    const int rects = 40;
    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_DYNAMIC, bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.ByteWidth = 64 * 1024, bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    ComPtr<ID3D11Buffer> vb, ib, cb1, cb0;
    HR(v.d->CreateBuffer(&bd, nullptr, &vb));
    bd.ByteWidth = 16 * 1024, bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    HR(v.d->CreateBuffer(&bd, nullptr, &ib));
    bd.ByteWidth = 250 * 16, bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    HR(v.d->CreateBuffer(&bd, nullptr, &cb1));
    float xf[4] = {2.f / W, -1, -2.f / H, 1};
    D3D11_BUFFER_DESC b0 = {};
    b0.ByteWidth = 16, b0.Usage = D3D11_USAGE_DEFAULT, b0.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA x0 = {xf, 0, 0};
    HR(v.d->CreateBuffer(&b0, &x0, &cb0));
    // A texture for the textured batches.
    auto td = pattern(DXGI_FORMAT_B8G8R8A8_UNORM, 64, 64, 256, 4242);
    D3D11_SUBRESOURCE_DATA ti = {td.data(), 256, 0};
    auto tex = tex2d(v, 64, 64, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 1, 1, &ti);
    if (!tex)
        return;
    auto tsv = srv(v, tex.Get());
    UINT voff = 0, ioff = 0;
    for (int frame = 0; frame < 3; frame++) {
        Target T(v, DXGI_FORMAT_B8G8R8A8_UNORM);
        for (int batch = 0; batch < 4; batch++) {
            bool textured = batch & 1;
            D3D11_MAPPED_SUBRESOURCE m;
            HR(v.c->Map(cb1.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m));
            float *pal = (float *)m.pData;
            g_seed = 100 * frame + batch;
            for (int i = 0; i < 250 * 4; i++)
                pal[i] = (rnd() & 255) / 255.f;
            // Texture transforms: rows 3r+1, 3r+2 map pixels to texels.
            for (int r = 0; r < rects; r++) {
                float *u = pal + (3 * r + 1) * 4, *w = pal + (3 * r + 2) * 4;
                u[0] = 1.f / 64, u[1] = 0, u[2] = (rnd() & 63) / 64.f;
                w[0] = 0, w[1] = 1.f / 64, w[2] = (rnd() & 63) / 64.f;
            }
            v.c->Unmap(cb1.Get(), 0);
            UINT vneed = rects * 4 * sizeof(Vtx), ineed = rects * 6 * 2;
            D3D11_MAP mv = D3D11_MAP_WRITE_NO_OVERWRITE, mi = D3D11_MAP_WRITE_NO_OVERWRITE;
            if (voff + vneed > 64 * 1024 || (frame == 0 && batch == 0))
                voff = 0, mv = D3D11_MAP_WRITE_DISCARD;
            if (ioff + ineed > 16 * 1024 || (frame == 0 && batch == 0))
                ioff = 0, mi = D3D11_MAP_WRITE_DISCARD;
            HR(v.c->Map(vb.Get(), 0, mv, 0, &m));
            Vtx *p = (Vtx *)((BYTE *)m.pData + voff);
            for (int r = 0; r < rects; r++) {
                float x = (float)((r % 8) * 32 + batch * 3), y = (float)((r / 8) * 50 + batch * 5);
                float w = 20 + (r % 3) * 4.f, h = 30;
                short k = (short)(3 * r), a = (short)(128 + (r * 7) % 128);
                p[4 * r + 0] = {x, y, k, a};
                p[4 * r + 1] = {x + w, y, k, a};
                p[4 * r + 2] = {x, y + h, k, a};
                p[4 * r + 3] = {x + w, y + h, k, a};
            }
            v.c->Unmap(vb.Get(), 0);
            HR(v.c->Map(ib.Get(), 0, mi, 0, &m));
            USHORT *ix = (USHORT *)((BYTE *)m.pData + ioff);
            for (int r = 0; r < rects; r++) {
                USHORT q[6] = {0, 1, 2, 1, 3, 2};
                for (int j = 0; j < 6; j++)
                    ix[6 * r + j] = (USHORT)(4 * r + q[j]);
            }
            v.c->Unmap(ib.Get(), 0);
            UINT stride = sizeof(Vtx), zero = 0;
            v.c->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &zero);
            v.c->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
            v.c->IASetInputLayout(v.il_dwm.Get());
            v.c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            v.c->VSSetShader(v.vs_dwm.Get(), nullptr, 0);
            ID3D11Buffer *cbs[3] = {nullptr, cb1.Get(), cb0.Get()};
            v.c->VSSetConstantBuffers(0, 3, cbs);
            v.c->PSSetShader(textured ? v.ps_dwm_tex.Get() : v.ps_vcol.Get(), nullptr, 0);
            ID3D11ShaderResourceView *sv = textured ? tsv.Get() : nullptr;
            v.c->PSSetShaderResources(0, 1, &sv);
            v.c->PSSetSamplers(0, 1, v.s_point.GetAddressOf());
            v.c->OMSetRenderTargets(1, T.rt.GetAddressOf(), nullptr);
            D3D11_VIEWPORT vp = {0, 0, W, H, 0, 1};
            v.c->RSSetViewports(1, &vp);
            v.c->RSSetState(v.rs.Get());
            v.c->OMSetBlendState(v.b_premul.Get(), nullptr, 0xffffffff);
            v.c->OMSetDepthStencilState(v.ds_off.Get(), 0);
            v.c->DrawIndexed(rects * 6, ioff / 2, (INT)(voff / sizeof(Vtx)));
            voff += vneed, ioff += ineed;
        }
        ID3D11ShaderResourceView *none = nullptr;
        v.c->PSSetShaderResources(0, 1, &none);
        char name[64];
        snprintf(name, sizeof(name), "dwm_batch_frame%d", frame);
        out(name, readback(v, T.t.Get()), 3);
    }
}

// What LogonUI does with the account picture (its UMD log, 2026-12-17):
// a 258x258 staging texture written through Map, copied into a shared
// 1024x1024 DirectComposition atlas at 0,1 (and 9x9 pieces of it next to
// that), and the atlas read by another device, as DWM reads it. Read once
// by the drawing device and once by a second device.
static void c_xaml_atlas(Dev &v)
{
    for (int pass = 0; pass < 2; pass++) {
        auto atlas = tex2d(v, 1024, 1024, DXGI_FORMAT_B8G8R8A8_UNORM,
                           D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 1, 1, nullptr,
                           D3D11_RESOURCE_MISC_SHARED);
        auto st = tex2d(v, 258, 258, DXGI_FORMAT_B8G8R8A8_UNORM, 0, D3D11_USAGE_STAGING, 1, 1, nullptr, 0, 1,
                        D3D11_CPU_ACCESS_WRITE | D3D11_CPU_ACCESS_READ);
        UINT one = 0xff808080u;
        D3D11_SUBRESOURCE_DATA oi = {&one, 4, 0};
        auto px = tex2d(v, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_IMMUTABLE, 1, 1,
                        &oi);
        if (g_fatal)
            return;
        auto art = rtv(v, atlas.Get());
        clear(v, art.Get(), 0, 0, 0, 0);
        v.c->CopySubresourceRegion(atlas.Get(), 0, 0, 0, 0, px.Get(), 0, nullptr);
        D3D11_MAPPED_SUBRESOURCE m;
        HR(v.c->Map(st.Get(), 0, D3D11_MAP_WRITE, 0, &m));
        auto d = pattern(DXGI_FORMAT_B8G8R8A8_UNORM, 258, 258, 258 * 4, 6000 + pass);
        for (int y = 0; y < 258; y++)
            memcpy((BYTE *)m.pData + y * m.RowPitch, &d[y * 258 * 4], 258 * 4);
        v.c->Unmap(st.Get(), 0);
        v.c->CopySubresourceRegion(atlas.Get(), 0, 0, 1, 0, st.Get(), 0, nullptr);
        D3D11_BOX b9 = {0, 0, 0, 9, 9, 1};
        for (int i = 0; i < 6; i++)
            v.c->CopySubresourceRegion(atlas.Get(), 0, 258 + 9 * i, 1, 0, st.Get(), 0, &b9);
        v.c->Flush();
        D3D11_BOX rb = {0, 0, 0, 320, 260, 1};
        ComPtr<ID3D11Texture2D> part;
        if (pass == 0) {
            part = tex2d(v, 320, 260, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
            if (!part)
                return;
            v.c->CopySubresourceRegion(part.Get(), 0, 0, 0, 0, atlas.Get(), 0, &rb);
            out("xaml_atlas_read_by_writer", readback(v, part.Get()));
            continue;
        }
        ComPtr<IDXGIResource> dr;
        HR(atlas.As(&dr));
        HANDLE h;
        HR(dr->GetSharedHandle(&h));
        D3D_FEATURE_LEVEL fl = v.d->GetFeatureLevel();
        ComPtr<ID3D11Device> d2;
        ComPtr<ID3D11DeviceContext> c2;
        DXGI_ADAPTER_DESC ad;
        v.adapter->GetDesc(&ad);
        bool warp = wcsstr(ad.Description, L"Basic Render") != nullptr;
        HR(D3D11CreateDevice(warp ? nullptr : v.adapter.Get(), warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN,
                             nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &d2, nullptr, &c2));
        ComPtr<ID3D11Texture2D> o;
        HR(d2->OpenSharedResource(h, IID_PPV_ARGS(&o)));
        Dev v2;
        v2.name = "second";
        v2.d = d2, v2.c = c2;
        if (!make_shaders(v2))
            return;
        // Sampled by the second device into its own target, as DWM composes.
        auto osv = srv(v2, o.Get());
        Target T(v2, DXGI_FORMAT_B8G8R8A8_UNORM, 320, 260);
        Quad q;
        q.x1 = 320, q.y1 = 260, q.u1 = 320.f / 1024, q.v1 = 260.f / 1024;
        draw(v2, T.rt.Get(), 320, 260, q, v2.ps_tex.Get(), osv.Get(), v2.s_point.Get());
        out("xaml_atlas_sampled_by_second_device", readback(v2, T.t.Get()));
    }
}

// A 512 KiB Buffer<uint> (R32_UINT, 131072 elements), filled with
// initial data and then UpdateSubresource boxes at high offsets, read
// in 256x256 windows starting at element 0, 60000, 65536 and 131072-65536.
static void c_big_buffer(Dev &v)
{
    const UINT n = 131072;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = n * 4;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<UINT> d(n);
    g_seed = 77;
    for (auto &e : d)
        e = rnd() | 0xff000000u;
    D3D11_SUBRESOURCE_DATA init = {d.data(), 0, 0};
    ComPtr<ID3D11Buffer> b;
    HR(v.d->CreateBuffer(&bd, &init, &b));
    for (int i = 0; i < 4; i++) {
        UINT at = 70000 + i * 13001, len = 3000;
        std::vector<UINT> u(len);
        for (auto &e : u)
            e = rnd();
        D3D11_BOX bx = {at * 4, 0, 0, (at + len) * 4, 1, 1};
        v.c->UpdateSubresource(b.Get(), 0, &bx, u.data(), 0, 0);
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_UINT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0, sd.Buffer.NumElements = n;
    ComPtr<ID3D11ShaderResourceView> sv;
    HR(v.d->CreateShaderResourceView(b.Get(), &sd, &sv));
    UINT starts[] = {0, 60000, 65536, n - 65536};
    for (int i = 0; i < 4; i++) {
        Target T(v);
        Quad q;
        q.lod = (float)starts[i];
        draw(v, T.rt.Get(), W, H, q, v.ps_bigbuf.Get(), sv.Get(), nullptr, nullptr, nullptr, 3);
        char name[64];
        snprintf(name, sizeof(name), "big_buffer_from_%u", starts[i]);
        out(name, readback(v, T.t.Get()));
    }
}

// Instanced draws with a nonzero start instance, as Direct2D draws large
// glyphs: instance data appended behind earlier draws' in one buffer.
static void c_start_instance(Dev &v)
{
    struct Inst { float r[4]; UINT c; };
    // Data for 64 rectangles at instances 0..63, and again at 4000..4063
    // (offsets past 64 KiB, as Direct2D's ring buffer reaches).
    std::vector<Inst> in(4064);
    for (int i = 0; i < 4064; i++) {
        int k = i % 64;
        float x = (k % 8) / 4.f - 1, y = 1 - (k / 8) / 4.f;
        if (i >= 64 && i < 4000) {
            in[i] = {{0, 0, 0, 0}, 0};
            continue;
        }
        in[i] = {{x + 0.02f, y - 0.02f, x + 0.22f, y - 0.22f},
                 0xff000000u | (k * 37 & 0xff) | (k * 59 & 0xff) << 8 | (255 - k * 3) << 16};
    }
    float corners[8] = {0, 0, 1, 0, 0, 1, 1, 1};
    USHORT idx[6] = {0, 1, 2, 1, 3, 2};
    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_DEFAULT;
    ComPtr<ID3D11Buffer> vb0, vb1, ib;
    D3D11_SUBRESOURCE_DATA d0 = {corners, 0, 0}, d1 = {in.data(), 0, 0}, di = {idx, 0, 0};
    bd.ByteWidth = sizeof(corners), bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    HR(v.d->CreateBuffer(&bd, &d0, &vb0));
    bd.ByteWidth = (UINT)(in.size() * sizeof(Inst));
    HR(v.d->CreateBuffer(&bd, &d1, &vb1));
    bd.ByteWidth = sizeof(idx), bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    HR(v.d->CreateBuffer(&bd, &di, &ib));
    for (int mode = 0; mode < 4; mode++) {
        UINT base = mode >= 2 ? 4000 : 0;
        Target T(v);
        ID3D11Buffer *vbs[2] = {vb0.Get(), vb1.Get()};
        UINT strides[2] = {8, sizeof(Inst)}, offs[2] = {0, 0};
        v.c->IASetVertexBuffers(0, 2, vbs, strides, offs);
        v.c->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        v.c->IASetInputLayout(v.il_inst.Get());
        v.c->IASetPrimitiveTopology((mode & 1) ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        v.c->VSSetShader(v.vs_inst.Get(), nullptr, 0);
        v.c->PSSetShader(v.ps_vcol.Get(), nullptr, 0);
        v.c->OMSetRenderTargets(1, T.rt.GetAddressOf(), nullptr);
        D3D11_VIEWPORT vp = {0, 0, W, H, 0, 1};
        v.c->RSSetViewports(1, &vp);
        v.c->RSSetState(v.rs.Get());
        v.c->OMSetBlendState(v.b_none.Get(), nullptr, 0xffffffff);
        v.c->OMSetDepthStencilState(v.ds_off.Get(), 0);
        // Instances 0..9, then 10..25 from start 10, then 40..63 from 40.
        if (!(mode & 1)) {
            v.c->DrawIndexedInstanced(6, 10, 0, 0, base + 0);
            v.c->DrawIndexedInstanced(6, 16, 0, 0, base + 10);
            v.c->DrawIndexedInstanced(6, 24, 0, 0, base + 40);
        } else {
            v.c->DrawInstanced(4, 10, 0, base + 0);
            v.c->DrawInstanced(4, 16, 0, base + 10);
            v.c->DrawInstanced(4, 24, 0, base + 40);
        }
        static const char *names[] = {"start_instance_indexed", "start_instance_draw", "start_instance_indexed_past_64k",
                                      "start_instance_draw_past_64k"};
        out(names[mode], readback(v, T.t.Get()));
    }
}

struct Case {
    const char *name;
    void (*fn)(Dev &);
};

static const Case kCases[] = {
    {"start_instance", c_start_instance},
    {"big_buffer", c_big_buffer},
    {"xaml_atlas", c_xaml_atlas},
    {"clear", c_clear},
    {"clearview", c_clearview},
    {"init", c_formats},
    {"update", c_update},
    {"update_between_draws", c_update_between_draws},
    {"map_discard", c_map_discard},
    {"map_buffers", c_map_buffers},
    {"copy", c_copy},
    {"genmips", c_genmips},
    {"mips", c_mips},
    {"array", c_array},
    {"atlas", c_atlas},
    {"blend", c_blend},
    {"mask", c_mask},
    {"scissor", c_scissor},
    {"rtt", c_rtt},
    {"shared", c_shared},
    {"msaa", c_msaa},
    {"depth_stencil", c_depth_stencil},
    {"rgba16f", c_rgba16f},
    {"staging", c_staging_upload},
    {"buffer_srv", c_buffer_srv},
    {"recycle", c_recycle},
    {"large", c_large},
    {"dwm_batch", c_dwm_batch},
};

// ---------------------------------------------------------------------------

static void save_bmp(const std::string &path, const Img &im)
{
    if (!im.w)
        return;
    FILE *f = fopen(path.c_str(), "wb");
    if (!f)
        return;
    BITMAPFILEHEADER fh = {};
    BITMAPINFOHEADER ih = {};
    ih.biSize = sizeof(ih), ih.biWidth = im.w, ih.biHeight = -im.h, ih.biPlanes = 1, ih.biBitCount = 32;
    fh.bfType = 0x4d42, fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + im.w * im.h * 4;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    // RGBA in memory to BMP's BGRA.
    for (UINT p : im.px) {
        UINT q = (p & 0xff00ff00u) | (p & 0xff) << 16 | (p >> 16 & 0xff);
        fwrite(&q, 4, 1, f);
    }
    fclose(f);
}

static int compare(const Result &a, const Result &b, const std::string &dir, int iter)
{
    if (!a.img.w || !b.img.w) {
        printf("skip %s (not on %s)\n", a.name.c_str(), a.img.w ? "warp" : "hw");
        return 0;
    }
    if (a.img.w != b.img.w || a.img.h != b.img.h) {
        printf("FAIL %s: size %dx%d on hw, %dx%d on warp\n", a.name.c_str(), a.img.w, a.img.h, b.img.w, b.img.h);
        return 1;
    }
    int bad = 0, maxd = 0, fx = -1, fy = -1, x0 = a.img.w, y0 = a.img.h, x1 = -1, y1 = -1;
    Img diff;
    diff.w = a.img.w, diff.h = a.img.h;
    diff.px.assign(a.img.px.size(), 0xff000000u);
    for (int y = 0; y < a.img.h; y++)
        for (int x = 0; x < a.img.w; x++) {
            UINT p = a.img.px[y * a.img.w + x], q = b.img.px[y * a.img.w + x];
            int d = 0;
            for (int c = 0; c < 4; c++)
                d = max(d, abs((int)(p >> (8 * c) & 0xff) - (int)(q >> (8 * c) & 0xff)));
            if (d > a.tol) {
                if (!bad)
                    fx = x, fy = y;
                bad++;
                x0 = min(x0, x), y0 = min(y0, y), x1 = max(x1, x), y1 = max(y1, y);
                diff.px[y * a.img.w + x] = 0xffffffffu;
            }
            maxd = max(maxd, d);
        }
    if (!bad) {
        printf("PASS %s (max diff %d)\n", a.name.c_str(), maxd);
        return 0;
    }
    printf("FAIL %s: %d of %d px differ by more than %d (max %d), first at %d,%d hw 0x%08x warp 0x%08x, "
           "in %d,%d..%d,%d\n",
           a.name.c_str(), bad, a.img.w * a.img.h, a.tol, maxd, fx, fy, a.img.px[fy * a.img.w + fx],
           b.img.px[fy * a.img.w + fx], x0, y0, x1, y1);
    std::string base = dir + "\\" + a.name + (iter ? "-" + std::to_string(iter) : "");
    save_bmp(base + "-hw.bmp", a.img);
    save_bmp(base + "-warp.bmp", b.img);
    save_bmp(base + "-diff.bmp", diff);
    return 1;
}

int main(int argc, char **argv)
{
    const char *filter = nullptr, *match = "Mali";
    std::string dir = "d3d11diff-out";
    int iters = 1;
    bool bothwarp = false;
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc)
            dir = argv[++i];
        else if (!strcmp(argv[i], "-n") && i + 1 < argc)
            iters = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-a") && i + 1 < argc)
            match = argv[++i];
        else if (!strcmp(argv[i], "-b"))
            bothwarp = true;
        else
            filter = argv[i];
    }
    CreateDirectoryA(dir.c_str(), nullptr);
    Dev hw, warp;
    hw.name = "hw", warp.name = "warp";
    if (!make_dev(hw, bothwarp, match) || !make_dev(warp, true, match))
        return 100;
    g_clearview = hw.clearview && warp.clearview;
    printf("ClearView offered: hw %d, warp %d\n", hw.clearview, warp.clearview);
    int failed = 0, run = 0;
    for (auto &c : kCases) {
        if (filter && !strstr(c.name, filter))
            continue;
        for (int it = 0; it < iters; it++) {
            std::vector<Result> rh, rw;
            g_fatal = false;
            g_out = &rh;
            c.fn(hw);
            hw.c->Flush();
            if (g_fatal) {
                printf("FAIL %s: hw: %s\n", c.name, g_err);
                failed++;
                continue;
            }
            g_out = &rw;
            c.fn(warp);
            if (g_fatal) {
                printf("ERROR %s: warp: %s\n", c.name, g_err);
                continue;
            }
            if (rh.size() != rw.size()) {
                printf("FAIL %s: %zu images on hw, %zu on warp\n", c.name, rh.size(), rw.size());
                failed++;
                continue;
            }
            int f = 0;
            for (size_t i = 0; i < rh.size(); i++)
                f += compare(rh[i], rw[i], dir, it);
            failed += f;
            run += (int)rh.size();
        }
        if (hw.d->GetDeviceRemovedReason() != S_OK) {
            printf("hw device removed: 0x%08lx\n", (unsigned long)hw.d->GetDeviceRemovedReason());
            return 100;
        }
    }
    printf("done: %d of %d images differ\n", failed, run);
    return failed > 99 ? 99 : failed;
}
