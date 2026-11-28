// ReXNative renderer: D3D12 device, frame command lists, swapchain and the debug
// window.
#include "d3d12_device.h"
#include "debug_tools.h"

#include "clock.h"
#include "gpu_timer.h"
#include "log.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <simde/x86/sse.h>

#include <algorithm>
#include <atomic>
#include <iterator>
#include <string>
#include <condition_variable>
#include <cwchar>
#include <mutex>
#include <utility>
#include <vector>

REXCVAR_DEFINE_BOOL(rexnative_gpu_serialize, false, "ReXNative",
                    "Debug: wait for the GPU at the end of every frame, so no frame is in flight "
                    "while the next one is recorded (slow)");
REXCVAR_DEFINE_BOOL(
    rexnative_hdr, true, "ReXNative",
    "HDR10 output when the display is in HDR mode: the highlights the game renders above "
    "SDR white, which its front buffer clips, reach the screen");
REXCVAR_DEFINE_INT32(rexnative_hdr_peak_nits, 0, "ReXNative",
                     "HDR output: the peak luminance in nits the image is fitted to; 0: the "
                     "display's, or 1000 when it reports none");
REXCVAR_DEFINE_BOOL(rexnative_d3d12_debug, false, "ReXNative",
                    "Debug: the D3D12 debug layer's errors and warnings on the native renderer's "
                    "device go to the log (the first 64); with --gpu.d3d12.debug=true, which "
                    "turns the layer on before ReXGlue's device (slow)");
REXCVAR_DEFINE_BOOL(rexnative_dred, false, "ReXNative",
                    "Debug: D3D12 DRED (auto-breadcrumbs and page-fault data) on the native "
                    "renderer's device; when the GPU removes it (a hang, TDR, or a fault) the last "
                    "commands each command list completed and the faulting address are logged");

namespace rexnative {

namespace {
constexpr UINT_PTR kTitleTimer = 1;
const wchar_t kClassName[] = L"rexnative_debug";
}  // namespace

namespace {

// D3D12_AUTO_BREADCRUMB_OP names (d3d12.h order).
const char* BreadcrumbOpName(D3D12_AUTO_BREADCRUMB_OP op) {
  static constexpr const char* kNames[] = {
      "SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced",
      "ExecuteIndirect", "Dispatch", "CopyBufferRegion", "CopyTextureRegion", "CopyResource",
      "CopyTiles", "ResolveSubresource", "ClearRenderTargetView", "ClearUnorderedAccessView",
      "ClearDepthStencilView", "ResourceBarrier", "ExecuteBundle", "Present", "ResolveQueryData",
      "BeginSubmission", "EndSubmission", "DecodeFrame", "ProcessFrames",
      "AtomicCopyBufferUint", "AtomicCopyBufferUint64", "ResolveSubresourceRegion",
      "WriteBufferImmediate", "DecodeFrame1", "SetProtectedResourceSession", "DecodeFrame2",
      "ProcessFrames1", "BuildRaytracingAccelerationStructure",
      "EmitRaytracingAccelerationStructurePostbuildInfo", "CopyRaytracingAccelerationStructure",
      "DispatchRays", "InitializeMetaCommand", "ExecuteMetaCommand", "EstimateMotion",
      "ResolveMotionVectorHeap", "SetPipelineState1", "InitializeExtensionCommand",
      "ExecuteExtensionCommand", "DispatchMesh", "EncodeFrame", "ResolveEncoderOutputMetadata",
      "Barrier", "BeginCommandList", "DispatchGraph", "SetProgram"};
  return uint32_t(op) < std::size(kNames) ? kNames[op] : "?";
}

std::string Narrow(const wchar_t* w) {
  std::string s;
  for (; w && *w; ++w) s += *w < 128 ? char(*w) : '?';
  return s;
}

// Windows' "SDR content brightness" (Settings > Display > HDR) for the display whose GDI name is
// given: the luminance in nits it shows SDR white at while in HDR mode, so 1.0 here looks as an
// SDR game does on that display. 0 where it is not known (Wine has no such query).
float SdrWhiteNits(const wchar_t* gdi_name) {
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  LONG result = ERROR_INSUFFICIENT_BUFFER;
  for (int tries = 0; tries < 4 && result == ERROR_INSUFFICIENT_BUFFER; ++tries) {
    UINT32 path_count = 0, mode_count = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) !=
        ERROR_SUCCESS)
      return 0.0f;
    paths.resize(path_count);
    modes.resize(mode_count);
    result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count,
                                modes.data(), nullptr);
    paths.resize(path_count);
  }
  if (result != ERROR_SUCCESS) return 0.0f;
  for (const DISPLAYCONFIG_PATH_INFO& path : paths) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME source = {};
    source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    source.header.size = sizeof(source);
    source.header.adapterId = path.sourceInfo.adapterId;
    source.header.id = path.sourceInfo.id;
    if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
        std::wcscmp(source.viewGdiDeviceName, gdi_name) != 0)
      continue;
    DISPLAYCONFIG_SDR_WHITE_LEVEL white = {};
    white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
    white.header.size = sizeof(white);
    white.header.adapterId = path.targetInfo.adapterId;
    white.header.id = path.targetInfo.id;
    // In thousandths of 80 nits (the scRGB 1.0).
    if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel)
      return float(white.SDRWhiteLevel) * 80.0f / 1000.0f;
  }
  return 0.0f;
}

}  // namespace

