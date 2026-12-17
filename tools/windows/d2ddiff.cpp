// SPDX-License-Identifier: GPL-2.0
//
// d2ddiff: Direct2D scenes drawn on the Mali and on WARP, compared pixel by
// pixel. Large glyphs and shapes take Direct2D's geometry path (tessellated
// outlines), small glyphs its glyph atlas; both are here.
//
//   d2ddiff.exe [filter] [-o dir] [-n iterations] [-b (WARP against WARP)]
//
// Each case draws into a 512x512 BGRA8 target cleared to dark blue. A case
// fails when more than 0.5% of its pixels differ by more than 24 in a
// channel (rasterization rules differ a little between devices) or any
// pixel differs by more than 200. Failing cases leave <case>-hw.bmp,
// -warp.bmp and -diff.bmp in the output directory (default
// .\d2ddiff-out). Exit code: the number of failing cases; 100 on a setup
// error.
//
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d2d1_1.h>
#include <d2d1effects.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dxguid.lib")

using Microsoft::WRL::ComPtr;

#define W 512
#define H 512

struct Dev {
    const char *name;
    ComPtr<ID3D11Device> d;
    ComPtr<ID3D11DeviceContext> c;
    ComPtr<ID2D1Device> d2;
    ComPtr<ID2D1DeviceContext> dc;
};

static ComPtr<ID2D1Factory1> g_f;
static ComPtr<IDWriteFactory> g_dw;

static bool make_dev(Dev &v, bool warp)
{
    D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0}, got;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr;
    if (warp) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, fls, 2, D3D11_SDK_VERSION, &v.d, &got,
                               &v.c);
    } else {
        ComPtr<IDXGIFactory1> fac;
        ComPtr<IDXGIAdapter1> a, pick;
        CreateDXGIFactory1(IID_PPV_ARGS(&fac));
        for (UINT i = 0; fac && fac->EnumAdapters1(i, &a) == S_OK; i++) {
            DXGI_ADAPTER_DESC1 d;
            a->GetDesc1(&d);
            if (!pick && wcsstr(d.Description, L"Mali"))
                pick = a;
            a.Reset();
        }
        if (!pick) {
            printf("no adapter named Mali\n");
            return false;
        }
        hr = D3D11CreateDevice(pick.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, fls, 2, D3D11_SDK_VERSION, &v.d,
                               &got, &v.c);
    }
    if (FAILED(hr)) {
        printf("D3D11CreateDevice(%s): 0x%08lx\n", v.name, (unsigned long)hr);
        return false;
    }
    ComPtr<IDXGIDevice> dd;
    v.d.As(&dd);
    if (FAILED(g_f->CreateDevice(dd.Get(), &v.d2)) ||
        FAILED(v.d2->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &v.dc))) {
        printf("D2D device on %s failed\n", v.name);
        return false;
    }
    ComPtr<IDXGIAdapter> ad;
    dd->GetAdapter(&ad);
    DXGI_ADAPTER_DESC desc;
    ad->GetDesc(&desc);
    printf("%s: %ls, feature level 0x%x\n", v.name, desc.Description, got);
    return true;
}

struct Img {
    int w = 0, h = 0;
    std::vector<UINT> px; // BGRA as read
};

// The case draws between BeginDraw and EndDraw on dc.
typedef void (*DrawFn)(ID2D1DeviceContext *dc);

static Img render(Dev &v, DrawFn fn)
{
    Img im;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W, td.Height = H, td.MipLevels = 1, td.ArraySize = 1, td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1, td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> t;
    if (FAILED(v.d->CreateTexture2D(&td, nullptr, &t)))
        return im;
    ComPtr<IDXGISurface> s;
    t.As(&s);
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    ComPtr<ID2D1Bitmap1> bmp;
    if (FAILED(v.dc->CreateBitmapFromDxgiSurface(s.Get(), &bp, &bmp)))
        return im;
    v.dc->SetTarget(bmp.Get());
    v.dc->SetDpi(96, 96);
    v.dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    v.dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    v.dc->BeginDraw();
    v.dc->Clear(D2D1::ColorF(0.05f, 0.1f, 0.4f, 1));
    fn(v.dc.Get());
    HRESULT hr = v.dc->EndDraw();
    v.dc->SetTarget(nullptr);
    if (FAILED(hr)) {
        printf("EndDraw on %s: 0x%08lx\n", v.name, (unsigned long)hr);
        return im;
    }
    td.Usage = D3D11_USAGE_STAGING, td.BindFlags = 0, td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> st;
    v.d->CreateTexture2D(&td, nullptr, &st);
    v.c->CopyResource(st.Get(), t.Get());
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(v.c->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return im;
    im.w = W, im.h = H;
    im.px.resize(W * H);
    for (int y = 0; y < H; y++)
        memcpy(&im.px[y * W], (BYTE *)m.pData + y * m.RowPitch, W * 4);
    v.c->Unmap(st.Get(), 0);
    return im;
}

// ---------------------------------------------------------------------------

static ComPtr<ID2D1SolidColorBrush> brush(ID2D1DeviceContext *dc, float r, float g, float b, float a = 1)
{
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(D2D1::ColorF(r, g, b, a), &br);
    return br;
}

static void text(ID2D1DeviceContext *dc, const wchar_t *family, float size, const wchar_t *s, float x, float y)
{
    ComPtr<IDWriteTextFormat> tf;
    if (FAILED(g_dw->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &tf)))
        return;
    auto br = brush(dc, 1, 1, 1);
    dc->DrawText(s, (UINT32)wcslen(s), tf.Get(), D2D1::RectF(x, y, W, H), br.Get());
}

