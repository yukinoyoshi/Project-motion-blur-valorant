# DX11 Temporal Motion Blur Overlay Demo

An experimental Windows desktop overlay prototype built with **C++**, **DirectX 11**, **HLSL**, **Windows.Graphics.Capture**, and **Dear ImGui** to explore real-time frame-history motion blur and transparent click-through windowing.

> **Status:** Work-in-progress prototype. Frame pacing, DWM composition overhead, and click-through behavior across windows are still under exploration.

## Controls
- `F2`: Toggle ImGui control menu and switch between interactive and click-through modes.
- `Ctrl + Shift + B`: Hide or show the overlay window.

## Build Notes (Windows / MSVC)
- Requires Windows 10/11 SDK with C++/WinRT and DirectX 11 libraries (d3d11.lib, dxgi.lib, d3dcompiler.lib, windowsapp.lib).
- Add Dear ImGui source files to your project and compile as x64.
