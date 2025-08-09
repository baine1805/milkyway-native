// src/main.cpp
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wrl.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <shellapi.h>   // CommandLineToArgvW
#include <stdexcept>
#include <string>
#include <vector>
#include <chrono>
#include <cstdio>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include "d3dx12.h"     // CD3DX12_* helpers
#include <filesystem>   // NEW: for shader path resolution

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "Shell32.lib")

using Microsoft::WRL::ComPtr;

// === Config ===
static const int   kFrameCount = 3;       // triple buffer
static const float kClearColor[4] = { 0.02f, 0.02f, 0.035f, 1.0f };
static const UINT  kPointCount = 4096;    // test draw (will become our gas particles)
static const char* kShaderDir = SHADER_DIR; // from CMake

// === Win32 ===
LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);

// === Helpers ===
struct AdapterPick {
    enum class Pref { Discrete, Integrated };
    Pref pref = Pref::Discrete;
};

std::wstring ToWString(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    if (!w.empty() && w.back() == L'\0') w.pop_back();
    return w;
}
std::string Narrow(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    if (!s.empty() && s.back() == '\0') s.pop_back();
    return s;
}
// --- Runtime path helpers ---
std::wstring ExeDirW() {
  wchar_t buf[MAX_PATH];
  GetModuleFileNameW(nullptr, buf, MAX_PATH);
  std::filesystem::path p(buf);
  return p.parent_path().wstring();
}
std::wstring ShaderFullPath(const std::wstring& filenameW) {
  // 1) prefer: <exe_dir>\shaders\filename
  auto local = std::filesystem::path(ExeDirW()) / L"shaders" / filenameW;
  if (std::filesystem::exists(local)) return local.wstring();
  // 2) fallback: compile-time SHADER_DIR (absolute) + filename
  std::filesystem::path fallback = std::filesystem::path(ToWString(std::string(kShaderDir))) / filenameW;
  return fallback.wstring();
}

// === D3D12 context ===
struct D3D12Context {
    HWND hwnd{};
    UINT width = 1280, height = 720;

    ComPtr<IDXGIFactory7> factory;
    ComPtr<IDXGIAdapter4> adapter;
    ComPtr<ID3D12Device8> device;

    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain4> swapchain;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    UINT rtvStride = 0;
    ComPtr<ID3D12Resource> backbuf[kFrameCount];

    ComPtr<ID3D12CommandAllocator> cmdAlloc[kFrameCount];
    ComPtr<ID3D12GraphicsCommandList6> cmdList;

    ComPtr<ID3D12Fence> fence;
    UINT64 fenceValue = 0;
    HANDLE fenceEvent = NULL;
    UINT frameIndex = 0;

    // Test point SRV + CBV + PSO
    ComPtr<ID3D12RootSignature> gfxRootSig;
    ComPtr<ID3D12PipelineState>  gfxPSO;
    ComPtr<ID3D12Resource>       pointBuffer; // StructuredBuffer<float4> positions (UPLOAD for scaffold)
    ComPtr<ID3D12DescriptorHeap> srvHeap;
    UINT srvStride = 0;
    struct DrawCB { UINT numPoints; float pointScale; float viewport[2]; } drawCB{};
    ComPtr<ID3D12Resource> drawCBUpload;

    // Compute test
    ComPtr<ID3D12RootSignature>  compRootSig;
    ComPtr<ID3D12PipelineState>  compPSO;
    ComPtr<ID3D12Resource>       compBuffer; // DEFAULT UAV the CS writes to
    ComPtr<ID3D12DescriptorHeap> uavHeap;
    UINT uavStride = 0;
    struct SimCB { float dt; float t; float pad[2]; } simCB{};
    ComPtr<ID3D12Resource> simCBUpload;

    // Stats
    std::string adapterName;
    double fps = 0.0;
    double smoothed = 0.0;
    AdapterPick pick;

    void ParseCmdLine() {
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        for (int i = 0; i < argc; i++) {
            std::string arg = Narrow(argv[i]);
            if (arg == "--gpu" && i + 1 < argc) {
                std::string v = Narrow(argv[i + 1]);
                if (v == "integrated") pick.pref = AdapterPick::Pref::Integrated;
                else pick.pref = AdapterPick::Pref::Discrete;
            }
        }
        LocalFree(argv);
    }