static void d_text12(ID2D1DeviceContext *dc) { text(dc, L"Segoe UI", 12, L"Thursday, 17 December 5:14", 10, 10); }
static void d_text48(ID2D1DeviceContext *dc) { text(dc, L"Segoe UI", 48, L"5:14 Ag", 10, 10); }
static void d_text120(ID2D1DeviceContext *dc) { text(dc, L"Segoe UI", 120, L"5:14", 10, 10); }
static void d_text200(ID2D1DeviceContext *dc) { text(dc, L"Segoe UI", 200, L"28", 10, 10); }
static void d_icon(ID2D1DeviceContext *dc)
{
    text(dc, L"Segoe Fluent Icons", 100, L"\xE77B", 40, 40);
    text(dc, L"Segoe MDL2 Assets", 100, L"\xE77B", 260, 40);
}
static void d_text120_aliased(ID2D1DeviceContext *dc)
{
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_ALIASED);
    text(dc, L"Segoe UI", 120, L"5:14", 10, 10);
}
static void d_text120_cleartype(ID2D1DeviceContext *dc)
{
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    text(dc, L"Segoe UI", 120, L"5:14", 10, 10);
}
// Many sizes in one image, to find the threshold.
static void d_text_ladder(ID2D1DeviceContext *dc)
{
    float y = 0;
    for (float s = 16; s <= 112; s += 16) {
        text(dc, L"Segoe UI", s, L"8:", 10, y);
        y += s * 0.9f;
        if (y > H)
            break;
    }
}

static ComPtr<ID2D1PathGeometry> star(float cx, float cy, float r)
{
    ComPtr<ID2D1PathGeometry> g;
    g_f->CreatePathGeometry(&g);
    ComPtr<ID2D1GeometrySink> s;
    g->Open(&s);
    s->BeginFigure(D2D1::Point2F(cx + r, cy), D2D1_FIGURE_BEGIN_FILLED);
    for (int i = 1; i < 10; i++) {
        float a = i * 3.14159265f / 5, rr = (i & 1) ? r * 0.45f : r;
        s->AddBezier(D2D1::BezierSegment(D2D1::Point2F(cx + rr * cosf(a - 0.2f), cy + rr * sinf(a - 0.2f)),
                                         D2D1::Point2F(cx + rr * cosf(a - 0.1f), cy + rr * sinf(a - 0.1f)),
                                         D2D1::Point2F(cx + rr * cosf(a), cy + rr * sinf(a))));
    }
    s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->Close();
    return g;
}

