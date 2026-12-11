/*
 * indirecttest - DrawInstancedIndirect, DrawIndexedInstancedIndirect and
 * DispatchIndirect against the same draws made directly (mesa-patches/0097).
 *
 *   indirecttest <umd.dll | hw | warp> [nocheck] [--type=gpu-process]
 *
 *   umd.dll  D3D_DRIVER_TYPE_SOFTWARE with that DLL (CI: softpipe, or
 *            Panfrost on the emulated kernel driver with MALIKM_FAKE)
 *   hw       the adapter whose description names the Mali
 *   warp     Microsoft's WARP, to check this program's own expectations
 *   nocheck  print the comparisons but do not fail on them (MALIKM_FAKE:
 *            nothing executes the jobs, so the pixels are arbitrary)
 *
 * The D3D11 runtime reaches the UMD's indirect entry points only at 11_0,
 * which the UMD gives only to Chromium's GPU process with UmdReportFL11:
 * run it as a copy named msedge.exe with --type=gpu-process. At 10_x the
 * runtime refuses the arguments buffer (E_INVALIDARG, CI run 48677871611),
 * on UmdVideo's D3D11.1 device as on the D3D10.1 DDI: exit 3.
 *
 * Each case clears a 64x32 target, makes the draw directly and reads the
 * pixels back, then clears again, makes the same draw with its arguments
 * in a D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS buffer and compares. The
 * arguments reach the buffer by UpdateSubresource, CopySubresourceRegion
 * (to an offset that is 4- but not 16-byte aligned), CopyResource, and a
 * compute shader where the device has one. Zero counts must draw nothing.
 *
 * Prints "feature level X_Y", one PASS/FAIL line per case, "done".
 * Exit 0 all passed (or nocheck), 1 a case failed, 3 the runtime does not
 * take an indirect-arguments buffer at this feature level.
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

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxgi.lib")

#define W 64
#define H 32

/* Per vertex: a pixel position and a colour. Per instance: a row offset in
 * pixels and a tint, so StartInstanceLocation changes what is drawn (the
 * instance data it fetches), not only SV_InstanceID. */
static const char kHlsl[] =
   "struct I { float2 p : POSITION; float4 c : COLOR; float row : ROW; float tint : TINT; };\n"
   "struct V { float4 pos : SV_Position; float4 c : COLOR; };\n"
   "V vs(I i) {\n"
   "   V o;\n"
   "   float2 px = i.p + float2(0.0, i.row);\n"
   "   o.pos = float4(px.x / 32.0 - 1.0, 1.0 - px.y / 16.0, 0.0, 1.0);\n"
   "   o.c = float4(i.c.r, i.tint, i.c.b, 1.0);\n"
   "   return o;\n"
   "}\n"
   "float4 ps(V i) : SV_Target { return i.c; }\n";

/* Writes the arguments of a DrawInstancedIndirect and counts its runs. */
static const char kCs[] =
   "RWByteAddressBuffer args : register(u0);\n"
   "RWByteAddressBuffer runs : register(u1);\n"
   "cbuffer C : register(b0) { uint4 a; };\n"
   "[numthreads(1, 1, 1)] void cs(uint3 g : SV_GroupID) {\n"
   "   if (g.x == 0) { args.Store4(0, a); }\n"
   "   uint old; runs.InterlockedAdd(0, 1, old);\n"
   "}\n";

#define CHECK(hr, what)                                                       \
   do {                                                                       \
      if (FAILED(hr)) {                                                       \
         printf("FAIL %s: hr=0x%08lx\n", what, (unsigned long)(hr));          \
         return 1;                                                            \
      }                                                                       \
   } while (0)

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static ID3D11Texture2D *rt, *staging;
static ID3D11RenderTargetView *rtv;
static ID3D11Buffer *ib;
static bool nocheck;
static int fails;
static const float kClear[4] = { 0.0f, 0.0f, 0.25f, 1.0f };