void LogDeviceRemoved(ID3D12Device* device) {
  static std::atomic<bool> logged{false};
  if (!device || logged.exchange(true)) return;
  const HRESULT reason = device->GetDeviceRemovedReason();
  REXLOG_ERROR("ReXNative DRED: device removed, reason {:08X}{}", uint32_t(reason),
               REXCVAR_GET(rexnative_dred) ? "" : " (run with --rexnative_dred for details)");
  ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
  if (!REXCVAR_GET(rexnative_dred) || FAILED(device->QueryInterface(IID_PPV_ARGS(&dred)))) return;
  D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 crumbs = {};
  const HRESULT got = dred->GetAutoBreadcrumbsOutput1(&crumbs);
  if (FAILED(got)) REXLOG_ERROR("ReXNative DRED: no breadcrumbs ({:08X})", uint32_t(got));
  if (SUCCEEDED(got)) {
    uint32_t lists = 0, unfinished = 0;
    for (const D3D12_AUTO_BREADCRUMB_NODE1* n = crumbs.pHeadAutoBreadcrumbNode; n; n = n->pNext) {
      const uint32_t count = n->BreadcrumbCount;
      const uint32_t last = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
      ++lists;
      if (last >= count) continue;  // this list finished
      ++unfinished;
      REXLOG_ERROR("ReXNative DRED: list '{}' on queue '{}': {} of {} operations completed",
                   Narrow(n->pCommandListDebugNameW), Narrow(n->pCommandQueueDebugNameW), last,
                   count);
      const uint32_t from = last > 8 ? last - 8 : 0, to = std::min(count, last + 8);
      for (uint32_t i = from; i < to && n->pCommandHistory; ++i)
        REXLOG_ERROR("ReXNative DRED:   {} {:4} {}", i == last ? "->" : "  ", i,
                     BreadcrumbOpName(n->pCommandHistory[i]));
      for (uint32_t c = 0; c < n->BreadcrumbContextsCount && n->pBreadcrumbContexts; ++c) {
        const D3D12_DRED_BREADCRUMB_CONTEXT& ctx = n->pBreadcrumbContexts[c];
        if (ctx.BreadcrumbIndex + 8 >= last && ctx.BreadcrumbIndex <= last + 8)
          REXLOG_ERROR("ReXNative DRED:   context at {}: {}", ctx.BreadcrumbIndex,
                       Narrow(ctx.pContextString));
      }
    }
    // Every list of this device finished: the GPU hung on work of another device in the process
    // (the Xenos plugin's), not on the native renderer's.
    REXLOG_ERROR("ReXNative DRED: {} command list(s) recorded on this device, {} not finished{}",
                 lists, unfinished,
                 unfinished || !lists ? "" : ": the hang is in another device's work (Xenos plugin?)");
  }
  D3D12_DRED_PAGE_FAULT_OUTPUT1 fault = {};
  if (SUCCEEDED(dred->GetPageFaultAllocationOutput1(&fault)) && fault.PageFaultVA) {
    REXLOG_ERROR("ReXNative DRED: page fault at GPU address {:016X}", uint64_t(fault.PageFaultVA));
    for (const D3D12_DRED_ALLOCATION_NODE1* a = fault.pHeadExistingAllocationNode; a; a = a->pNext)
      REXLOG_ERROR("ReXNative DRED:   live allocation there: '{}'", Narrow(a->ObjectNameW));
    for (const D3D12_DRED_ALLOCATION_NODE1* a = fault.pHeadRecentFreedAllocationNode; a;
         a = a->pNext)
      REXLOG_ERROR("ReXNative DRED:   recently freed there: '{}'", Narrow(a->ObjectNameW));
  }
}

bool Failed(HRESULT hr, const char* what) {
  if (SUCCEEDED(hr)) return false;
  REXLOG_ERROR("ReXNative: {} failed: HRESULT {:08X}", what, uint32_t(hr));
  return true;
}

bool CreateBuffer(ID3D12Device* device, D3D12_HEAP_TYPE type, uint64_t size,
                  D3D12_RESOURCE_STATES state, const char* what, ComPtr<ID3D12Resource>* out) {
  const D3D12_HEAP_PROPERTIES heap = {type};
  const D3D12_RESOURCE_DESC desc = BufferDesc(size);
  return !Failed(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                 IID_PPV_ARGS(out->ReleaseAndGetAddressOf())),
                 what);
}

pD3DCompile D3DCompiler() {
  static const pD3DCompile compile = [] {
    const HMODULE dll = LoadLibraryW(L"d3dcompiler_47.dll");
    const auto fn =
        dll ? reinterpret_cast<pD3DCompile>(GetProcAddress(dll, "D3DCompile")) : nullptr;
    if (!fn) REXLOG_ERROR("ReXNative: d3dcompiler_47.dll / D3DCompile not found");
    return fn;
  }();
  return compile;
}

