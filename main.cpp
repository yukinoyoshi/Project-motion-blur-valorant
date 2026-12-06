#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <cstring>
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "windowsapp.lib")

typedef HRESULT(__stdcall* PFN_CreateDirect3D11DeviceFromDXGIDevice)(
    IDXGIDevice* dxgiDevice,
    IInspectable** graphicsDevice
    );

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// Demo state
bool g_OverlayVisible = true;
bool g_MotionBlurEnabled = true;
bool g_MenuOpen = true;
bool g_ClickThrough = false;
float g_BlurStrength = 0.40f;
HWND g_Hwnd = nullptr;

// DirectX 11 resources
ID3D11Device* g_pd3dDevice = nullptr;
ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
IDXGISwapChain* g_pSwapChain = nullptr;
ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;

ID3D11Texture2D* g_pScreenTex = nullptr;
ID3D11ShaderResourceView* g_pScreenSRV = nullptr;

ID3D11Texture2D* g_pAccumTex = nullptr;
ID3D11RenderTargetView* g_pAccumRTV = nullptr;
ID3D11ShaderResourceView* g_pAccumSRV = nullptr;

ID3D11Texture2D* g_pHistoryTex = nullptr;
ID3D11ShaderResourceView* g_pHistorySRV = nullptr;

ID3D11VertexShader* g_pVS = nullptr;
ID3D11PixelShader* g_pPS = nullptr;
ID3D11SamplerState* g_pSampler = nullptr;
ID3D11Buffer* g_pBlurCB = nullptr;

struct BlurParams {
    float strength;
    int enabled;
    float texelSizeX;
    float texelSizeY;
};

// Windows Graphics Capture resources
winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice g_winrtDevice{ nullptr };
winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool g_framePool{ nullptr };
winrt::Windows::Graphics::Capture::GraphicsCaptureSession g_captureSession{ nullptr };
winrt::Windows::Graphics::Capture::GraphicsCaptureItem g_captureItem{ nullptr };
SIZE g_lastSize = { 0, 0 };
DXGI_FORMAT g_lastFormat = DXGI_FORMAT_UNKNOWN;
bool g_hasHistory = false;

constexpr int HOTKEY_TOGGLE_OVERLAY = 1;
constexpr int HOTKEY_TOGGLE_MENU = 2;

const char* g_ShaderHLSL = R"HLSL(
Texture2D currTex : register(t0);
Texture2D histTex : register(t1);
SamplerState samLinear : register(s0);

cbuffer BlurCB : register(b0) {
    float strength;
    int enabled;
    float texelSizeX;
    float texelSizeY;
};

struct VS_OUT {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VS_OUT VS_Main(uint id : SV_VertexID) {
    VS_OUT o;
    float2 quad[4] = {
        float2(-1.0f,  1.0f),
        float2( 1.0f,  1.0f),
        float2(-1.0f, -1.0f),
        float2( 1.0f, -1.0f)
    };
    float2 uvs[4] = {
        float2(0.0f, 0.0f),
        float2(1.0f, 0.0f),
        float2(0.0f, 1.0f),
        float2(1.0f, 1.0f)
    };
    o.pos = float4(quad[id], 0.0f, 1.0f);
    o.uv  = uvs[id];
    return o;
}

float4 PS_Main(VS_OUT input) : SV_TARGET {
    float4 curr = currTex.Sample(samLinear, input.uv);
    if (enabled == 0 || strength <= 0.001f) {
        return curr;
    }

    float4 hist = histTex.Sample(samLinear, input.uv);
    float diff = length(curr.rgb - hist.rgb);
    float motionMask = smoothstep(0.02f, 0.30f, diff);

    float2 offset = (input.uv - float2(0.5f, 0.5f)) * (strength * 0.0045f * motionMask);
    float4 smearedHist = histTex.Sample(samLinear, clamp(input.uv - offset, 0.0f, 1.0f));
    float4 trail = lerp(hist, smearedHist, 0.4f);

    float blendFactor = clamp(strength * 0.72f * (0.30f + 0.70f * motionMask), 0.0f, 0.78f);
    return float4(lerp(curr.rgb, trail.rgb, blendFactor), 1.0f);
}
)HLSL";

