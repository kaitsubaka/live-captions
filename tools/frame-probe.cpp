// frame-probe: a stand-in for a GPU-bound game, to measure how much live-captions makes it stutter.
// Works like an uncapped game: a window with a flip-model swapchain (2560x1440 buffers, shown
// scaled down in a small window), a heavy full-screen pixel shader every frame, Present without
// vsync, and at most one frame queued (frame-latency waitable object, as low-latency games do).
// Every frame time is the interval between the swapchain letting the next frame start, which is
// what PresentMon-style tools report. Prints percentiles and hitches (frames over 2x the median).
// Run it alone, then next to live-captions.
//
//   frame-probe [--seconds N] [--iters N] [--fps-cap N] [--csv PATH] [--gpu-priority 0-3]
// --fps-cap limits the frame rate like an in-game limiter (waits on a high-resolution timer).
// --iters sets the shader cost (higher = heavier frames, lower FPS).
// --gpu-priority sets this process's D3DKMT scheduling class (0 idle, 1 below normal, 2 normal).
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxgi.lib")

static const char* kShader = R"(
cbuffer P : register(b0) { uint iters; float t; float2 pad; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps(float4 pos : SV_Position) : SV_Target {
    float2 p = pos.xy * 0.001 + t;
    float3 c = 0;
    [loop] for (uint i = 0; i < iters; ++i) {   // ALU-heavy, like a lighting pass
        p = float2(sin(p.x * 1.7 + p.y), cos(p.y * 1.3 - p.x)) * 1.01;
        c += abs(float3(p, p.x * p.y)) * 0.01;
    }
    return float4(frac(c), 1);
}
)";

template <class T> void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

static bool g_quit = false;
static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE) { g_quit = true; return 0; }
    return DefWindowProcW(h, m, w, l);
}