static void d_path_fill(ID2D1DeviceContext *dc)
{
    auto g = star(256, 256, 200);
    dc->FillGeometry(g.Get(), brush(dc, 1, 0.8f, 0.2f).Get());
}
static void d_path_stroke(ID2D1DeviceContext *dc)
{
    auto g = star(256, 256, 200);
    dc->DrawGeometry(g.Get(), brush(dc, 0.2f, 1, 0.4f).Get(), 9);
}
static void d_path_fill_aliased(ID2D1DeviceContext *dc)
{
    dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    auto g = star(256, 256, 200);
    dc->FillGeometry(g.Get(), brush(dc, 1, 0.8f, 0.2f).Get());
}
static void d_rounded(ID2D1DeviceContext *dc)
{
    D2D1_ROUNDED_RECT rr = {D2D1::RectF(40, 40, 470, 200), 24, 24};
    dc->FillRoundedRectangle(rr, brush(dc, 1, 1, 1, 0.6f).Get());
    D2D1_ROUNDED_RECT r2 = {D2D1::RectF(60, 260, 450, 460), 8, 8};
    dc->DrawRoundedRectangle(r2, brush(dc, 1, 0.3f, 0.3f).Get(), 3);
}
static void d_ellipse(ID2D1DeviceContext *dc)
{
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(256, 200), 96, 96), brush(dc, 1, 1, 1, 0.3f).Get());
    dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(256, 200), 96, 96), brush(dc, 1, 1, 1).Get(), 1.5f);
}
static void d_gradient(ID2D1DeviceContext *dc)
{
    D2D1_GRADIENT_STOP st[3] = {{0, D2D1::ColorF(1, 0, 0, 1)}, {0.5f, D2D1::ColorF(0, 1, 0, 0.5f)},
                                {1, D2D1::ColorF(0, 0, 1, 1)}};
    ComPtr<ID2D1GradientStopCollection> c;
    dc->CreateGradientStopCollection(st, 3, &c);
    ComPtr<ID2D1LinearGradientBrush> b;
    dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(512, 512)),
                                  c.Get(), &b);
    auto g = star(256, 256, 220);
    dc->FillGeometry(g.Get(), b.Get());
}
static void d_layer(ID2D1DeviceContext *dc)
{
    auto g = star(256, 256, 220);
    dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), g.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                         D2D1::IdentityMatrix(), 0.7f),
                  nullptr);
    dc->FillRectangle(D2D1::RectF(0, 0, 512, 256), brush(dc, 1, 0.5f, 0).Get());
    dc->FillRectangle(D2D1::RectF(0, 256, 512, 512), brush(dc, 0, 0.8f, 1).Get());
    text(dc, L"Segoe UI", 120, L"5:14", 40, 150);
    dc->PopLayer();
}
static void d_opacity_mask(ID2D1DeviceContext *dc)
{
    // A mask bitmap drawn with D2D itself: a white star on transparent.
    ComPtr<ID2D1Bitmap1> m;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(W, H), nullptr, 0, &bp, &m)))
        return;
    ComPtr<ID2D1Image> was;
    dc->GetTarget(&was);
    dc->SetTarget(m.Get());
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));
    dc->FillGeometry(star(256, 256, 220).Get(), brush(dc, 1, 1, 1).Get());
    dc->SetTarget(was.Get());
    auto fill = brush(dc, 1, 0.2f, 0.6f);
    dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    dc->FillOpacityMask(m.Get(), fill.Get(), D2D1_OPACITY_MASK_CONTENT_GRAPHICS);
}
static void d_bitmap_in_ellipse(ID2D1DeviceContext *dc)
{
    // As the avatar: a bitmap through an ellipse geometry.
    std::vector<UINT> px(128 * 128);
    for (int y = 0; y < 128; y++)
        for (int x = 0; x < 128; x++)
            px[y * 128 + x] = 0xff000000u | ((x * 2) << 16) | ((y * 2) << 8) | 0x80;
    ComPtr<ID2D1Bitmap1> b;
    D2D1_BITMAP_PROPERTIES1 bp =
        D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(128, 128), px.data(), 512, &bp, &b)))
        return;
    ComPtr<ID2D1BitmapBrush1> bb;
    dc->CreateBitmapBrush(b.Get(), &bb);
    bb->SetTransform(D2D1::Matrix3x2F::Scale(1.5f, 1.5f) * D2D1::Matrix3x2F::Translation(160, 104));
    ComPtr<ID2D1EllipseGeometry> e;
    g_f->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(256, 200), 96, 96), &e);
    dc->FillGeometry(e.Get(), bb.Get());
}