D3D12Device::~D3D12Device() {
  WaitIdle();
  stream_.Stop();
  if (HWND h = hwnd_.load()) PostMessageW(h, WM_CLOSE, 1, 0);
  if (window_thread_.joinable()) window_thread_.join();
}

LRESULT CALLBACK D3D12Device::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  auto* self = reinterpret_cast<D3D12Device*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;  // the swapchain covers the client area
    case WM_TIMER:
      if (self && wp == kTitleTimer) {
        wchar_t title[96];
        std::swprintf(title, 96, L"ReXNative (debug) - frame %llu",
                      (unsigned long long)self->title_frame_.load(std::memory_order_relaxed));
        SetWindowTextW(hwnd, title);
      }
      return 0;
    case WM_CLOSE:
      // The window lives as long as the renderer: the user's close button is ignored, the
      // destructor's WM_CLOSE (wp == 1) destroys it.
      if (wp == 1) DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
    default:
      return DefWindowProcW(hwnd, msg, wp, lp);
  }
}

bool D3D12Device::CreateWindowThread(const wchar_t* title) {
  std::mutex m;
  std::condition_variable cv;
  bool done = false;
  window_thread_ = std::thread([&, title] {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW (no UNICODE here)
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);
    RECT r = {0, 0, LONG(width_), LONG(height_)};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    // The debug window is owned by a hidden window, so it never becomes the process's "main
    // window" (.NET MainWindowHandle: unowned and visible), which input scripts focus and send
    // keys to. It never activates
    // either: a window manager that focuses the newest window (gamescope) would otherwise hand
    // it the game's keyboard input (Wine activates a window on WM_TAKE_FOCUS unless it is
    // WS_EX_NOACTIVATE).
    HWND owner =
        CreateWindowExW(0, kClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    HWND hwnd = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_NOACTIVATE, kClassName, title,
                                WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
                                r.bottom - r.top, owner, nullptr, inst, nullptr);
    if (hwnd) {
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
      ShowWindow(hwnd, SW_SHOWNOACTIVATE);
      SetTimer(hwnd, kTitleTimer, 500, nullptr);
    }
    {
      // Notified under the lock: once it sees done, the waiter returns and destroys cv.
      std::lock_guard lock(m);
      hwnd_.store(hwnd);
      done = true;
      cv.notify_one();
    }
    if (!hwnd) return;
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    hwnd_.store(nullptr);
  });
  std::unique_lock lock(m);
  cv.wait(lock, [&] { return done; });
  if (!hwnd_.load()) {
    REXLOG_ERROR("ReXNative: CreateWindowExW failed ({})", GetLastError());
    return false;
  }
  return true;
}

