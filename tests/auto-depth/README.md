# D3D11 automatic depth readback

Build the fixture from this directory with

```sh
x86_64-w64-mingw32-g++ -std=c++17 -O1 -static auto_depth.cpp -o auto_depth.exe -ld3d11 -ld3dcompiler
```

Use a disposable Wine prefix and the staged runtime described in
[remote-presentation](../remote-presentation/README.md). Build the matching
D3D11, DXGI and WineMetal modules together. Ensure Wine uses those DLLs and
the matching winemetal.so. Run with `DXMT_AUTO_DEPTH=1 MTL_DEBUG_LAYER=1`
and assertions enabled. No game or headset is required.

The probe draws degenerate triangles into a 512×512 D32 depth target with
different clear values for each eye. It verifies the exported clear value
and reads back the actual single-sample GPU snapshot. Both batched rendering
of both eyes before lookup and immediate per-eye lookup must return 0.25 on
the left and 0.75 on the right for 1× and 4× MSAA.

The hook assumes normal left-to-right pre-clear order. There is no frame
identifier in DXMTGetAutoDepthForEye. Use explicit depth when several unrelated
passes use the same dimensions, when eyes render out of order or when one DSV
simultaneously covers multiple slices.