bool IsClickThroughEffective() {
    return g_MenuOpen ? false : g_ClickThrough;
}

void UpdateClickThroughState() {
    if (!g_Hwnd) return;
    bool effectiveClickThrough = IsClickThroughEffective();

    LONG_PTR exStyle = GetWindowLongPtrW(g_Hwnd, GWL_EXSTYLE);
    exStyle |= WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_NOACTIVATE;
    if (effectiveClickThrough) {
        exStyle |= WS_EX_TRANSPARENT;
    }
    else {
        exStyle &= ~WS_EX_TRANSPARENT;
    }
    SetWindowLongPtrW(g_Hwnd, GWL_EXSTYLE, exStyle);
    SetLayeredWindowAttributes(g_Hwnd, 0, 255, LWA_ALPHA);

    SetWindowPos(
        g_Hwnd,
        HWND_TOPMOST,
        0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED
    );
}

void ToggleMenuAndInputMode() {
    g_MenuOpen = !g_MenuOpen;
    g_ClickThrough = !g_MenuOpen;
    UpdateClickThroughState();
}

void CreateRenderTarget() {
    ID3D11Texture2D* pBackBuffer = nullptr;
    if (SUCCEEDED(g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer))) && pBackBuffer) {
        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
        pBackBuffer->Release();
    }
}

void CleanupRenderTarget() {
    if (g_mainRenderTargetView) {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

void ReleaseCaptureTextures() {
    if (g_pHistorySRV) { g_pHistorySRV->Release(); g_pHistorySRV = nullptr; }
    if (g_pHistoryTex) { g_pHistoryTex->Release(); g_pHistoryTex = nullptr; }
    if (g_pAccumSRV) { g_pAccumSRV->Release(); g_pAccumSRV = nullptr; }
    if (g_pAccumRTV) { g_pAccumRTV->Release(); g_pAccumRTV = nullptr; }
    if (g_pAccumTex) { g_pAccumTex->Release(); g_pAccumTex = nullptr; }
    if (g_pScreenSRV) { g_pScreenSRV->Release(); g_pScreenSRV = nullptr; }
    if (g_pScreenTex) { g_pScreenTex->Release(); g_pScreenTex = nullptr; }
    g_lastFormat = DXGI_FORMAT_UNKNOWN;
    g_hasHistory = false;
}

void CleanupCaptureResources() {
    if (g_captureSession) {
        g_captureSession.Close();
        g_captureSession = nullptr;
    }
    if (g_framePool) {
        g_framePool.Close();
        g_framePool = nullptr;
    }
    g_captureItem = nullptr;
    g_winrtDevice = nullptr;

    ReleaseCaptureTextures();
}

bool EnsureScreenTexture(UINT width, UINT height, DXGI_FORMAT format) {
    if (width == 0 || height == 0 || format == DXGI_FORMAT_UNKNOWN) return false;
    if (g_pScreenTex && g_pScreenSRV && g_pAccumTex && g_pHistoryTex &&
        g_lastSize.cx == (LONG)width && g_lastSize.cy == (LONG)height &&
        g_lastFormat == format) {
        return true;
    }

    ReleaseCaptureTextures();

    D3D11_TEXTURE2D_DESC texDesc = {};
    texDesc.Width = width;
    texDesc.Height = height;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = format;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(g_pd3dDevice->CreateTexture2D(&texDesc, nullptr, &g_pScreenTex))) return false;
    if (FAILED(g_pd3dDevice->CreateShaderResourceView(g_pScreenTex, nullptr, &g_pScreenSRV))) return false;

    if (FAILED(g_pd3dDevice->CreateTexture2D(&texDesc, nullptr, &g_pHistoryTex))) return false;
    if (FAILED(g_pd3dDevice->CreateShaderResourceView(g_pHistoryTex, nullptr, &g_pHistorySRV))) return false;

    D3D11_TEXTURE2D_DESC accumDesc = texDesc;
    accumDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(g_pd3dDevice->CreateTexture2D(&accumDesc, nullptr, &g_pAccumTex))) return false;
    if (FAILED(g_pd3dDevice->CreateRenderTargetView(g_pAccumTex, nullptr, &g_pAccumRTV))) return false;
    if (FAILED(g_pd3dDevice->CreateShaderResourceView(g_pAccumTex, nullptr, &g_pAccumSRV))) return false;

    g_lastSize = { (LONG)width, (LONG)height };
    g_lastFormat = format;
    g_hasHistory = false;
    return true;
}