bool D3D12Device::Initialize(uint32_t width, uint32_t height, const wchar_t* title,
                             HWND game_window) {
  width_ = width;
  height_ = height;
  game_window_ = game_window;
  // RenderDoc, when asked for, before the factory and the device it is to capture.
  dbg::Initialize();
  if (Failed(CreateDXGIFactory2(0, IID_PPV_ARGS(factory_.ReleaseAndGetAddressOf())),
             "CreateDXGIFactory2"))
    return false;
  ComPtr<IDXGIAdapter1> adapter;
  if (Failed(factory_->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                  IID_PPV_ARGS(adapter.GetAddressOf())),
             "EnumAdapterByGpuPreference"))
    return false;
  if (REXCVAR_GET(rexnative_dred)) {
    // Process-wide, for the devices created from here on (the Xenos plugin's is older).
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> dred;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred)))) {
      dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
      dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
      dred->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
      REXLOG_INFO("ReXNative: D3D12 DRED on (breadcrumbs, page faults)");
    } else {
      REXLOG_WARN("ReXNative: --rexnative_dred: no DRED settings interface");
    }
  }
  // The debug layer must be on before the process's first D3D12 device: enabled now, after
  // ReXGlue's Xenos driver made its own, it would remove that device. ReXGlue's gpu.d3d12.debug
  // turns it on in time; here its messages for this device are logged.
  bool debug_layer = REXCVAR_GET(rexnative_d3d12_debug);
  if (debug_layer && rex::cvar::GetFlagByName("gpu.d3d12.debug") != "true") {
    REXLOG_WARN("ReXNative: --rexnative_d3d12_debug needs --gpu.d3d12.debug=true too (the layer "
                "must be on before ReXGlue's device): no debug layer");
    debug_layer = false;
  }
  if (Failed(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                               IID_PPV_ARGS(device_.ReleaseAndGetAddressOf())),
             "D3D12CreateDevice"))
    return false;
  if (debug_layer) {
    ComPtr<ID3D12InfoQueue1> queue;
    DWORD cookie = 0;
    if (SUCCEEDED(device_.As(&queue)))
      queue->RegisterMessageCallback(
          [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id,
             LPCSTR text, void*) {
            static std::atomic<uint32_t> logged{0};
            // 1328: a buffer's initial state ignored (every buffer ReXNative creates).
            if (severity > D3D12_MESSAGE_SEVERITY_WARNING || int(id) == 1328 ||
                logged.fetch_add(1) >= 64)
              return;
            REXLOG_WARN("ReXNative D3D12 debug: {} {}: {}",
                        severity <= D3D12_MESSAGE_SEVERITY_ERROR ? "error" : "warning", int(id),
                        text ? text : "");
          },
          D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
  }
  DXGI_ADAPTER_DESC1 ad = {};
  adapter->GetDesc1(&ad);
  gpu_vendor_.store(ad.VendorId, std::memory_order_relaxed);
  char name[128] = {};
  WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);

  // The Xenos plugin's priority (d3d12_provider.cpp): its queue still submits at every guest
  // swap, and vkd3d-proton submits a queue's lists one at a time, each after the last finished,
  // while a queue of higher priority is active (staggered submissions, command.c).
  constexpr D3D12_COMMAND_QUEUE_PRIORITY kPriorities[] = {
      D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, D3D12_COMMAND_QUEUE_PRIORITY_HIGH,
      D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME};
  D3D12_COMMAND_QUEUE_DESC qd = {};
  qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  qd.Priority = kPriorities[std::clamp(std::atoi(rex::cvar::GetFlagByName("gpu.d3d12_queue_priority").c_str()), 0, 2)];
  HRESULT hr = device_->CreateCommandQueue(&qd, IID_PPV_ARGS(queue_.GetAddressOf()));
  // Realtime needs a privilege; the plugin falls back to high without it.
  if (FAILED(hr) && qd.Priority == D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME) {
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    hr = device_->CreateCommandQueue(&qd, IID_PPV_ARGS(queue_.GetAddressOf()));
  }
  if (Failed(hr, "CreateCommandQueue")) return false;
  queue_->SetName(L"rexnative queue");
  if (Failed(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence_.GetAddressOf())),
             "CreateFence") ||
      Failed(
          device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(idle_fence_.GetAddressOf())),
          "CreateFence(idle)"))
    return false;
  fence_event_ = CreateAutoResetEvent();
  stream_event_ = CreateAutoResetEvent();
  idle_event_ = CreateAutoResetEvent();
  if (!fence_event_ || !stream_event_ || !idle_event_) {
    REXLOG_ERROR("ReXNative: CreateEvent failed: error {}", GetLastError());
    return false;
  }
  for (auto& a : allocators_)
    if (Failed(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                               IID_PPV_ARGS(a.GetAddressOf())),
               "CreateCommandAllocator"))
      return false;
  if (Failed(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0].Get(),
                                        nullptr, IID_PPV_ARGS(list_.GetAddressOf())),
             "CreateCommandList"))
    return false;
  list_->SetName(L"rexnative frame");
  stream_.Start(list_.Get(), L"ReXNative list");
  if (!CreateBusyTimer()) return false;
  StampBusy();

  BOOL tearing = FALSE;
  factory_->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing));
  tearing_ = tearing != FALSE;
  swapchain_flags_ = (tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0) |
                     (latency_waitable_ ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0);
  D3D12_DESCRIPTOR_HEAP_DESC hd = {};
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  hd.NumDescriptors = kBackBuffers + 1;  // and the held image's
  if (Failed(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(rtv_heap_.GetAddressOf())),
             "CreateDescriptorHeap(RTV)"))
    return false;
  rtv_stride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  if (!game_window_ && !(CreateWindowThread(title) && CreateSwapchain(hwnd_.load()))) return false;
  REXLOG_INFO("ReXNative: D3D12 on {} (feature level 11_0+), presenting into the {}, tearing {}",
              name, game_window_ ? "game window" : "debug window", tearing_ ? "on" : "off");
  return true;
}

bool D3D12Device::AttachSwapchain(bool quiet) {
  stream_.Sync();  // the swapchain is made on the queue the stream's thread submits to
  RECT r = {};
  GetClientRect(game_window_, &r);
  width_ = uint32_t((std::max)(LONG(64), r.right - r.left));
  height_ = uint32_t((std::max)(LONG(64), r.bottom - r.top));
  if (!CreateSwapchain(game_window_, quiet)) return false;
  REXLOG_INFO("ReXNative: swapchain {}x{} in the game window", width_, height_);
  return true;
}

void D3D12Device::DetachSwapchain() {
  WaitIdle();
  for (auto& b : back_buffers_) b.Reset();
  held_image_.Reset();
  swapchain_.Reset();
  REXLOG_INFO("ReXNative: swapchain released");
}

bool D3D12Device::CreateSwapchain(HWND hwnd, bool quiet) {
  DXGI_SWAP_CHAIN_DESC1 sd = {};
  sd.Width = width_;
  sd.Height = height_;
  sd.Format = REXCVAR_GET(rexnative_hdr) ? kHdrBackBufferFormat : kBackBufferFormat;
  sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.BufferCount = kBackBuffers;
  sd.Scaling = DXGI_SCALING_STRETCH;
  sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
  sd.Flags = swapchain_flags_;
  ComPtr<IDXGISwapChain1> sc1;
  const HRESULT created =
      factory_->CreateSwapChainForHwnd(queue_.Get(), hwnd, &sd, nullptr, nullptr, sc1.GetAddressOf());
  if (quiet && FAILED(created)) return false;
  if (Failed(created, "CreateSwapChainForHwnd")) return false;
  // Fullscreen is the window's own (SDL's in the game window).
  factory_->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
  if (Failed(sc1.As(&swapchain_), "IDXGISwapChain3") || !SetUpColorSpace()) return false;
  return GetBackBuffers();
}

