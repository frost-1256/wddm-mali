/*
 * minprectest - shaders with minimum precision (min16float) through the
 * D3D11.1 interface.
 *
 *   minprectest <umd.dll | hw>
 *
 * A driver with the D3D11.1 DDI gets min16float shaders with extended
 * operand tokens on destination operands and declarations as well (the
 * precision in D3D11_SB_EXTENDED_OPERAND_MODIFIER). The UMD's parser read
 * such a token as the operand's index: dcl_output o0 became output 0x8001,
 * written far outside the translator's table. On the TaishanPi 4M that
 * crashed explorer, ShellHost and TabTip with UmdVideo 3, which gives every
 * process the D3D11.1 interface (Mesa patch 0104).
 *
 * Creates a device at 10_1 or 10_0, compiles a vertex and a pixel shader
 * that use min16float throughout (the disassembly is printed: the min16f
 * markers show the extended tokens are there), draws one triangle into a
 * 4x4 target and compares a pixel. Exit 0 on a match, 1 otherwise, 3 when
 * the compiler made no minimum precision shader (nothing tested).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxgi.lib")

static const char kHlsl[] =
   "struct V { float4 pos : SV_Position; min16float4 c : COLOR0; };\n"
   "cbuffer K : register(b0) { float4 k; };\n"
   "V vs(uint id : SV_VertexID) {\n"
   "   V o;\n"
   "   float2 p = float2((id << 1) & 2, id & 2);\n"
   "   o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
   "   min16float4 c = (min16float4)k;\n"
   "   o.c = c * (min16float)0.5 + min16float4(0.125, 0.25, 0.375, 0.5);\n"
   "   return o;\n"
   "}\n"
   "min16float4 ps(V i) : SV_Target {\n"
   "   min16float4 t = i.c;\n"
   "   t.xy = t.yx;\n"
   "   return saturate(t);\n"
   "}\n";

#define CHECK(hr, what)                                                       \
   do {                                                                       \
      if (FAILED(hr)) {                                                       \
         printf("FAIL %s: hr=0x%08lx\n", what, (unsigned long)(hr));          \
         return 1;                                                            \
      }                                                                       \
   } while (0)

static int g_minprec;

static ID3DBlob *
compile(const char *entry, const char *target)
{
   ID3DBlob *code = NULL, *err = NULL, *dis = NULL;
   HRESULT hr = D3DCompile(kHlsl, sizeof kHlsl - 1, entry, NULL, NULL, entry, target, 0, 0, &code, &err);
   if (FAILED(hr)) {
      printf("FAIL compile %s %s: %s\n", entry, target, err ? (const char *)err->GetBufferPointer() : "?");
      return NULL;
   }
   if (SUCCEEDED(D3DDisassemble(code->GetBufferPointer(), code->GetBufferSize(), 0, NULL, &dis))) {
      const char *t = (const char *)dis->GetBufferPointer();
      printf("---- %s (%s)\n%s----\n", entry, target, t);
      if (strstr(t, "min16f"))
         g_minprec++;
      dis->Release();
   }
   return code;
}

static HRESULT
create_device(const char *what, ID3D11Device **dev, ID3D11DeviceContext **ctx, D3D_FEATURE_LEVEL *got)
{
   static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };

   if (_stricmp(what, "hw") == 0)
      return D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels, ARRAYSIZE(levels),
                               D3D11_SDK_VERSION, dev, got, ctx);
   HMODULE m = LoadLibraryA(what);
   if (!m) {
      printf("FAIL cannot load %s (%lu)\n", what, GetLastError());
      return E_FAIL;
   }
   return D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_SOFTWARE, m, 0, levels, ARRAYSIZE(levels),
                            D3D11_SDK_VERSION, dev, got, ctx);
}

int
main(int argc, char **argv)
{
   _set_error_mode(_OUT_TO_STDERR);
   _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
   SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);

   const char *what = argc > 1 ? argv[1] : "libgallium_d3d10.dll";
   ID3D11Device *dev = NULL;
   ID3D11DeviceContext *ctx = NULL;
   D3D_FEATURE_LEVEL fl = (D3D_FEATURE_LEVEL)0;

   HRESULT hr = create_device(what, &dev, &ctx, &fl);
   printf("D3D11CreateDevice(10_1, 10_0): 0x%08lx, feature level %u_%u\n", (unsigned long)hr,
          ((unsigned)fl >> 12) & 0xF, ((unsigned)fl >> 8) & 0xF);
   CHECK(hr, "D3D11CreateDevice");
   {
      D3D11_FEATURE_DATA_SHADER_MIN_PRECISION_SUPPORT mp = {};
      if (SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_SHADER_MIN_PRECISION_SUPPORT, &mp, sizeof mp)))
         printf("min precision support: pixel 0x%x, all other stages 0x%x\n", mp.PixelShaderMinPrecision,
                mp.AllOtherShaderStagesMinPrecision);
   }

   ID3DBlob *vsb = compile("vs", "vs_4_0");
   ID3DBlob *psb = compile("ps", "ps_4_0");
   if (!vsb || !psb)
      return 1;
   if (g_minprec < 2) {
      printf("the compiler made no minimum precision shaders: nothing tested\n");
      return 3;
   }
   ID3D11VertexShader *vs = NULL;
   ID3D11PixelShader *ps = NULL;
   CHECK(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), NULL, &vs), "CreateVertexShader");
   CHECK(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), NULL, &ps), "CreatePixelShader");

   D3D11_TEXTURE2D_DESC td = {};
   td.Width = td.Height = 4;
   td.MipLevels = td.ArraySize = 1;
   td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   td.SampleDesc.Count = 1;
   td.Usage = D3D11_USAGE_DEFAULT;
   td.BindFlags = D3D11_BIND_RENDER_TARGET;
   ID3D11Texture2D *rt = NULL, *st = NULL;
   ID3D11RenderTargetView *rtv = NULL;
   CHECK(dev->CreateTexture2D(&td, NULL, &rt), "CreateTexture2D target");
   CHECK(dev->CreateRenderTargetView(rt, NULL, &rtv), "CreateRenderTargetView");
   td.Usage = D3D11_USAGE_STAGING;
   td.BindFlags = 0;
   td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   CHECK(dev->CreateTexture2D(&td, NULL, &st), "CreateTexture2D staging");

   const float k[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
   D3D11_BUFFER_DESC bd = {};
   bd.ByteWidth = sizeof k;
   bd.Usage = D3D11_USAGE_DEFAULT;
   bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
   D3D11_SUBRESOURCE_DATA binit = { k, 0, 0 };
   ID3D11Buffer *cbuf = NULL;
   CHECK(dev->CreateBuffer(&bd, &binit, &cbuf), "CreateBuffer");

   D3D11_VIEWPORT vp = { 0, 0, 4, 4, 0, 1 };
   ctx->OMSetRenderTargets(1, &rtv, NULL);
   ctx->RSSetViewports(1, &vp);
   ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   ctx->VSSetShader(vs, NULL, 0);
   ctx->VSSetConstantBuffers(0, 1, &cbuf);
   ctx->PSSetShader(ps, NULL, 0);
   ctx->Draw(3, 0);
   ctx->CopyResource(st, rt);

   D3D11_MAPPED_SUBRESOURCE m;
   CHECK(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m), "Map");
   UINT px;
   memcpy(&px, (const BYTE *)m.pData + m.RowPitch + 4, 4);    /* pixel (1, 1) */
   ctx->Unmap(st, 0);

   /* c = k * 0.5 + (0.125, 0.25, 0.375, 0.5) = (0.25, 0.5, 0.75, 1), then x and y swapped */
   const float want[4] = { 0.5f, 0.25f, 0.75f, 1.0f };
   int fails = 0;
   for (int c = 0; c < 4; c++) {
      int got = (px >> (8 * c)) & 0xFF, w = (int)(want[c] * 255.0f + 0.5f);
      bool ok = abs(got - w) <= 2;
      printf("channel %d: %d (want %d) %s\n", c, got, w, ok ? "MATCH" : "DIFFER");
      fails += !ok;
   }
   printf("GetDeviceRemovedReason 0x%08lx\n", (unsigned long)dev->GetDeviceRemovedReason());
   printf("minprectest: %s\n", fails ? "FAILED" : "PASS");
   return fails ? 1 : 0;
}