static ID3DBlob *
compile(const char *src, size_t len, const char *entry, const char *target)
{
   ID3DBlob *code = NULL, *err = NULL;
   HRESULT hr = D3DCompile(src, len, entry, NULL, NULL, entry, target, 0, 0, &code, &err);
   if (FAILED(hr)) {
      printf("compile %s %s failed: %s\n", entry, target,
             err ? (const char *)err->GetBufferPointer() : "?");
      return NULL;
   }
   return code;
}

static HRESULT
create_device(const char *what, D3D_FEATURE_LEVEL *got)
{
   static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                               D3D_FEATURE_LEVEL_10_0 };
   if (_stricmp(what, "warp") == 0)
      return D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, levels, ARRAYSIZE(levels),
                               D3D11_SDK_VERSION, &dev, got, &ctx);
   if (_stricmp(what, "hw") == 0) {
      IDXGIFactory1 *fac = NULL;
      IDXGIAdapter1 *a = NULL, *pick = NULL;
      HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&fac);
      if (FAILED(hr))
         return hr;
      for (UINT i = 0; fac->EnumAdapters1(i, &a) == S_OK; i++) {
         DXGI_ADAPTER_DESC1 d;
         a->GetDesc1(&d);
         printf("adapter %u: %ls\n", i, d.Description);
         if (!pick && wcsstr(d.Description, L"Mali"))
            pick = a;
         else
            a->Release();
      }
      fac->Release();
      if (!pick) {
         printf("no adapter named Mali\n");
         return E_FAIL;
      }
      hr = D3D11CreateDevice(pick, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, levels, ARRAYSIZE(levels),
                             D3D11_SDK_VERSION, &dev, got, &ctx);
      pick->Release();
      return hr;
   }
   HMODULE m = LoadLibraryA(what);
   if (!m) {
      printf("cannot load %s (%lu)\n", what, GetLastError());
      return E_FAIL;
   }
   return D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_SOFTWARE, m, 0, levels, ARRAYSIZE(levels),
                            D3D11_SDK_VERSION, &dev, got, &ctx);
}

static ID3D11Buffer *
make_buffer(UINT size, D3D11_USAGE usage, UINT bind, UINT misc, const void *data, UINT cpu = 0)
{
   D3D11_BUFFER_DESC bd = {};
   bd.ByteWidth = size;
   bd.Usage = usage;
   bd.BindFlags = bind;
   bd.MiscFlags = misc;
   bd.CPUAccessFlags = cpu;
   D3D11_SUBRESOURCE_DATA init = { data, 0, 0 };
   ID3D11Buffer *b = NULL;
   HRESULT hr = dev->CreateBuffer(&bd, data ? &init : NULL, &b);
   if (FAILED(hr)) {
      printf("CreateBuffer %u bytes, bind 0x%x, misc 0x%x: 0x%08lx\n", size, bind, misc,
             (unsigned long)hr);
      return NULL;
   }
   return b;
}

static void
read_back(UINT *px)
{
   ctx->CopyResource(staging, rt);
   D3D11_MAPPED_SUBRESOURCE m;
   if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
      memset(px, 0, W * H * 4);
      return;
   }
   for (int y = 0; y < H; y++)
      memcpy(px + y * W, (const BYTE *)m.pData + y * m.RowPitch, W * 4);
   ctx->Unmap(staging, 0);
}

static unsigned
drawn(const UINT *px)
{
   /* No quad reaches the bottom right pixel: the clear colour. */
   unsigned n = 0;
   for (int i = 0; i < W * H; i++)
      n += px[i] != px[W * H - 1];
   return n;
}

/* Arguments at the start of a buffer, by UpdateSubresource. */
static void
put(ID3D11Buffer *buf, const void *data, UINT size)
{
   D3D11_BOX box = { 0, 0, 0, size, 1, 1 };
   ctx->UpdateSubresource(buf, 0, &box, data, 0, 0);
}