bool InitWindowsCapture() {
    if (!winrt::Windows::Graphics::Capture::GraphicsCaptureSession::IsSupported()) {
        return false;
    }

    HMODULE hD3D11 = GetModuleHandleW(L"d3d11.dll");
    if (!hD3D11) {
        hD3D11 = LoadLibraryW(L"d3d11.dll");
    }
    auto pfnCreateDevice = hD3D11
        ? reinterpret_cast<PFN_CreateDirect3D11DeviceFromDXGIDevice>(
            GetProcAddress(hD3D11, "CreateDirect3D11DeviceFromDXGIDevice"))
        : nullptr;
    if (!pfnCreateDevice) {
        return false;
    }

    auto activationFactory = winrt::get_activation_factory<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>();
    auto interop = activationFactory.as<IGraphicsCaptureItemInterop>();

    // Demo capture defaults to the primary display monitor so anyone can run it out of the box.
    HMONITOR hMon = MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    HRESULT hr = interop->CreateForMonitor(
        hMon,
        winrt::guid_of<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>(),
        winrt::put_abi(g_captureItem)
    );

    if (FAILED(hr) || !g_captureItem) {
        return false;
    }

    winrt::com_ptr<IDXGIDevice> dxgiDevice;
    if (FAILED(g_pd3dDevice->QueryInterface(dxgiDevice.put()))) return false;

    winrt::com_ptr<IInspectable> deviceInspectable;
    if (FAILED(pfnCreateDevice(dxgiDevice.get(), deviceInspectable.put()))) return false;

    g_winrtDevice = deviceInspectable.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
    auto size = g_captureItem.Size();

    g_framePool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
        g_winrtDevice,
        winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
        2,
        size
    );

    if (!g_framePool) return false;

    g_captureSession = g_framePool.CreateCaptureSession(g_captureItem);
    if (!g_captureSession) return false;

    g_captureSession.StartCapture();
    return true;
}

bool CaptureScreenFrame() {
    if (!g_framePool || !g_winrtDevice) return false;

    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame latestFrame{ nullptr };
    while (auto f = g_framePool.TryGetNextFrame()) {
        if (latestFrame) {
            latestFrame.Close();
        }
        latestFrame = f;
    }

    if (!latestFrame) return false;

    auto contentSize = latestFrame.ContentSize();
    if (contentSize.Width != g_lastSize.cx || contentSize.Height != g_lastSize.cy) {
        g_framePool.Recreate(
            g_winrtDevice,
            winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            2,
            contentSize
        );
    }

    auto surface = latestFrame.Surface();
    if (!surface) {
        latestFrame.Close();
        return false;
    }

    bool captured = false;
    auto dxgiInterfaceAccess = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    winrt::com_ptr<ID3D11Texture2D> frameTex;
    if (SUCCEEDED(dxgiInterfaceAccess->GetInterface(winrt::guid_of<ID3D11Texture2D>(), frameTex.put_void())) && frameTex) {
        D3D11_TEXTURE2D_DESC desc = {};
        frameTex->GetDesc(&desc);

        if (EnsureScreenTexture(desc.Width, desc.Height, desc.Format)) {
            g_pd3dDeviceContext->CopyResource(g_pScreenTex, frameTex.get());
            if (!g_hasHistory) {
                g_pd3dDeviceContext->CopyResource(g_pHistoryTex, g_pScreenTex);
                g_hasHistory = true;
            }
            captured = true;
        }
    }

    latestFrame.Close();
    return captured;
}