bool D3D12Device::SetUpColorSpace() {
  constexpr DXGI_COLOR_SPACE_TYPE kHdr10 = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
  const bool wanted = REXCVAR_GET(rexnative_hdr);
  ComPtr<IDXGIOutput> output;
  ComPtr<IDXGIOutput6> output6;
  DXGI_OUTPUT_DESC1 od = {};
  const bool described = SUCCEEDED(swapchain_->GetContainingOutput(&output)) &&
                         SUCCEEDED(output.As(&output6)) && SUCCEEDED(output6->GetDesc1(&od));
  // HDR10 only while the display is in HDR mode, which its output's color space tells (as in
  // Microsoft's D3D12HDR sample). Windows offers HDR10 to any 10-bit swapchain and shows it on
  // an SDR display clipped at SDR white. DXVK reports HDR10 there with DXVK_HDR=1, and its
  // swapchain offers it only for a surface that takes it, as gamescope's in HDR mode.
  UINT support = 0;
  hdr_ = wanted && described && od.ColorSpace == kHdr10 &&
         SUCCEEDED(swapchain_->CheckColorSpaceSupport(kHdr10, &support)) &&
         (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) &&
         !Failed(swapchain_->SetColorSpace1(kHdr10), "SetColorSpace1(HDR10)");
  if (!hdr_) {
    REXLOG_INFO("ReXNative: SDR output{}", wanted ? " (the display is not in HDR mode)" : "");
    return !wanted || !Failed(swapchain_->ResizeBuffers(kBackBuffers, width_, height_,
                                                        kBackBufferFormat, swapchain_flags_),
                              "ResizeBuffers(SDR)");
  }
  const float display_peak = od.MaxLuminance;
  const int32_t peak = REXCVAR_GET(rexnative_hdr_peak_nits);
  hdr_peak_nits_ = peak > 0 ? float(peak) : display_peak > 0.0f ? display_peak : 1000.0f;
  hdr_sdr_white_nits_ = SdrWhiteNits(od.DeviceName);
  // The image is fitted to the peak already, so the display has nothing left to tone map.
  // Primaries: the game's, BT.709 with a D65 white, in units of 0.00002.
  DXGI_HDR_METADATA_HDR10 md = {};
  md.RedPrimary[0] = 32000, md.RedPrimary[1] = 16500;
  md.GreenPrimary[0] = 15000, md.GreenPrimary[1] = 30000;
  md.BluePrimary[0] = 7500, md.BluePrimary[1] = 3000;
  md.WhitePoint[0] = 15635, md.WhitePoint[1] = 16450;
  md.MaxMasteringLuminance = UINT(hdr_peak_nits_);
  md.MaxContentLightLevel = UINT16(std::min(hdr_peak_nits_, 65535.0f));
  ComPtr<IDXGISwapChain4> sc4;
  if (SUCCEEDED(swapchain_.As(&sc4)))
    Failed(sc4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(md), &md), "SetHDRMetaData");
  REXLOG_INFO("ReXNative: HDR10 output, peak {:.0f} nits (the display reports {:.0f}), "
              "Windows' SDR white {:.0f} nits",
              hdr_peak_nits_, display_peak, hdr_sdr_white_nits_);
  return true;
}

HANDLE D3D12Device::TakeFrameLatencyWaitable(uint32_t max_latency) {
  if (!latency_waitable_) return nullptr;
  // The count must hold every release the waiter has not taken yet (DXGI bounds it by this).
  if (Failed(swapchain_->SetMaximumFrameLatency(max_latency), "SetMaximumFrameLatency"))
    return nullptr;
  return swapchain_->GetFrameLatencyWaitableObject();
}

bool D3D12Device::GetBackBuffers() {
  for (uint32_t i = 0; i < kBackBuffers; ++i) {
    if (Failed(swapchain_->GetBuffer(i, IID_PPV_ARGS(back_buffers_[i].ReleaseAndGetAddressOf())),
               "GetBuffer"))
      return false;
    D3D12_CPU_DESCRIPTOR_HANDLE h = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
    h.ptr += size_t(i) * rtv_stride_;
    device_->CreateRenderTargetView(back_buffers_[i].Get(), nullptr, h);
  }
  back_index_ = swapchain_->GetCurrentBackBufferIndex();
  held_image_.Reset();
  if (present_interval_ > 1 && !CreateHeldImage()) present_interval_ = 1;
  return true;
}