int main(int argc, char** argv) {
    double seconds = 60;
    unsigned iters = 1000;
    int gpu_priority = -1;
    double fps_cap = 0;
    std::string csv;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--seconds" && i + 1 < argc) seconds = std::atof(argv[++i]);
        else if (a == "--iters" && i + 1 < argc) iters = static_cast<unsigned>(std::atoi(argv[++i]));
        else if (a == "--csv" && i + 1 < argc) csv = argv[++i];
        else if (a == "--fps-cap" && i + 1 < argc) fps_cap = std::atof(argv[++i]);
        else if (a == "--gpu-priority" && i + 1 < argc) gpu_priority = std::atoi(argv[++i]);
        else { std::puts("frame-probe [--seconds N] [--iters N] [--fps-cap N] [--csv PATH] [--gpu-priority 0-3]"); return 2; }
    }
    if (gpu_priority >= 0) {
        using Fn = LONG(APIENTRY*)(HANDLE, int);
        HMODULE gdi = LoadLibraryW(L"gdi32.dll");
        auto fn = gdi ? reinterpret_cast<Fn>(GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass")) : nullptr;
        std::printf("gpu priority %d: status 0x%08lX\n", gpu_priority, fn ? fn(GetCurrentProcess(), gpu_priority) : -1L);
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"frame-probe";
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"frame-probe (close to stop)", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                40, 40, 640, 360, nullptr, nullptr, wc.hInstance, nullptr);

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, &ctx))) {
        std::puts("D3D11CreateDevice failed");
        return 1;
    }
    IDXGIFactory2* factory = nullptr;
    CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    BOOL tearing = FALSE;
    if (IDXGIFactory5* f5 = nullptr; SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&f5)))) {
        f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing));
        f5->Release();
    }
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = 2560;
    sd.Height = 1440;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc = {1, 0};
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    IDXGISwapChain1* sc1 = nullptr;
    IDXGISwapChain2* sc = nullptr;
    if (FAILED(factory->CreateSwapChainForHwnd(dev, hwnd, &sd, nullptr, nullptr, &sc1)) ||
        FAILED(sc1->QueryInterface(IID_PPV_ARGS(&sc)))) {
        std::puts("swapchain creation failed");
        return 1;
    }
    sc->SetMaximumFrameLatency(1);
    HANDLE frame_ready = sc->GetFrameLatencyWaitableObject();

    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(kShader, std::strlen(kShader), "probe", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsb, &err)) ||
        FAILED(D3DCompile(kShader, std::strlen(kShader), "probe", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psb, &err))) {
        std::printf("shader: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        return 1;
    }
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);

    ID3D11Texture2D* back = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    sc->GetBuffer(0, IID_PPV_ARGS(&back));  // flip-discard in D3D11: buffer 0 is always the current one
    dev->CreateRenderTargetView(back, nullptr, &rtv);

    struct alignas(16) Params { UINT iters; float t; float pad[2]; } params{iters, 0};
    D3D11_BUFFER_DESC bd{sizeof(Params), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
    ID3D11Buffer* cb = nullptr;
    dev->CreateBuffer(&bd, nullptr, &cb);

    D3D11_VIEWPORT vp{0, 0, 2560, 1440, 0, 1};
    LARGE_INTEGER f, t0, prev, now;
    QueryPerformanceFrequency(&f);
    std::vector<double> ms;
    ms.reserve(200000);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const long long period = fps_cap > 0 ? static_cast<long long>(f.QuadPart / fps_cap) : 0;
    long long next_start = 0;
    bool first = true;
    while (!g_quit) {
        WaitForSingleObjectEx(frame_ready, 1000, TRUE);
        if (period && !first) {  // limiter: start frames no faster than the cap
            QueryPerformanceCounter(&now);
            if (long long wait = next_start - now.QuadPart; wait > 0) {
                LARGE_INTEGER due;
                due.QuadPart = -(wait * 10000000 / f.QuadPart);  // relative, 100 ns units
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(timer, INFINITE);
            }
        }
        QueryPerformanceCounter(&now);
        if (period) next_start = (first || now.QuadPart - next_start > period) ? now.QuadPart + period : next_start + period;
        if (first) { t0 = prev = now; first = false; }
        else {
            ms.push_back(double(now.QuadPart - prev.QuadPart) * 1000.0 / f.QuadPart);
            prev = now;
            if (double(now.QuadPart - t0.QuadPart) / f.QuadPart >= seconds) break;
        }
        for (MSG msg; PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE);) { TranslateMessage(&msg); DispatchMessageW(&msg); }

        params.t += 0.001f;
        ctx->UpdateSubresource(cb, 0, nullptr, &params, 0, 0);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, &cb);
        ctx->Draw(3, 0);
        sc->Present(0, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
    }
    if (ms.empty()) { std::puts("no frames"); return 1; }

    if (!csv.empty()) {
        if (FILE* out = std::fopen(csv.c_str(), "w")) {
            for (double v : ms) std::fprintf(out, "%.3f\n", v);
            std::fclose(out);
        }
    }
    std::vector<double> s = ms;
    std::sort(s.begin(), s.end());
    auto pct = [&](double p) { return s[std::min(s.size() - 1, static_cast<size_t>(p * s.size()))]; };
    double med = pct(0.5);
    size_t hitches = std::count_if(ms.begin(), ms.end(), [&](double v) { return v > 2 * med; });
    size_t over33 = std::count_if(ms.begin(), ms.end(), [](double v) { return v > 33.4; });
    double sum = 0;
    for (double v : ms) sum += v;
    std::printf("frames %zu  avg fps %.1f  p50 %.2f ms  p95 %.2f  p99 %.2f  p99.9 %.2f  max %.2f  "
                "hitches(>2x p50) %zu  (>33 ms) %zu\n",
                ms.size(), ms.size() / (sum / 1000), med, pct(0.95), pct(0.99), pct(0.999), s.back(), hitches, over33);

    CloseHandle(timer);
    CloseHandle(frame_ready);
    release(cb); release(rtv); release(back); release(ps); release(vs);
    release(vsb); release(psb); release(err); release(sc); release(sc1); release(factory); release(ctx); release(dev);
    DestroyWindow(hwnd);
    return 0;
}
