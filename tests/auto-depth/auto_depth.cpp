// SPDX-License-Identifier: MIT
// Run with DXMT_AUTO_DEPTH=1 in an isolated Wine prefix containing the test DXMT build.
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cassert>
#include <cstdio>

using Capture = HRESULT(WINAPI *)(ID3D11Device *, UINT, UINT, UINT, ID3D11Texture2D **, FLOAT *);

int main() {
  ID3D11Device *device = nullptr;
  ID3D11DeviceContext *ctx = nullptr;
  assert(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                    D3D11_SDK_VERSION, &device, nullptr, &ctx)));
  auto capture = reinterpret_cast<Capture>(GetProcAddress(GetModuleHandleA("d3d11.dll"), "DXMTGetAutoDepthForEye"));
  assert(capture);
  // Degenerate triangles leave the known clear value intact while exercising PreDraw.
  const char vs[] = "float4 main(uint id : SV_VertexID) : SV_Position {return float4(0,0,0,1);}";
  ID3DBlob *code = nullptr;
  assert(SUCCEEDED(D3DCompile(vs, sizeof(vs)-1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &code, nullptr)));
  ID3D11VertexShader *shader = nullptr;
  assert(SUCCEEDED(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader)));
  ctx->VSSetShader(shader, nullptr, 0);
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  D3D11_VIEWPORT vp = {0, 0, 512, 512, 0, 1};
  ctx->RSSetViewports(1, &vp);
  for (UINT samples = 1; samples <= 4; samples *= 4) {
    D3D11_TEXTURE2D_DESC desc = {512, 512, 1, 1, DXGI_FORMAT_D32_FLOAT, {samples, 0},
                                 D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0, 0};
    ID3D11Texture2D *depth = nullptr, *staging = nullptr;
    assert(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &depth)));
    ID3D11DepthStencilView *view = nullptr;
    assert(SUCCEEDED(device->CreateDepthStencilView(depth, nullptr, &view)));
    ctx->OMSetRenderTargets(0, nullptr, view);
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    assert(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging)));
    auto render = [&](float z) {
      ctx->ClearDepthStencilView(view, D3D11_CLEAR_DEPTH, z, 0);
      for (int i = 0; i < 20; i++) ctx->Draw(3, 0);
    };
    auto check = [&](UINT eye, float expected) {
      float clear = -1;
      ID3D11Texture2D *snap = nullptr;
      HRESULT hr = capture(device, eye, 512, 512, &snap, &clear);
      fprintf(stderr, "%ux eye %u hr=%lx clear=%.2f ", samples, eye, hr, clear);
      assert(hr == S_OK && snap && clear == expected);
      ctx->CopyResource(staging, snap);
      D3D11_MAPPED_SUBRESOURCE map = {};
      assert(SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map)));
      float value = *static_cast<float *>(map.pData);
      fprintf(stderr, "readback=%.2f\n", value);
      assert(value == expected);
      ctx->Unmap(staging, 0);
      snap->Release();
    };
    render(.25f);
    render(.75f);
    check(0, .25f);
    check(1, .75f);
    render(.25f);
    check(0, .25f);
    render(.75f);
    check(1, .75f);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    staging->Release();
    view->Release();
    depth->Release();
  }
  shader->Release();
  code->Release();
  ctx->Release();
  device->Release();
  puts("PASS shared DSV and immediate submission at 1x and 4x");
}