bool D3D12Device::FollowDisplayMode() {
  if (!swapchain_ || !REXCVAR_GET(rexnative_hdr) || ++display_check_frames_ < 60) return true;
  display_check_frames_ = 0;
  constexpr DXGI_COLOR_SPACE_TYPE kHdr10 = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
  ComPtr<IDXGIOutput> output;
  ComPtr<IDXGIOutput6> output6;
  DXGI_OUTPUT_DESC1 od = {};
  if (FAILED(swapchain_->GetContainingOutput(&output)) || FAILED(output.As(&output6)) ||
      FAILED(output6->GetDesc1(&od)))
    return true;
  const bool display_hdr = od.ColorSpace == kHdr10;
  if (display_hdr == hdr_) {
    if (hdr_) {
      const float white = SdrWhiteNits(od.DeviceName);
      if (white != hdr_sdr_white_nits_) {
        REXLOG_INFO("ReXNative: Windows' SDR white {:.0f} -> {:.0f} nits", hdr_sdr_white_nits_,
                    white);
        hdr_sdr_white_nits_ = white;
      }
    }
    return true;
  }
  // The swapchain again as created: the HDR format, then SetUpColorSpace's choice.
  REXLOG_INFO("ReXNative: the display {} HDR mode", display_hdr ? "entered" : "left");
  WaitIdle();
  for (auto& b : back_buffers_) b.Reset();
  held_image_.Reset();
  if (Failed(swapchain_->ResizeBuffers(kBackBuffers, width_, height_, kHdrBackBufferFormat,
                                       swapchain_flags_),
             "ResizeBuffers(display mode)"))
    return false;
  if (hdr_) {
    hdr_ = false;
    Failed(swapchain_->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709),
           "SetColorSpace1(sRGB)");
  }
  return SetUpColorSpace() && GetBackBuffers();
}

// The game window's client size changed (window resize, fullscreen toggle): the swapchain
// buffers follow; a minimized window (0x0) is skipped.
bool D3D12Device::FollowWindowSize() {
  if (!game_window_ || !swapchain_) return true;
  RECT r = {};
  if (!GetClientRect(game_window_, &r)) return true;
  const uint32_t w = uint32_t(r.right - r.left), h = uint32_t(r.bottom - r.top);
  if (w < 64 || h < 64 || (w == width_ && h == height_)) return true;
  WaitIdle();
  for (auto& b : back_buffers_) b.Reset();
  if (Failed(swapchain_->ResizeBuffers(kBackBuffers, w, h,
                                       hdr_ ? kHdrBackBufferFormat : kBackBufferFormat,
                                       swapchain_flags_),
             "ResizeBuffers"))
    return false;
  REXLOG_INFO("ReXNative: game window client {}x{} -> {}x{}", width_, height_, w, h);
  width_ = w;
  height_ = h;
  return GetBackBuffers();
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12Device::back_buffer_rtv() const {
  if (frame_image_) return frame_image_rtv_;
  D3D12_CPU_DESCRIPTOR_HANDLE h = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
  h.ptr += size_t(held() ? kBackBuffers : back_index_) * rtv_stride_;
  return h;
}

bool D3D12Device::set_present_interval(uint32_t refreshes) {
  present_interval_ = std::clamp(refreshes, 1u, kMaxPresentInterval);
  if (present_interval_ == 1 || held_image_ || !swapchain_ || CreateHeldImage()) return true;
  present_interval_ = 1;
  return false;
}

bool D3D12Device::CreateHeldImage() {
  D3D12_RESOURCE_DESC desc = back_buffers_[0]->GetDesc();
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
  if (Failed(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                              D3D12_RESOURCE_STATE_PRESENT, nullptr,
                                              IID_PPV_ARGS(held_image_.ReleaseAndGetAddressOf())),
             "CreateCommittedResource(held image)"))
    return false;
  held_image_->SetName(L"rexnative held frame");
  D3D12_CPU_DESCRIPTOR_HANDLE h = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
  h.ptr += size_t(kBackBuffers) * rtv_stride_;
  device_->CreateRenderTargetView(held_image_.Get(), nullptr, h);
  return true;
}

void D3D12Device::WaitFence(uint64_t value) {
  if (fence_->GetCompletedValue() >= value) return;
  stream_.Flush();  // the value's Signal, if the stream holds it
  fence_->SetEventOnCompletion(value, fence_event_.get());
  WaitForSingleObject(fence_event_.get(), INFINITE);
}

void D3D12Device::WaitIdle() {
  // A fence of its own: the frame fence's next value belongs to the frame still being recorded,
  // whose resources would count as done before it is submitted.
  if (!queue_ || !idle_fence_ || !idle_event_) return;
  stream_.Sync();
  const uint64_t v = ++idle_fence_value_;
  if (FAILED(queue_->Signal(idle_fence_.Get(), v)) || idle_fence_->GetCompletedValue() >= v) return;
  idle_fence_->SetEventOnCompletion(v, idle_event_.get());
  WaitForSingleObject(idle_event_.get(), INFINITE);
}

bool D3D12Device::EnableGpuTimer() {
  auto timer = std::make_unique<GpuTimer>();
  if (!timer->Initialize(device_.Get(), queue_.Get(), kFramesInFlight)) return false;
  timer->BeginFrame(&stream_, slot_);
  gpu_timer_ = std::move(timer);
  return true;
}