    static void ThrowIfFailed(HRESULT hr) {
        if (FAILED(hr)) { char msg[128]; sprintf_s(msg, "HRESULT 0x%08x", hr); throw std::runtime_error(msg); }
    }

    void Create(HWND h) {
        hwnd = h;
        RECT rc; GetClientRect(hwnd, &rc);
        width = rc.right - rc.left; height = rc.bottom - rc.top;

        UINT flags = 0;
#if defined(_DEBUG)
        {
            ComPtr<ID3D12Debug> dbg;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) {
                dbg->EnableDebugLayer();
                flags |= DXGI_CREATE_FACTORY_DEBUG;
            }
        }
#endif
        ThrowIfFailed(CreateDXGIFactory2(flags, IID_PPV_ARGS(&factory)));

        // Pick adapter
        PickAdapter();

        // Create device
        ThrowIfFailed(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&device)));

        // Queue
        D3D12_COMMAND_QUEUE_DESC q{}; q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ThrowIfFailed(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)));

        // Swap chain
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = width; sd.Height = height; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.SampleDesc.Count = 1; sd.BufferCount = kFrameCount;

        ComPtr<IDXGISwapChain1> sc1;
        ThrowIfFailed(factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &sd, nullptr, nullptr, &sc1));
        ThrowIfFailed(sc1.As(&swapchain));
        frameIndex = swapchain->GetCurrentBackBufferIndex();

        // RTV heap
        D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
        rtvDesc.NumDescriptors = kFrameCount;
        rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        ThrowIfFailed(device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap)));
        rtvStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        // Create RTVs
        for (UINT i = 0; i < kFrameCount; i++) {
            ThrowIfFailed(swapchain->GetBuffer(i, IID_PPV_ARGS(&backbuf[i])));
            auto h = CD3DX12_CPU_DESCRIPTOR_HANDLE(rtvHeap->GetCPUDescriptorHandleForHeapStart(), i, rtvStride);
            device->CreateRenderTargetView(backbuf[i].Get(), nullptr, h);
        }

        // Command allocators & list
        for (UINT i = 0; i < kFrameCount; i++)
            ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&cmdAlloc[i])));
        ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, cmdAlloc[frameIndex].Get(), nullptr, IID_PPV_ARGS(&cmdList)));
        cmdList->Close();

        // Fence
        ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
        fenceValue = 1;
        fenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);

        // Create resources/pipelines
        CreatePointBuffer();
        CreateGfxPipeline();
        CreateComputePipeline();

        // Title
        UpdateWindowTitle();
    }

    void Destroy() {
        WaitGPU();
        CloseHandle(fenceEvent);
    }

    void PickAdapter() {
        adapter.Reset();
        ComPtr<IDXGIFactory6> f6; factory.As(&f6);
        const DXGI_GPU_PREFERENCE pref = (pick.pref == AdapterPick::Pref::Discrete)
            ? DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE
            : DXGI_GPU_PREFERENCE_MINIMUM_POWER;

        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter4> a;
            if (FAILED(f6->EnumAdapterByGpuPreference(i, pref, IID_PPV_ARGS(&a)))) break;
            DXGI_ADAPTER_DESC3 desc{};
            a->GetDesc3(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG3_SOFTWARE) continue;
            adapter = a;
            adapterName = Narrow(desc.Description);
            break;
        }
        if (!adapter) {
            // fallback: first hardware adapter
            for (UINT i = 0;; ++i) {
                ComPtr<IDXGIAdapter1> a1;
                if (FAILED(factory->EnumAdapters1(i, &a1))) break;
                DXGI_ADAPTER_DESC1 d1{}; a1->GetDesc1(&d1);
                if (d1.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
                a1.As(&adapter);
                adapterName = Narrow(d1.Description);
                break;
            }
        }
        if (!adapter) throw std::runtime_error("No hardware adapter found");
    }

    // Upload helpers
    template<class T> void UploadToBuffer(ID3D12Resource* dst, const T* src, size_t count) {
        void* ptr = nullptr;
        CD3DX12_RANGE range(0, 0);
        ThrowIfFailed(dst->Map(0, &range, &ptr));
        std::memcpy(ptr, src, count * sizeof(T));
        dst->Unmap(0, nullptr);
    }

    void CreatePointBuffer() {
        // Allocate an UPLOAD buffer with positions in clip space (-1..1) just to see something.
        // Later we convert to world-kpc and proper camera.
        CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_UPLOAD);
        auto resDesc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(float) * 4 * kPointCount);
        ThrowIfFailed(device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &resDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&pointBuffer)));

        std::vector<float> pos(4 * kPointCount);
        for (UINT i = 0; i < kPointCount; i++) {
            float x = (float(rand()) / RAND_MAX) * 2.f - 1.f;
            float y = (float(rand()) / RAND_MAX) * 2.f - 1.f;
            float z = 0.0f;
            pos[4 * i + 0] = x; pos[4 * i + 1] = y; pos[4 * i + 2] = z; pos[4 * i + 3] = 1.f;
        }
        UploadToBuffer(pointBuffer.Get(), pos.data(), pos.size());

        // CB upload (draw params)
        CD3DX12_RESOURCE_DESC cbDesc = CD3DX12_RESOURCE_DESC::Buffer(256);
        ThrowIfFailed(device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &cbDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&drawCBUpload)));
    }

    ComPtr<ID3DBlob> Compile(const std::wstring& fileNameOnly, const std::string& entry, const std::string& target){
  std::wstring full = ShaderFullPath(fileNameOnly);

  UINT flags = D3DCOMPILE_ENABLE_STRICTNESS;
#if defined(_DEBUG)
  flags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif
  ComPtr<ID3DBlob> bytecode, errors;
  HRESULT hr = D3DCompileFromFile(full.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
    entry.c_str(), target.c_str(), flags, 0, &bytecode, &errors);

  if (FAILED(hr)){
    std::string msg = "Failed to compile shader:\n  " + Narrow(full.c_str()) +
                      "\nEntry: " + entry + "  Target: " + target + "\n\n";
    if (errors) msg += std::string((char*)errors->GetBufferPointer(), errors->GetBufferSize());
    MessageBoxA(nullptr, msg.c_str(), "MilkyWay Native - Shader Error", MB_ICONERROR | MB_OK);
    throw std::runtime_error("Shader compile failed");
  }
  return bytecode;
}


    void CreateGfxPipeline() {
        // Root: b0 (CB), t0 (SRV positions)
        CD3DX12_ROOT_PARAMETER1 params[2]{};
        params[0].InitAsConstantBufferView(0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_NONE, D3D12_SHADER_VISIBILITY_VERTEX);
        params[1].InitAsShaderResourceView(0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_NONE, D3D12_SHADER_VISIBILITY_VERTEX);

        CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC rsDesc;
        rsDesc.Init_1_1(_countof(params), params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);

        ComPtr<ID3DBlob> rsBlob, rsErr;
        ThrowIfFailed(D3D12SerializeVersionedRootSignature(&rsDesc, &rsBlob, &rsErr));
        ThrowIfFailed(device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRootSig)));

		auto vs = Compile(L"particle_vs.hlsl", "main", "vs_5_1");
		auto ps = Compile(L"particle_ps.hlsl", "main", "ps_5_1");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = gfxRootSig.Get();
        pso.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
        pso.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        pso.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
        pso.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
        pso.DepthStencilState.DepthEnable = FALSE;
        pso.DepthStencilState.StencilEnable = FALSE;
        pso.SampleMask = UINT_MAX;
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pso.SampleDesc.Count = 1;
        ThrowIfFailed(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&gfxPSO)));

        // SRV heap for positions
        D3D12_DESCRIPTOR_HEAP_DESC srvDesc{};
        srvDesc.NumDescriptors = 1;
        srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ThrowIfFailed(device->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&srvHeap)));
        srvStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        // Create SRV for pointBuffer (Structured)
        D3D12_SHADER_RESOURCE_VIEW_DESC srd{};
        srd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srd.Format = DXGI_FORMAT_UNKNOWN;
        srd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srd.Buffer.StructureByteStride = sizeof(float) * 4;
        srd.Buffer.NumElements = kPointCount;
        srd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
        auto srvHandle = srvHeap->GetCPUDescriptorHandleForHeapStart();
        device->CreateShaderResourceView(pointBuffer.Get(), &srd, srvHandle);
    }

    void CreateComputePipeline() {
        // Root: u0 (UAV buffer), b0 (SimCB)
        CD3DX12_ROOT_PARAMETER1 params[2]{};
        params[0].InitAsUnorderedAccessView(0); // u0
        params[1].InitAsConstantBufferView(0);  // b0

        CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC rsDesc;
        rsDesc.Init_1_1(_countof(params), params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE);
        ComPtr<ID3DBlob> rsBlob, rsErr;
        ThrowIfFailed(D3D12SerializeVersionedRootSignature(&rsDesc, &rsBlob, &rsErr));
        ThrowIfFailed(device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&compRootSig)));

        auto cs = Compile(L"integrate_cs.hlsl", "main", "cs_5_1");

        D3D12_COMPUTE_PIPELINE_STATE_DESC cso{};
        cso.pRootSignature = compRootSig.Get();
        cso.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
        ThrowIfFailed(device->CreateComputePipelineState(&cso, IID_PPV_ARGS(&compPSO)));

        // DEFAULT heap UAV that compute writes to
        {
            CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
            auto desc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(float) * 4 * kPointCount, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            ThrowIfFailed(device->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&compBuffer)));
        }
        // Sim CB upload buffer
        {
            CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_UPLOAD);
            auto desc = CD3DX12_RESOURCE_DESC::Buffer(256);
            ThrowIfFailed(device->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&simCBUpload)));
        }

        // UAV heap (not shader visible; we bind via root UAV)
        D3D12_DESCRIPTOR_HEAP_DESC uavDesc{};
        uavDesc.NumDescriptors = 1;
        uavDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        uavDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        ThrowIfFailed(device->CreateDescriptorHeap(&uavDesc, IID_PPV_ARGS(&uavHeap)));

        // Initialize compBuffer from pointBuffer once
        {
            // Read initial data from UPLOAD pointBuffer
            std::vector<float> init(4 * kPointCount);
            void* ptr = nullptr;
            CD3DX12_RANGE r(0, 0);
            pointBuffer->Map(0, &r, &ptr);
            std::memcpy(init.data(), ptr, init.size() * sizeof(float));
            pointBuffer->Unmap(0, nullptr);

            // Upload to DEFAULT compBuffer
            ComPtr<ID3D12Resource> staging;
            CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_UPLOAD);
            auto desc = CD3DX12_RESOURCE_DESC::Buffer(init.size() * sizeof(float));
            ThrowIfFailed(device->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staging)));

            void* uptr = nullptr;
            staging->Map(0, &r, &uptr);
            std::memcpy(uptr, init.data(), init.size() * sizeof(float));
            staging->Unmap(0, nullptr);

            // schedule GPU copy
            ThrowIfFailed(cmdAlloc[frameIndex]->Reset());
            ThrowIfFailed(cmdList->Reset(cmdAlloc[frameIndex].Get(), nullptr));
            cmdList->CopyResource(compBuffer.Get(), staging.Get());
            ThrowIfFailed(cmdList->Close());
            ID3D12CommandList* lists[] = { cmdList.Get() };
            queue->ExecuteCommandLists(1, lists);
            WaitGPU();
        }
    }

    void WaitGPU() {
        const UINT64 v = fenceValue;
        ThrowIfFailed(queue->Signal(fence.Get(), v));
        fenceValue++;
        if (fence->GetCompletedValue() < v) {
            ThrowIfFailed(fence->SetEventOnCompletion(v, fenceEvent));
            WaitForSingleObject(fenceEvent, INFINITE);
        }
    }

    void UpdateWindowTitle() {
        std::wstring w = L"MilkyWay Native • " + ToWString(adapterName) + L" • FPS: " + ToWString(std::to_string(int(smoothed + 0.5)));
        SetWindowTextW(hwnd, w.c_str());
    }

    void Resize(UINT w, UINT h) {
        if (w == 0 || h == 0) return;
        WaitGPU();
        for (UINT i = 0; i < kFrameCount; i++) backbuf[i].Reset();

        DXGI_SWAP_CHAIN_DESC scd{};
        swapchain->GetDesc(&scd);
        ThrowIfFailed(swapchain->ResizeBuffers(kFrameCount, w, h, scd.BufferDesc.Format, scd.Flags));
        frameIndex = swapchain->GetCurrentBackBufferIndex();

        for (UINT i = 0; i < kFrameCount; i++) {
            ThrowIfFailed(swapchain->GetBuffer(i, IID_PPV_ARGS(&backbuf[i])));
            auto hdl = CD3DX12_CPU_DESCRIPTOR_HANDLE(rtvHeap->GetCPUDescriptorHandleForHeapStart(), i, rtvStride);
            device->CreateRenderTargetView(backbuf[i].Get(), nullptr, hdl);
        }
        width = w; height = h;
    }

    void RecreateFor(AdapterPick::Pref pref) {
        pick.pref = pref;
        // Destroy and recreate device/swapchain with new adapter
        WaitGPU();
        for (auto& r : backbuf) r.Reset();
        queue.Reset(); swapchain.Reset(); rtvHeap.Reset();
        for (auto& a : cmdAlloc) a.Reset();
        cmdList.Reset(); fence.Reset();
        gfxRootSig.Reset(); gfxPSO.Reset(); srvHeap.Reset(); pointBuffer.Reset(); drawCBUpload.Reset();
        compRootSig.Reset(); compPSO.Reset(); compBuffer.Reset(); uavHeap.Reset(); simCBUpload.Reset();
        device.Reset(); adapter.Reset();

        Create(hwnd);
    }

    void Frame() {
        static auto t0 = std::chrono::high_resolution_clock::now();
        auto t1 = std::chrono::high_resolution_clock::now();
        double dt = std::chrono::duration<double>(t1 - t0).count();
        t0 = t1;

        fps = 1.0 / std::max(1e-6, dt);
        smoothed = 0.90 * smoothed + 0.10 * fps;

        // Update CBs
        drawCB.numPoints = kPointCount;
        drawCB.pointScale = 3.0f;
        drawCB.viewport[0] = float(width);
        drawCB.viewport[1] = float(height);
        {
            void* ptr = nullptr; CD3DX12_RANGE r(0, 0);
            drawCBUpload->Map(0, &r, &ptr); std::memcpy(ptr, &drawCB, sizeof(drawCB)); drawCBUpload->Unmap(0, nullptr);
        }
        static float tSim = 0.f; tSim += float(dt);
        simCB.dt = float(dt);
        simCB.t = tSim;
        {
            void* ptr = nullptr; CD3DX12_RANGE r(0, 0);
            simCBUpload->Map(0, &r, &ptr); std::memcpy(ptr, &simCB, sizeof(simCB)); simCBUpload->Unmap(0, nullptr);
        }

        // Record commands
        ThrowIfFailed(cmdAlloc[frameIndex]->Reset());
        ThrowIfFailed(cmdList->Reset(cmdAlloc[frameIndex].Get(), nullptr));

        // --- Compute pass (placeholder) ---
        {
            cmdList->SetComputeRootSignature(compRootSig.Get());
            cmdList->SetPipelineState(compPSO.Get());

            // Bind root UAV u0 to compBuffer and b0 to SimCB
            cmdList->SetComputeRootUnorderedAccessView(0, compBuffer->GetGPUVirtualAddress());
            cmdList->SetComputeRootConstantBufferView(1, simCBUpload->GetGPUVirtualAddress());

            UINT groups = (kPointCount + 255) / 256;
            cmdList->Dispatch(groups, 1, 1);
        }

        // --- Render pass ---
        {
            auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(
                backbuf[frameIndex].Get(),
                D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
            cmdList->ResourceBarrier(1, &barrier);

            auto rtv = CD3DX12_CPU_DESCRIPTOR_HANDLE(rtvHeap->GetCPUDescriptorHandleForHeapStart(), frameIndex, rtvStride);
            cmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cmdList->ClearRenderTargetView(rtv, kClearColor, 0, nullptr);

            // Set pipeline & root
            ID3D12DescriptorHeap* heaps[] = { srvHeap.Get() };
            cmdList->SetDescriptorHeaps(1, heaps);
            cmdList->SetGraphicsRootSignature(gfxRootSig.Get());
            cmdList->SetPipelineState(gfxPSO.Get());

            D3D12_VIEWPORT vp{ 0.f,0.f, float(width), float(height), 0.f, 1.f };
            D3D12_RECT sc{ 0,0, LONG(width), LONG(height) };
            cmdList->RSSetViewports(1, &vp);
            cmdList->RSSetScissorRects(1, &sc);

            // Root params: b0 (CB), t0 (SRV)
            cmdList->SetGraphicsRootConstantBufferView(0, drawCBUpload->GetGPUVirtualAddress());
            auto srvGPU = srvHeap->GetGPUDescriptorHandleForHeapStart();
            cmdList->SetGraphicsRootDescriptorTable(1, srvGPU);

            // Draw N points (no VB; VS indexes into SRV using SV_VertexID)
            cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
            cmdList->DrawInstanced(kPointCount, 1, 0, 0);

            barrier = CD3DX12_RESOURCE_BARRIER::Transition(
                backbuf[frameIndex].Get(),
                D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
            cmdList->ResourceBarrier(1, &barrier);
        }

        ThrowIfFailed(cmdList->Close());
        ID3D12CommandList* lists[] = { cmdList.Get() };
        queue->ExecuteCommandLists(1, lists);

        ThrowIfFailed(swapchain->Present(1, 0));
        MoveToNextFrame();

        // Update title occasionally
        static double acc = 0; acc += dt; if (acc > 0.25) { acc = 0; UpdateWindowTitle(); }
    }

    void MoveToNextFrame() {
        const UINT64 v = fenceValue;
        ThrowIfFailed(queue->Signal(fence.Get(), v));
        fenceValue++;

        frameIndex = swapchain->GetCurrentBackBufferIndex();
        if (fence->GetCompletedValue() < v) {
            ThrowIfFailed(fence->SetEventOnCompletion(v, fenceEvent));
            WaitForSingleObject(fenceEvent, INFINITE);
        }
    }
};

// Global context
static D3D12Context gCtx;

// === WinMain ===
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow){
  try {
    WNDCLASSW wc{}; wc.lpfnWndProc = WndProc; wc.hInstance = hInst;
    wc.lpszClassName = L"MilkyWayNativeWindow"; wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"MilkyWay Native", WS_OVERLAPPEDWINDOW|WS_VISIBLE,
      CW_USEDEFAULT, CW_USEDEFAULT, 1280, 720, nullptr, nullptr, hInst, nullptr);

    gCtx.ParseCmdLine();
    gCtx.Create(hwnd);
    ShowWindow(hwnd, nCmdShow);

    MSG msg{};
    while (msg.message != WM_QUIT){
      if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)){
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      } else {
        gCtx.Frame();
      }
    }
    gCtx.Destroy();
    return 0;
  } catch (const std::exception& e){
    MessageBoxA(nullptr, e.what(), "MilkyWay Native - Fatal Error", MB_ICONERROR | MB_OK);
    return -1;
  } catch (...) {
    MessageBoxA(nullptr, "Unknown error", "MilkyWay Native - Fatal Error", MB_ICONERROR | MB_OK);
    return -1;
  }
}

// Minimal menu to switch adapters at runtime (recreates device)
void CreateAppMenu(HWND hwnd) {
    HMENU hMenu = CreateMenu();
    HMENU hAdapter = CreatePopupMenu();
    AppendMenuW(hAdapter, MF_STRING, 1001, L"Use DISCRETE GPU");
    AppendMenuW(hAdapter, MF_STRING, 1002, L"Use INTEGRATED GPU");
    AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)hAdapter, L"Adapter");
    SetMenu(hwnd, hMenu);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: CreateAppMenu(hwnd); return 0;
    case WM_SIZE:   if (wParam != SIZE_MINIMIZED) gCtx.Resize(LOWORD(lParam), HIWORD(lParam)); return 0;
    case WM_COMMAND:
        if (LOWORD(wParam) == 1001) { gCtx.RecreateFor(AdapterPick::Pref::Discrete); }
        if (LOWORD(wParam) == 1002) { gCtx.RecreateFor(AdapterPick::Pref::Integrated); }
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}