/* Clear, run, read back. */
template <typename F>
static void
image(UINT *px, F f)
{
   ctx->ClearRenderTargetView(rtv, kClear);
   f();
   read_back(px);
}

static void
compare(const char *name, const UINT *direct, const UINT *indirect, bool expect_empty)
{
   unsigned diff = 0, first = 0;
   for (int i = 0; i < W * H; i++)
      if (direct[i] != indirect[i] && !diff++)
         first = i;
   unsigned nd = drawn(direct), ni = drawn(indirect);
   bool ok = diff == 0 && (expect_empty ? nd == 0 : nd != 0);
   if (ok) {
      printf("PASS %-44s %u pixels drawn\n", name, ni);
   } else {
      printf("%s %-44s direct %u, indirect %u pixels drawn, %u differ", nocheck ? "DIFF" : "FAIL",
             name, nd, ni, diff);
      if (diff)
         printf(", first (%u,%u) direct 0x%08x indirect 0x%08x", first % W, first / W,
                direct[first], indirect[first]);
      printf("%s\n", expect_empty ? " (want nothing drawn)" : "");
      if (!nocheck)
         fails++;
   }
}

int
main(int argc, char **argv)
{
   _set_error_mode(_OUT_TO_STDERR);
   _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
   SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);

   const char *what = argc > 1 ? argv[1] : "libgallium_d3d10.dll";
   for (int i = 2; i < argc; i++)
      if (_stricmp(argv[i], "nocheck") == 0)
         nocheck = true;

   D3D_FEATURE_LEVEL fl = (D3D_FEATURE_LEVEL)0;
   HRESULT hr = create_device(what, &fl);
   printf("D3D11CreateDevice(11_0, 10_1, 10_0): 0x%08lx, feature level %u_%u\n", (unsigned long)hr,
          ((unsigned)fl >> 12) & 0xF, ((unsigned)fl >> 8) & 0xF);
   CHECK(hr, "D3D11CreateDevice");

   D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS hwopt = {};
   dev->CheckFeatureSupport(D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS, &hwopt, sizeof hwopt);
   printf("ComputeShaders_Plus_RawAndStructuredBuffers_Via_Shader_4_x: %d\n",
          hwopt.ComputeShaders_Plus_RawAndStructuredBuffers_Via_Shader_4_x);

   ID3DBlob *vsb = compile(kHlsl, sizeof kHlsl - 1, "vs", "vs_4_0");
   ID3DBlob *psb = compile(kHlsl, sizeof kHlsl - 1, "ps", "ps_4_0");
   if (!vsb || !psb)
      return 1;
   ID3D11VertexShader *vs = NULL;
   ID3D11PixelShader *ps = NULL;
   CHECK(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), NULL, &vs), "CreateVertexShader");
   CHECK(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), NULL, &ps), "CreatePixelShader");

   static const D3D11_INPUT_ELEMENT_DESC el[] = {
      { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
      { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
      { "ROW", 0, DXGI_FORMAT_R32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
      { "TINT", 0, DXGI_FORMAT_R32_FLOAT, 1, 4, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
   };
   ID3D11InputLayout *layout = NULL;
   CHECK(dev->CreateInputLayout(el, ARRAYSIZE(el), vsb->GetBufferPointer(), vsb->GetBufferSize(), &layout),
         "CreateInputLayout");

   /* Eight quads in a row, 8 pixels apart, 6 wide and 6 high; quad q has
    * red q/8 and blue 1 - q/8. As a triangle list (48 vertices) and as 32
    * vertices with an index buffer. */
   struct Vtx { float x, y, r, g, b, a; };
   Vtx list[48], quad[32];
   for (int q = 0; q < 8; q++) {
      float x0 = q * 8.0f + 1.0f, x1 = x0 + 6.0f, y0 = 1.0f, y1 = 7.0f;
      float r = q / 8.0f, b = 1.0f - q / 8.0f;
      Vtx c[4] = { { x0, y0, r, 0, b, 1 }, { x1, y0, r, 0, b, 1 }, { x0, y1, r, 0, b, 1 },
                   { x1, y1, r, 0, b, 1 } };
      static const int tri[6] = { 0, 1, 2, 2, 1, 3 };
      for (int k = 0; k < 6; k++)
         list[q * 6 + k] = c[tri[k]];
      for (int k = 0; k < 4; k++)
         quad[q * 4 + k] = c[k];
   }
   /* Indices: 6 that IASetIndexBuffer's offset skips, then the 8 quads. */
   USHORT idx[6 + 48];
   for (int k = 0; k < 6; k++)
      idx[k] = 0xffff;
   for (int q = 0; q < 8; q++) {
      static const int tri[6] = { 0, 1, 2, 2, 1, 3 };
      for (int k = 0; k < 6; k++)
         idx[6 + q * 6 + k] = (USHORT)(q * 4 + tri[k]);
   }
   /* Four instances: rows 0, 8, 16, 24; tints 0.25 apart. */
   static const float inst[8] = { 0.0f, 0.25f, 8.0f, 0.5f, 16.0f, 0.75f, 24.0f, 1.0f };

   ID3D11Buffer *vb_list = make_buffer(sizeof list, D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, list);
   ID3D11Buffer *vb_quad = make_buffer(sizeof quad, D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, quad);
   ID3D11Buffer *vb_inst = make_buffer(sizeof inst, D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, inst);
   ib = make_buffer(sizeof idx, D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER, 0, idx);
   if (!vb_list || !vb_quad || !vb_inst || !ib)
      return 1;

   D3D11_TEXTURE2D_DESC td = {};
   td.Width = W;
   td.Height = H;
   td.MipLevels = td.ArraySize = 1;
   td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   td.SampleDesc.Count = 1;
   td.Usage = D3D11_USAGE_DEFAULT;
   td.BindFlags = D3D11_BIND_RENDER_TARGET;
   CHECK(dev->CreateTexture2D(&td, NULL, &rt), "CreateTexture2D");
   CHECK(dev->CreateRenderTargetView(rt, NULL, &rtv), "CreateRenderTargetView");
   td.Usage = D3D11_USAGE_STAGING;
   td.BindFlags = 0;
   td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   CHECK(dev->CreateTexture2D(&td, NULL, &staging), "CreateTexture2D staging");

   /* The arguments: 64 bytes, room for an offset of 20 plus five words. */
   ID3D11Buffer *args = make_buffer(64, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, NULL);
   if (!args) {
      printf("the runtime takes no indirect-arguments buffer at this feature level\n");
      printf("done\n");
      return 3;
   }

   D3D11_VIEWPORT vp = { 0, 0, W, H, 0, 1 };
   ctx->OMSetRenderTargets(1, &rtv, NULL);
   ctx->RSSetViewports(1, &vp);
   ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   ctx->IASetInputLayout(layout);
   ctx->VSSetShader(vs, NULL, 0);
   ctx->PSSetShader(ps, NULL, 0);
   UINT strides[2] = { sizeof(Vtx), 8 }, offs[2] = { 0, 0 };
   ID3D11Buffer *vbs_list[2] = { vb_list, vb_inst }, *vbs_quad[2] = { vb_quad, vb_inst };

   static UINT a[W * H], b[W * H];

   /* 1. DrawInstancedIndirect, arguments by UpdateSubresource. */
   ctx->IASetVertexBuffers(0, 2, vbs_list, strides, offs);
   {
      UINT w[4] = { 12, 2, 6, 1 };
      image(a, [&] { ctx->DrawInstanced(12, 2, 6, 1); });
      put(args, w, sizeof w);
      image(b, [&] { ctx->DrawInstancedIndirect(args, 0); });
      compare("DrawInstancedIndirect, UpdateSubresource", a, b, false);
   }

   /* 2. DrawIndexedInstancedIndirect at offset 20, arguments copied there
    *    on the device (CopySubresourceRegion) from an immutable buffer. */
   ctx->IASetVertexBuffers(0, 2, vbs_quad, strides, offs);
   ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
   {
      UINT w[5] = { 12, 3, 12, 4, 0 };
      ID3D11Buffer *src = make_buffer(sizeof w, D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, w);
      if (!src)
         return 1;
      image(a, [&] { ctx->DrawIndexedInstanced(12, 3, 12, 4, 0); });
      D3D11_BOX box = { 0, 0, 0, sizeof w, 1, 1 };
      ctx->CopySubresourceRegion(args, 0, 20, 0, 0, src, 0, &box);
      image(b, [&] { ctx->DrawIndexedInstancedIndirect(args, 20); });
      compare("DrawIndexedInstancedIndirect, offset 20, copy", a, b, false);
      src->Release();
   }

   /* 3. A negative BaseVertexLocation and StartInstanceLocation 2. */
   {
      INT base = -8;
      UINT w[5] = { 18, 2, 6 + 30, (UINT)base, 2 };
      image(a, [&] { ctx->DrawIndexedInstanced(18, 2, 6 + 30, base, 2); });
      put(args, w, sizeof w);
      image(b, [&] { ctx->DrawIndexedInstancedIndirect(args, 0); });
      compare("DrawIndexedInstancedIndirect, negative base", a, b, false);
   }

   /* 4. IASetIndexBuffer with an offset (12 bytes: the 6 skipped indices);
    *    the arguments by CopyResource from a default buffer. */
   ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 12);
   {
      UINT w[16] = { 6, 4, 6, 0, 0 };
      ID3D11Buffer *src = make_buffer(64, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, w);
      if (!src)
         return 1;
      image(a, [&] { ctx->DrawIndexedInstanced(6, 4, 6, 0, 0); });
      ctx->CopyResource(args, src);
      image(b, [&] { ctx->DrawIndexedInstancedIndirect(args, 0); });
      compare("DrawIndexedInstancedIndirect, index offset", a, b, false);
      src->Release();
   }
   ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);

   /* 5. Zero instances, zero vertices, zero indices: nothing drawn. */
   ctx->IASetVertexBuffers(0, 2, vbs_list, strides, offs);
   {
      UINT w[4] = { 12, 0, 0, 0 };
      image(a, [&] { ctx->DrawInstanced(12, 0, 0, 0); });
      put(args, w, sizeof w);
      image(b, [&] { ctx->DrawInstancedIndirect(args, 0); });
      compare("DrawInstancedIndirect, zero instances", a, b, true);
      UINT z[4] = { 0, 3, 0, 0 };
      put(args, z, sizeof z);
      image(b, [&] { ctx->DrawInstancedIndirect(args, 0); });
      compare("DrawInstancedIndirect, zero vertices", a, b, true);
   }
   ctx->IASetVertexBuffers(0, 2, vbs_quad, strides, offs);
   {
      UINT w[5] = { 0, 4, 6, 0, 0 };
      image(a, [&] {});
      put(args, w, sizeof w);
      image(b, [&] { ctx->DrawIndexedInstancedIndirect(args, 0); });
      compare("DrawIndexedInstancedIndirect, zero indices", a, b, true);
   }

   /* 6. Two indirect draws into one image with the arguments rewritten in
    *    between: the first must keep the arguments it was given. */
   ctx->IASetVertexBuffers(0, 2, vbs_list, strides, offs);
   {
      UINT w1[4] = { 6, 1, 0, 0 }, w2[4] = { 6, 2, 42, 2 };
      image(a, [&] {
         ctx->DrawInstanced(6, 1, 0, 0);
         ctx->DrawInstanced(6, 2, 42, 2);
      });
      image(b, [&] {
         put(args, w1, sizeof w1);
         ctx->DrawInstancedIndirect(args, 0);
         put(args, w2, sizeof w2);
         ctx->DrawInstancedIndirect(args, 0);
      });
      compare("DrawInstancedIndirect, rewritten between draws", a, b, false);
   }

   /* 7. Arguments written by a compute shader, and DispatchIndirect. */
   ID3D11ComputeShader *cs = NULL;
   ID3DBlob *csb = fl >= D3D_FEATURE_LEVEL_11_0 ? compile(kCs, sizeof kCs - 1, "cs", "cs_5_0") : NULL;
   hr = csb ? dev->CreateComputeShader(csb->GetBufferPointer(), csb->GetBufferSize(), NULL, &cs) : E_NOTIMPL;
   printf("CreateComputeShader: 0x%08lx\n", (unsigned long)hr);
   if (SUCCEEDED(hr)) {
      UINT w[4] = { 12, 3, 18, 0 };
      ID3D11Buffer *uargs = make_buffer(16, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS,
                                        D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS |
                                           D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, NULL);
      UINT zero[4] = {};
      ID3D11Buffer *runs = make_buffer(16, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS,
                                       D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, zero);
      ID3D11Buffer *cb = make_buffer(16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, w);
      UINT dw[3] = { 3, 1, 1 };
      ID3D11Buffer *dargs = make_buffer(12, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, dw);
      ID3D11Buffer *rd = make_buffer(16, D3D11_USAGE_STAGING, 0, 0, NULL, D3D11_CPU_ACCESS_READ);
      ID3D11UnorderedAccessView *uav[2] = {};
      D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
      ud.Format = DXGI_FORMAT_R32_TYPELESS;
      ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
      ud.Buffer.NumElements = 4;
      ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
      if (!uargs || !runs || !cb || !dargs || !rd ||
          FAILED(dev->CreateUnorderedAccessView(uargs, &ud, &uav[0])) ||
          FAILED(dev->CreateUnorderedAccessView(runs, &ud, &uav[1]))) {
         printf("%s compute shader resources could not be made\n", nocheck ? "DIFF" : "FAIL");
         fails += !nocheck;
      } else {
         ctx->CSSetShader(cs, NULL, 0);
         ctx->CSSetConstantBuffers(0, 1, &cb);
         ctx->CSSetUnorderedAccessViews(0, 2, uav, NULL);
         ctx->DispatchIndirect(dargs, 0);
         ID3D11UnorderedAccessView *none[2] = {};
         ctx->CSSetUnorderedAccessViews(0, 2, none, NULL);
         image(a, [&] { ctx->DrawInstanced(12, 3, 18, 0); });
         image(b, [&] { ctx->DrawInstancedIndirect(uargs, 0); });
         compare("DrawInstancedIndirect, compute shader", a, b, false);
         ctx->CopyResource(rd, runs);
         D3D11_MAPPED_SUBRESOURCE m;
         UINT n = 0;
         if (SUCCEEDED(ctx->Map(rd, 0, D3D11_MAP_READ, 0, &m))) {
            n = *(const UINT *)m.pData;
            ctx->Unmap(rd, 0);
         }
         bool ok = n == 3;
         printf("%s DispatchIndirect(3, 1, 1): %u groups ran\n", ok ? "PASS" : nocheck ? "DIFF" : "FAIL", n);
         fails += !ok && !nocheck;
      }
   } else {
      /* No compute stage: DispatchIndirect with nothing bound must leave
       * the device alive. */
      UINT dw[3] = { 1, 1, 1 };
      ID3D11Buffer *dargs = make_buffer(12, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, dw);
      if (dargs)
         ctx->DispatchIndirect(dargs, 0);
      printf("SKIP compute shader cases: no compute stage\n");
   }

   ctx->Flush();
   hr = dev->GetDeviceRemovedReason();
   printf("GetDeviceRemovedReason: 0x%08lx\n", (unsigned long)hr);
   if (hr != S_OK)
      fails++;
   printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
   printf("done\n");
   return fails ? 1 : 0;
}