bool D3D12Device::CreateBusyTimer() {
  UINT64 frequency = 0;
  if (Failed(queue_->GetTimestampFrequency(&frequency), "GetTimestampFrequency") || !frequency)
    return false;
  busy_ns_per_tick_ = 1e9 / double(frequency);
  D3D12_QUERY_HEAP_DESC qd = {};
  qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  qd.Count = kFramesInFlight * kBusySpans * 2;
  return !Failed(device_->CreateQueryHeap(&qd, IID_PPV_ARGS(busy_heap_.GetAddressOf())),
                 "CreateQueryHeap(busy)") &&
         CreateBuffer(device_.Get(), D3D12_HEAP_TYPE_READBACK, uint64_t(qd.Count) * 8,
                      D3D12_RESOURCE_STATE_COPY_DEST, "busy timestamp readback", &busy_readback_);
}

void D3D12Device::StampBusy() {
  stream_.EndQuery(busy_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                   slot_ * kBusySpans * 2 + busy_stamps_[slot_]++);
}

void D3D12Device::ReadBusy() {
  const uint32_t n = std::exchange(busy_stamps_[slot_], 0);
  if (n < 2) return;
  const size_t first = size_t(slot_) * kBusySpans * 2;
  const D3D12_RANGE range = {first * 8, (first + n) * 8};
  void* data = nullptr;
  if (FAILED(busy_readback_->Map(0, &range, &data))) return;
  const uint64_t* ts = static_cast<const uint64_t*>(data) + first;
  uint64_t ticks = 0;
  for (uint32_t i = 0; i + 1 < n; i += 2) ticks += ts[i + 1] > ts[i] ? ts[i + 1] - ts[i] : 0;
  const D3D12_RANGE none = {};
  busy_readback_->Unmap(0, &none);
  gpu_busy_ns_ = uint64_t(double(ticks) * busy_ns_per_tick_);
}

bool D3D12Device::ExecuteLists(List* list, std::span<ID3D12CommandList* const> first) {
  if (Failed(list->Close(), "CommandList::Close")) return false;
  submit_lists_.assign(first.begin(), first.end());
  submit_lists_.push_back(list);
  queue_->ExecuteCommandLists(UINT(submit_lists_.size()), submit_lists_.data());
  return true;
}

bool D3D12Device::Submit(std::span<ID3D12CommandList* const> first) {
  if (stream_failed_.load(std::memory_order_acquire)) return false;
  if (gpu_timer_) gpu_timer_->Pass(&stream_, GpuTimer::KeySubmit());
  dbg::CloseEvents(&stream_);  // a list is submitted with no event open
  // Room for this submission's end, the next one's start and the frame's end.
  const bool timed = busy_stamps_[slot_] + 3 <= kBusySpans * 2;
  if (timed) StampBusy();
  stream_.Call([this, lists = std::vector<ID3D12CommandList*>(first.begin(), first.end()),
                slot = slot_](List* list) {
    if (stream_failed_.load(std::memory_order_relaxed)) return;
    // A list may be reset while its submission runs; the allocator only once the frame's fence
    // completed (FinishFrame).
    if (!ExecuteLists(list, lists) ||
        Failed(list->Reset(allocators_[slot].Get(), nullptr), "CommandList::Reset"))
      stream_failed_.store(true, std::memory_order_release);
  });
  stream_.Flush();
  if (timed) StampBusy();
  return true;
}

