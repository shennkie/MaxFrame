#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

namespace zerocap {

enum class GpuVendor {
    Nvidia,
    Amd,
    Intel,
    Other
};

const wchar_t* VendorToString(GpuVendor vendor);
GpuVendor VendorFromId(uint32_t vendorId);
GpuVendor VendorFromName(const std::wstring& name);

struct MonitorInfo {
    HMONITOR handle = nullptr;
    std::wstring deviceName;
    std::wstring friendlyName;
    RECT desktopCoords{};
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refreshNum = 60;
    uint32_t refreshDen = 1;
    bool isPrimary = false;
    bool isHdr = false;
    float maxLuminanceNits = 1000.0f;
    float minLuminanceNits = 0.01f;
    float sdrWhiteNits = 200.0f;
    bool ownedByNvidia = false;
};

struct AdapterInfo {
    uint32_t index = 0;
    std::wstring description;
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    GpuVendor vendor = GpuVendor::Other;
    LUID luid{};
    uint64_t dedicatedVideoMemory = 0;
    std::vector<MonitorInfo> outputs;
};

std::vector<AdapterInfo> EnumerateAdapters();

// Returns index into adapters vector, or -1 if not found.
int FindAdapterForMonitor(const std::vector<AdapterInfo>& adapters, HMONITOR monitor);
int FindAdapterForHwnd(const std::vector<AdapterInfo>& adapters, HWND hwnd);
int FindAdapterByVendor(const std::vector<AdapterInfo>& adapters, GpuVendor vendor);

// Pure NVIDIA helpers: selects strictly VendorId == 0x10DE (preferring the adapter
// owning preferredMonitor if multiple NVIDIA GPUs exist, else highest VRAM).
int FindPrimaryNvidiaAdapter(const std::vector<AdapterInfo>& adapters, HMONITOR preferredMonitor = nullptr);
bool IsMonitorOwnedByNvidia(const std::vector<AdapterInfo>& adapters, HMONITOR monitor);

// Queries live HDR state and luminance metadata for a monitor (call on WM_DISPLAYCHANGE / Win+Alt+B).
bool QueryMonitorHdrState(
    HMONITOR monitor,
    bool& outIsHdr,
    float& outMaxLuminanceNits,
    float& outMinLuminanceNits,
    float& outSdrWhiteNits);

// Queries exact rational refresh rate via QueryDisplayConfig (59.94, 60, 120, 143.998, 165, 239.76, 240, 360 Hz).
void QueryExactMonitorRefreshRate(const std::wstring& deviceName, uint32_t& outNum, uint32_t& outDen);

// Flattens all monitors across adapters; index corresponds to --monitor <idx>.
struct ResolvedMonitor {
    MonitorInfo monitor;
    int adapterIndex = -1;
};
std::vector<ResolvedMonitor> EnumerateMonitors(const std::vector<AdapterInfo>& adapters);

// Creates a D3D11 device bound explicitly to the given adapter with
// D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT
// and ID3D11Multithread::SetMultithreadProtected(TRUE).
HRESULT CreateD3D11DeviceForAdapter(
    const AdapterInfo& adapter,
    Microsoft::WRL::ComPtr<ID3D11Device>& outDevice,
    Microsoft::WRL::ComPtr<ID3D11DeviceContext>& outContext);

// Configures WDDM GPU scheduling priority (-7 = lowest background priority so games never lose GPU time)
// and sets DXGI max frame latency to 1.
void ConfigureBackgroundGpuPriority(ID3D11Device* device, int gpuPriority = -7);

} // namespace zerocap