bool InitShadersAndSampler() {
    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    ID3DBlob* errBlob = nullptr;

    if (FAILED(D3DCompile(g_ShaderHLSL, strlen(g_ShaderHLSL), nullptr, nullptr, nullptr, "VS_Main", "vs_5_0", 0, 0, &vsBlob, &errBlob))) {
        if (errBlob) errBlob->Release();
        return false;
    }
    if (FAILED(D3DCompile(g_ShaderHLSL, strlen(g_ShaderHLSL), nullptr, nullptr, nullptr, "PS_Main", "ps_5_0", 0, 0, &psBlob, &errBlob))) {
        if (errBlob) errBlob->Release();
        vsBlob->Release();
        return false;
    }

    g_pd3dDevice->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_pVS);
    g_pd3dDevice->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &g_pPS);

    vsBlob->Release();
    psBlob->Release();
    if (errBlob) errBlob->Release();

    D3D11_SAMPLER_DESC sampDesc = {};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;

    if (FAILED(g_pd3dDevice->CreateSamplerState(&sampDesc, &g_pSampler))) {
        return false;
    }

    D3D11_BUFFER_DESC cbDesc = {};
    cbDesc.ByteWidth = sizeof(BlurParams);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    return SUCCEEDED(g_pd3dDevice->CreateBuffer(&cbDesc, nullptr, &g_pBlurCB));
}

bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    UINT createDeviceFlags = 0;
    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevelArray[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };

    HRESULT res = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, createDeviceFlags,
        featureLevelArray, 2, D3D11_SDK_VERSION, &sd,
        &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext
    );

    if (res != S_OK) return false;

    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D() {
    if (g_pBlurCB) { g_pBlurCB->Release(); g_pBlurCB = nullptr; }
    if (g_pSampler) { g_pSampler->Release(); g_pSampler = nullptr; }
    if (g_pPS) { g_pPS->Release(); g_pPS = nullptr; }
    if (g_pVS) { g_pVS->Release(); g_pVS = nullptr; }

    CleanupCaptureResources();
    CleanupRenderTarget();

    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    bool effectiveClickThrough = IsClickThroughEffective();

    if (!effectiveClickThrough && g_MenuOpen && ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;

    switch (msg) {
    case WM_NCHITTEST:
        if (effectiveClickThrough) {
            return HTTRANSPARENT;
        }
        break;

    case WM_HOTKEY:
        if (wParam == HOTKEY_TOGGLE_OVERLAY) {
            g_OverlayVisible = !g_OverlayVisible;
            ShowWindow(hWnd, g_OverlayVisible ? SW_SHOWNOACTIVATE : SW_HIDE);
        }
        else if (wParam == HOTKEY_TOGGLE_MENU) {
            ToggleMenuAndInputMode();
        }
        return 0;

    case WM_SIZE:
        if (g_pd3dDevice != nullptr && wParam != SIZE_MINIMIZED) {
            CleanupRenderTarget();
            g_pSwapChain->ResizeBuffers(0, (UINT)LOWORD(lParam), (UINT)HIWORD(lParam), DXGI_FORMAT_UNKNOWN, 0);
            CreateRenderTarget();
        }
        return 0;

    case WM_DESTROY:
        UnregisterHotKey(hWnd, HOTKEY_TOGGLE_OVERLAY);
        UnregisterHotKey(hWnd, HOTKEY_TOGGLE_MENU);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int) {
    winrt::init_apartment(winrt::apartment_type::single_threaded);

    int screenWidth = GetSystemMetrics(SM_CXSCREEN);
    int screenHeight = GetSystemMetrics(SM_CYSCREEN);

    WNDCLASSEXW wc = { sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L, hInstance, nullptr, nullptr, nullptr, nullptr, L"Dx11MotionBlurDemoClass", nullptr };
    RegisterClassExW(&wc);

    DWORD exStyle = WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    g_Hwnd = CreateWindowExW(exStyle, wc.lpszClassName, L"DX11 Temporal Motion Blur Demo", WS_POPUP, 0, 0, screenWidth, screenHeight, nullptr, nullptr, wc.hInstance, nullptr);

    if (!g_Hwnd) return 1;

    SetLayeredWindowAttributes(g_Hwnd, 0, 255, LWA_ALPHA);
    SetWindowDisplayAffinity(g_Hwnd, WDA_EXCLUDEFROMCAPTURE);
    UpdateClickThroughState();

    if (!CreateDeviceD3D(g_Hwnd)) {
        MessageBoxW(nullptr, L"Failed to initialize Direct3D 11 device/swapchain.", L"Demo Error", MB_ICONERROR);
        CleanupDeviceD3D();
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }
    if (!InitShadersAndSampler()) {
        MessageBoxW(nullptr, L"Failed to compile HLSL shaders or create sampler/constant buffer.", L"Demo Error", MB_ICONERROR);
        CleanupDeviceD3D();
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }
    if (!InitWindowsCapture()) {
        MessageBoxW(nullptr, L"Failed to initialize Windows.Graphics.Capture.", L"Demo Error", MB_ICONERROR);
        CleanupDeviceD3D();
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    ShowWindow(g_Hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(g_Hwnd);

    RegisterHotKey(g_Hwnd, HOTKEY_TOGGLE_OVERLAY, MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT, 'B');
    RegisterHotKey(g_Hwnd, HOTKEY_TOGGLE_MENU, MOD_NOREPEAT, VK_F2);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    ImGui::StyleColorsDark();

    ImGui_ImplWin32_Init(g_Hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    bool prevMenuOpen = g_MenuOpen;
    bool prevClickThrough = g_ClickThrough;
    bool prevF2Down = false;
    ULONGLONG lastHotkeyMs = 0;
    bool done = false;
    ULONGLONG lastTick = GetTickCount64();

    while (!done) {
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (done) break;

        ULONGLONG tickNow = GetTickCount64();
        bool f2Down = (GetAsyncKeyState(VK_F2) & 0x8000) != 0;
        if (f2Down && !prevF2Down && (tickNow - lastHotkeyMs > 200)) {
            lastHotkeyMs = tickNow;
            ToggleMenuAndInputMode();
        }
        prevF2Down = f2Down;

        if (tickNow - lastTick < 16) {
            Sleep(1);
            continue;
        }
        lastTick = tickNow;

        if (!g_OverlayVisible) {
            Sleep(15);
            continue;
        }

        if (g_MenuOpen != prevMenuOpen || g_ClickThrough != prevClickThrough) {
            UpdateClickThroughState();
            prevMenuOpen = g_MenuOpen;
            prevClickThrough = g_ClickThrough;
        }

        bool blurActive = g_MotionBlurEnabled && (g_BlurStrength > 0.001f);
        bool gotNewFrame = blurActive ? CaptureScreenFrame() : false;

        if (blurActive && g_pBlurCB && g_lastSize.cx > 0 && g_lastSize.cy > 0) {
            D3D11_MAPPED_SUBRESOURCE mapped = {};
            if (SUCCEEDED(g_pd3dDeviceContext->Map(g_pBlurCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                BlurParams* params = reinterpret_cast<BlurParams*>(mapped.pData);
                params->strength = g_BlurStrength;
                params->enabled = 1;
                params->texelSizeX = 1.0f / (float)g_lastSize.cx;
                params->texelSizeY = 1.0f / (float)g_lastSize.cy;
                g_pd3dDeviceContext->Unmap(g_pBlurCB, 0);
            }
        }
        else {
            g_hasHistory = false;
        }

        if (blurActive && gotNewFrame && g_pScreenSRV && g_pHistorySRV && g_pAccumRTV) {
            D3D11_VIEWPORT capVp = {};
            capVp.Width = (FLOAT)g_lastSize.cx;
            capVp.Height = (FLOAT)g_lastSize.cy;
            capVp.MinDepth = 0.0f;
            capVp.MaxDepth = 1.0f;
            g_pd3dDeviceContext->RSSetViewports(1, &capVp);
            g_pd3dDeviceContext->OMSetRenderTargets(1, &g_pAccumRTV, nullptr);

            ID3D11ShaderResourceView* srvs[2] = { g_pScreenSRV, g_pHistorySRV };
            g_pd3dDeviceContext->IASetInputLayout(nullptr);
            g_pd3dDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            g_pd3dDeviceContext->VSSetShader(g_pVS, nullptr, 0);
            g_pd3dDeviceContext->PSSetShader(g_pPS, nullptr, 0);
            g_pd3dDeviceContext->PSSetConstantBuffers(0, 1, &g_pBlurCB);
            g_pd3dDeviceContext->PSSetShaderResources(0, 2, srvs);
            g_pd3dDeviceContext->PSSetSamplers(0, 1, &g_pSampler);
            g_pd3dDeviceContext->Draw(4, 0);

            ID3D11ShaderResourceView* nullSRVs[2] = { nullptr, nullptr };
            g_pd3dDeviceContext->PSSetShaderResources(0, 2, nullSRVs);

            g_pd3dDeviceContext->CopyResource(g_pHistoryTex, g_pAccumTex);
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        ImGui::SetNextWindowPos(ImVec2(12.0f, 12.0f), ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.65f);
        ImGuiWindowFlags badgeFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoNav;
        if (ImGui::Begin("##StatusBadge", nullptr, badgeFlags)) {
            ImGui::Text("DX11 Temporal Blur Demo");
            ImGui::Text("Blur: %s (%.2f)", blurActive ? "ON" : "OFF", g_BlurStrength);
            ImGui::Text("Input: %s [F2]", IsClickThroughEffective() ? "CLICK-THROUGH" : "INTERACTIVE");
        }
        ImGui::End();

        if (g_MenuOpen) {
            ImGui::Begin("Demo Controls", &g_MenuOpen);

            if (ImGui::Button(g_MotionBlurEnabled ? "Motion Blur: ON" : "Motion Blur: OFF", ImVec2(180.0f, 28.0f))) {
                g_MotionBlurEnabled = !g_MotionBlurEnabled;
            }

            ImGui::SliderFloat("Blur Strength", &g_BlurStrength, 0.0f, 1.0f, "%.2f");
            ImGui::Separator();

            if (ImGui::Button("Hide Menu & Click-Through (F2)", ImVec2(250.0f, 28.0f))) {
                g_MenuOpen = false;
                g_ClickThrough = true;
                UpdateClickThroughState();
            }

            ImGui::Text("Toggle Menu / Click-Through: [F2]");
            ImGui::Text("Hide / Show Overlay: [Ctrl + Shift + B]");

            if (ImGui::Button("Exit Demo", ImVec2(120.0f, 24.0f))) {
                done = true;
            }
            ImGui::End();
        }

        if (g_MenuOpen != prevMenuOpen || g_ClickThrough != prevClickThrough) {
            UpdateClickThroughState();
            prevMenuOpen = g_MenuOpen;
            prevClickThrough = g_ClickThrough;
        }

        ImGui::Render();

        D3D11_VIEWPORT vp = {};
        vp.Width = (FLOAT)GetSystemMetrics(SM_CXSCREEN);
        vp.Height = (FLOAT)GetSystemMetrics(SM_CYSCREEN);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        g_pd3dDeviceContext->RSSetViewports(1, &vp);
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);

        if (blurActive && g_hasHistory && g_pScreenSRV && g_pHistorySRV) {
            ID3D11ShaderResourceView* srvs[2] = { g_pScreenSRV, g_pHistorySRV };
            g_pd3dDeviceContext->IASetInputLayout(nullptr);
            g_pd3dDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            g_pd3dDeviceContext->VSSetShader(g_pVS, nullptr, 0);
            g_pd3dDeviceContext->PSSetShader(g_pPS, nullptr, 0);
            g_pd3dDeviceContext->PSSetConstantBuffers(0, 1, &g_pBlurCB);
            g_pd3dDeviceContext->PSSetShaderResources(0, 2, srvs);
            g_pd3dDeviceContext->PSSetSamplers(0, 1, &g_pSampler);
            g_pd3dDeviceContext->Draw(4, 0);

            ID3D11ShaderResourceView* nullSRVs[2] = { nullptr, nullptr };
            g_pd3dDeviceContext->PSSetShaderResources(0, 2, nullSRVs);
        }

        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        g_pSwapChain->Present(1, 0);
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    DestroyWindow(g_Hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    return 0;
}