void D3D12Device::CopyToBackBuffer(List* list, ID3D12Resource* image) {
  ID3D12Resource* const back = back_buffers_[swapchain_->GetCurrentBackBufferIndex()].Get();
  D3D12_RESOURCE_BARRIER bs[2] = {
      TransitionBarrier(image, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
      TransitionBarrier(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)};
  list->ResourceBarrier(2, bs);
  list->CopyResource(back, image);
  for (D3D12_RESOURCE_BARRIER& b : bs) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
  list->ResourceBarrier(2, bs);
}

bool D3D12Device::Present() {
  const HRESULT hr = vsync_ ? swapchain_->Present(1, 0)
                            : swapchain_->Present(0, tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
  if (!Failed(hr, "Present")) return true;
  if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
    Failed(device_->GetDeviceRemovedReason(), "device removed, reason");
    LogDeviceRemoved(device_.Get());
  }
  return false;
}

void D3D12Device::FinishFrame(List* list, const FrameEnd& f) {
  if (stream_failed_.load(std::memory_order_relaxed)) return;
  const uint64_t t0 = NowNs();
  // The generated frame first, the frame second; an extrapolated one (generated_after) the other
  // way round.
  ID3D12Resource* const first_image =
      f.generated && !f.generated_after ? f.generated : f.image;
  ID3D12Resource* const then_image = f.generated && f.generated_after ? f.generated : f.image;
  if (f.presents && f.image) {
    CopyToBackBuffer(list, first_image);
  } else if (f.presents && f.drawn != swapchain_->GetCurrentBackBufferIndex()) {
    REXNATIVE_LOG_FIRST(1, ERROR,
                   "ReXNative: the frame drew into back buffer {}, the swapchain's is {}",
                   f.drawn, swapchain_->GetCurrentBackBufferIndex());
  }
  bool ok = ExecuteLists(list, f.first);
  const uint64_t t1 = NowNs();
  ok = ok && (!f.presents || Present());
  for (uint32_t i = 1; ok && i < f.presents; ++i) {
    ok = !Failed(list->Reset(allocators_[f.slot].Get(), nullptr), "CommandList::Reset");
    if (ok) CopyToBackBuffer(list, then_image);
    ok = ok && ExecuteLists(list, {}) && Present();
  }
  submit_ns_.store(t1 - t0, std::memory_order_relaxed);
  present_ns_.store(NowNs() - t1, std::memory_order_relaxed);
  if (f.capture_end) dbg::EndCapture(device_.Get(), f.capture_frame);
  ok = ok && !Failed(queue_->Signal(fence_.Get(), f.fence), "CommandQueue::Signal");
  // The next frame's list, on its slot's allocator once the GPU finished the slot's last frame.
  if (ok && fence_->GetCompletedValue() < f.next_slot_fence) {
    const uint64_t w0 = NowNs();
    fence_->SetEventOnCompletion(f.next_slot_fence, stream_event_.get());
    WaitForSingleObject(stream_event_.get(), INFINITE);
    stream_wait_ns_.fetch_add(NowNs() - w0, std::memory_order_relaxed);
  }
  ok = ok && !Failed(allocators_[f.next_slot]->Reset(), "CommandAllocator::Reset") &&
       !Failed(list->Reset(allocators_[f.next_slot].Get(), nullptr), "CommandList::Reset");
  if (!ok) stream_failed_.store(true, std::memory_order_release);
}

bool D3D12Device::EndFrame(bool present, std::span<ID3D12CommandList* const> first) {
  if (stream_failed_.load(std::memory_order_acquire)) return false;
  const bool shown = swapchain_ && present;
  FrameEnd f;
  f.first.assign(first.begin(), first.end());
  f.generated = std::exchange(generated_frame_, nullptr);
  f.generated_after = std::exchange(generated_after_, false);
  ID3D12Resource* const frame_image = std::exchange(frame_image_, nullptr);
  f.image = frame_image ? frame_image : held() ? held_image_.Get() : nullptr;
  // The frame's presents: the back buffer it drew into; or the image it drew into, copied into a
  // back buffer for each: after the generated frame, or present_interval_ times.
  f.presents = !shown ? 0 : f.generated ? 2 : f.image && !frame_image ? present_interval_ : 1;
  f.drawn = back_index_;
  dbg::CloseEvents(&stream_);
  f.capture_end = std::exchange(capturing_, false);
  f.capture_frame = capturing_frame_;
  if (gpu_timer_) gpu_timer_->EndFrame(&stream_);
  StampBusy();
  stream_.ResolveQueryData(busy_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_ * kBusySpans * 2,
                           busy_stamps_[slot_], busy_readback_.Get(),
                           uint64_t(slot_) * kBusySpans * 2 * 8);
  f.fence = next_fence_++;
  f.slot = slot_;
  f.next_slot = (slot_ + 1) % kFramesInFlight;
  f.next_slot_fence = slot_fence_[f.next_slot];
  slot_fence_[slot_] = f.fence;
  // Each Present takes the next back buffer (flip model).
  back_index_ = (back_index_ + f.presents) % kBackBuffers;
  end_frame_times_.presented = shown;
  end_frame_times_.frame_presents = f.presents;
  end_frame_times_.frame_holds = f.presents && !f.generated && f.image && !frame_image
                                     ? f.presents - 1 : 0;
  end_frame_times_.presents += f.presents;
  stream_.Call([this, f = std::move(f)](List* list) { FinishFrame(list, f); });
  if (capture_next_) {
    // The frame after this one, whole: from here to its last Present (FinishFrame).
    capture_next_ = false;
    capturing_ = true;
    capturing_frame_ = capture_frame_;
    stream_.Call([this, frame = capture_frame_](List*) { dbg::StartCapture(device_.Get(), frame); });
  }
  stream_.Flush();
  end_frame_times_.submit_ns = submit_ns_.load(std::memory_order_relaxed);
  end_frame_times_.present_ns = present_ns_.load(std::memory_order_relaxed);
  end_frame_times_.stream_ns = stream_.TakeBusyNs();
  end_frame_times_.stream_wait_ns = stream_wait_ns_.exchange(0, std::memory_order_relaxed);
  if (REXCVAR_GET(rexnative_gpu_serialize)) WaitFence(slot_fence_[slot_]);
  slot_ = (slot_ + 1) % kFramesInFlight;
  if (!FollowWindowSize() || !FollowDisplayMode()) return false;
  // The next frame's slot: its upload memory and timestamps are free once the GPU finished the
  // slot's last frame.
  const uint64_t t0 = NowNs();
  WaitFence(slot_fence_[slot_]);
  end_frame_times_.fence_ns = NowNs() - t0;
  ReadBusy();
  StampBusy();
  if (gpu_timer_) gpu_timer_->BeginFrame(&stream_, slot_);
  return !stream_failed_.load(std::memory_order_acquire);
}
}  // namespace rexnative