static ComPtr<ID2D1Bitmap1> photo(ID2D1DeviceContext *dc, int w, int h)
{
    std::vector<UINT> px(w * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            px[y * w + x] = 0xff000000u | (((x * 7) ^ (y * 3)) & 0xff) << 16 | ((x * y / 5) & 0xff) << 8 |
                            ((x + 2 * y) & 0xff);
    ComPtr<ID2D1Bitmap1> b;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    dc->CreateBitmap(D2D1::SizeU(w, h), px.data(), w * 4, &bp, &b);
    return b;
}
static void d_blur(ID2D1DeviceContext *dc)
{
    auto b = photo(dc, 256, 256);
    ComPtr<ID2D1Effect> e;
    if (FAILED(dc->CreateEffect(CLSID_D2D1GaussianBlur, &e)))
        return;
    e->SetInput(0, b.Get());
    e->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 12.0f);
    e->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
    dc->DrawImage(e.Get(), D2D1::Point2F(128, 128));
}
static void d_layer_mask_opacity(ID2D1DeviceContext *dc)
{
    auto b = photo(dc, 512, 512);
    dc->DrawBitmap(b.Get());
    ComPtr<ID2D1EllipseGeometry> e;
    g_f->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(256, 256), 200, 120), &e);
    dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), e.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                         D2D1::IdentityMatrix(), 0.5f),
                  nullptr);
    dc->FillRectangle(D2D1::RectF(0, 0, 512, 512), brush(dc, 1, 1, 1, 0.8f).Get());
    dc->FillRoundedRectangle({D2D1::RectF(100, 200, 400, 300), 12, 12}, brush(dc, 0.1f, 0.4f, 1).Get());
    dc->PopLayer();
}
static void d_axis_clip(ID2D1DeviceContext *dc)
{
    auto b = photo(dc, 512, 512);
    dc->PushAxisAlignedClip(D2D1::RectF(30.5f, 40.25f, 300.75f, 410), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    dc->DrawBitmap(b.Get());
    dc->PopAxisAlignedClip();
    dc->PushAxisAlignedClip(D2D1::RectF(320, 60, 500, 300), D2D1_ANTIALIAS_MODE_ALIASED);
    dc->FillRectangle(D2D1::RectF(0, 0, 512, 512), brush(dc, 1, 0.5f, 0.2f, 0.7f).Get());
    dc->PopAxisAlignedClip();
}
static void d_bitmap_interp(ID2D1DeviceContext *dc)
{
    auto b = photo(dc, 64, 64);
    D2D1_INTERPOLATION_MODE m[] = {D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_INTERPOLATION_MODE_LINEAR,
                                   D2D1_INTERPOLATION_MODE_CUBIC, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC};
    for (int i = 0; i < 4; i++) {
        float x = (i % 2) * 256.f, y = (i / 2) * 256.f;
        dc->DrawBitmap(b.Get(), D2D1::RectF(x + 8, y + 8, x + 248, y + 248), 0.9f, m[i]);
    }
}
static void d_bitmap_brush_extend(ID2D1DeviceContext *dc)
{
    auto b = photo(dc, 48, 48);
    D2D1_EXTEND_MODE e[] = {D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_MIRROR};
    for (int i = 0; i < 3; i++) {
        ComPtr<ID2D1BitmapBrush1> bb;
        dc->CreateBitmapBrush(b.Get(), D2D1::BitmapBrushProperties1(e[i], e[i]), &bb);
        bb->SetTransform(D2D1::Matrix3x2F::Translation(20.f + i * 160, 20));
        dc->FillRectangle(D2D1::RectF(i * 170.f, 0, i * 170.f + 160, 512), bb.Get());
    }
}
static void d_premul_over(ID2D1DeviceContext *dc)
{
    auto b = photo(dc, 512, 512);
    dc->DrawBitmap(b.Get());
    // A translucent premultiplied bitmap composited over it.
    std::vector<UINT> px(256 * 256);
    for (int y = 0; y < 256; y++)
        for (int x = 0; x < 256; x++) {
            UINT a = (x + y) / 2, c = a * 200 / 255;
            px[y * 256 + x] = a << 24 | c << 16 | (c / 2) << 8 | (c / 3);
        }
    ComPtr<ID2D1Bitmap1> o;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    dc->CreateBitmap(D2D1::SizeU(256, 256), px.data(), 1024, &bp, &o);
    dc->DrawBitmap(o.Get(), D2D1::RectF(100, 100, 356, 356));
    dc->DrawBitmap(o.Get(), D2D1::RectF(200, 150, 456, 406), 0.6f);
}

struct Case {
    const char *name;
    DrawFn fn;
};
static const Case kCases[] = {
    {"text12", d_text12},
    {"text48", d_text48},
    {"text120", d_text120},
    {"text200", d_text200},
    {"text_ladder", d_text_ladder},
    {"text120_aliased", d_text120_aliased},
    {"text120_cleartype", d_text120_cleartype},
    {"icon_person_100", d_icon},
    {"path_fill", d_path_fill},
    {"path_stroke", d_path_stroke},
    {"path_fill_aliased", d_path_fill_aliased},
    {"rounded_rect", d_rounded},
    {"ellipse", d_ellipse},
    {"gradient", d_gradient},
    {"layer", d_layer},
    {"opacity_mask", d_opacity_mask},
    {"bitmap_in_ellipse", d_bitmap_in_ellipse},
    {"blur", d_blur},
    {"layer_mask_opacity", d_layer_mask_opacity},
    {"axis_clip", d_axis_clip},
    {"bitmap_interp", d_bitmap_interp},
    {"bitmap_brush_extend", d_bitmap_brush_extend},
    {"premul_over", d_premul_over},
};

static void save_bmp(const std::string &path, const Img &im)
{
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
    fwrite(im.px.data(), 4, im.px.size(), f);
    fclose(f);
}

static int compare(const char *name, const Img &a, const Img &b, const std::string &dir)
{
    if (!a.w || !b.w) {
        printf("FAIL %s: nothing drawn on %s\n", name, a.w ? "warp" : "hw");
        return 1;
    }
    int bad = 0, maxd = 0, huge = 0, x0 = W, y0 = H, x1 = -1, y1 = -1, lit_hw = 0, lit_warp = 0;
    UINT bg = b.px[0];
    Img diff;
    diff.w = W, diff.h = H;
    diff.px.assign(W * H, 0xff000000u);
    for (int i = 0; i < W * H; i++) {
        UINT p = a.px[i], q = b.px[i];
        lit_hw += p != bg;
        lit_warp += q != bg;
        int d = 0;
        for (int c = 0; c < 4; c++)
            d = max(d, abs((int)(p >> (8 * c) & 0xff) - (int)(q >> (8 * c) & 0xff)));
        maxd = max(maxd, d);
        if (d > 24) {
            bad++;
            huge += d > 200;
            int x = i % W, y = i / W;
            x0 = min(x0, x), y0 = min(y0, y), x1 = max(x1, x), y1 = max(y1, y);
            diff.px[i] = 0xffffffffu;
        }
    }
    bool fail = bad > W * H / 200 || huge > 0;
    printf("%s %s: %d px differ by more than 24 (%d by more than 200, max %d) in %d,%d..%d,%d; "
           "pixels not background: hw %d, warp %d\n",
           fail ? "FAIL" : "PASS", name, bad, huge, maxd, x0, y0, x1, y1, lit_hw, lit_warp);
    if (fail) {
        std::string base = dir + "\\" + name;
        save_bmp(base + "-hw.bmp", a);
        save_bmp(base + "-warp.bmp", b);
        save_bmp(base + "-diff.bmp", diff);
    }
    return fail;
}

int main(int argc, char **argv)
{
    const char *filter = nullptr, *list = nullptr;
    std::string dir = "d2ddiff-out";
    int iters = 1;
    bool bothwarp = false;
    setvbuf(stdout, nullptr, _IONBF, 0);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc)
            dir = argv[++i];
        else if (!strcmp(argv[i], "-n") && i + 1 < argc)
            iters = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-b"))
            bothwarp = true;
        else if (!strcmp(argv[i], "-k") && i + 1 < argc)
            list = argv[++i];
        else
            filter = argv[i];
    }
    CreateDirectoryA(dir.c_str(), nullptr);
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr, &g_f)) ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), &g_dw))) {
        printf("D2D or DirectWrite factory failed\n");
        return 100;
    }
    Dev hw, warp;
    hw.name = "hw", warp.name = "warp";
    if (!make_dev(hw, bothwarp) || !make_dev(warp, true))
        return 100;
    int failed = 0, run = 0;
    // -k a,b,c: exactly these cases, in this order.
    std::vector<const Case *> order;
    if (list) {
        std::string l = list;
        size_t p = 0;
        while (p <= l.size()) {
            size_t q = l.find(',', p);
            std::string n = l.substr(p, q == std::string::npos ? std::string::npos : q - p);
            for (auto &c : kCases)
                if (n == c.name)
                    order.push_back(&c);
            if (q == std::string::npos)
                break;
            p = q + 1;
        }
    } else {
        for (auto &c : kCases)
            if (!filter || strstr(c.name, filter))
                order.push_back(&c);
    }
    for (const Case *cp : order) {
        const Case &c = *cp;
        for (int it = 0; it < iters; it++) {
            Img a = render(hw, c.fn), b = render(warp, c.fn);
            failed += compare(c.name, a, b, dir);
            run++;
        }
        if (hw.d->GetDeviceRemovedReason() != S_OK) {
            printf("hw device removed: 0x%08lx\n", (unsigned long)hw.d->GetDeviceRemovedReason());
            return 100;
        }
    }
    printf("done: %d of %d cases differ\n", failed, run);
    return failed > 99 ? 99 : failed;
}
