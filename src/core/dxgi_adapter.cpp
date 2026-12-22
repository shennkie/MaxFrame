#include "core/dxgi_adapter.h"

#include <d3d11_4.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <cwctype>
#include <numeric>

using Microsoft::WRL::ComPtr;

namespace zerocap {

namespace {

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return s;
}

uint64_t GcdU64(uint64_t a, uint64_t b) {
    while (b != 0) {
        uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

void QueryDisplayConfigMetadata(
    const std::wstring& deviceName,
    uint32_t& outRefreshNum,
    uint32_t& outRefreshDen,
    bool& outHasRefresh,
    float& outSdrWhiteNits,
    std::wstring& outFriendlyName) {
    outHasRefresh = false;
    outSdrWhiteNits = 200.0f;

    UINT32 numPaths = 0;
    UINT32 numModes = 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG qdcRes = ERROR_GEN_FAILURE;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &numPaths, &numModes) != ERROR_SUCCESS ||
            numPaths == 0) {
            return;
        }
        paths.resize(numPaths);
        modes.resize(numModes);
        qdcRes = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &numPaths, paths.data(), &numModes, modes.data(), nullptr);
        if (qdcRes == ERROR_SUCCESS) break;
        if (qdcRes != ERROR_INSUFFICIENT_BUFFER) return;
    }
    if (qdcRes != ERROR_SUCCESS) return;

    for (UINT32 i = 0; i < numPaths; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName{};
        srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        srcName.header.size = sizeof(srcName);
        srcName.header.adapterId = paths[i].sourceInfo.adapterId;
        srcName.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&srcName.header) != ERROR_SUCCESS) {
            continue;
        }
        if (deviceName != srcName.viewGdiDeviceName) {
            continue;
        }

        // Exact rational refresh rate (e.g. 240000/1000, 60000/1001, 143998/1000, 239760/1000)
        const auto& vSync = paths[i].targetInfo.refreshRate;
        if (vSync.Numerator > 0 && vSync.Denominator > 0) {
            uint64_t num = vSync.Numerator;
            uint64_t den = vSync.Denominator;
            const uint64_t g = GcdU64(num, den);
            if (g > 1) {
                num /= g;
                den /= g;
            }
            if (num <= 10000000ULL && den <= 10000000ULL) {
                outRefreshNum = static_cast<uint32_t>(num);
                outRefreshDen = static_cast<uint32_t>(den);
                outHasRefresh = true;
            }
        }

        DISPLAYCONFIG_TARGET_DEVICE_NAME tgtName{};
        tgtName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tgtName.header.size = sizeof(tgtName);
        tgtName.header.adapterId = paths[i].targetInfo.adapterId;
        tgtName.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&tgtName.header) == ERROR_SUCCESS &&
            tgtName.monitorFriendlyDeviceName[0] != L'\0') {
            outFriendlyName = tgtName.monitorFriendlyDeviceName;
        }

        DISPLAYCONFIG_SDR_WHITE_LEVEL whiteLevel{};
        whiteLevel.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        whiteLevel.header.size = sizeof(whiteLevel);
        whiteLevel.header.adapterId = paths[i].targetInfo.adapterId;
        whiteLevel.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&whiteLevel.header) == ERROR_SUCCESS && whiteLevel.SDRWhiteLevel > 0) {
            const float nits = (static_cast<float>(whiteLevel.SDRWhiteLevel) / 1000.0f) * 80.0f;
            outSdrWhiteNits = std::clamp(nits, 80.0f, 480.0f);
        }
        break;
    }
}

void QueryRefreshRateFallback(const std::wstring& deviceName, uint32_t& outNum, uint32_t& outDen) {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 0) {
        if (dm.dmDisplayFrequency == 59) {
            outNum = 60000; outDen = 1001;
        } else if (dm.dmDisplayFrequency == 119) {
            outNum = 120000; outDen = 1001;
        } else if (dm.dmDisplayFrequency == 239) {
            outNum = 240000; outDen = 1001;
        } else if (dm.dmDisplayFrequency == 29) {
            outNum = 30000; outDen = 1001;
        } else if (dm.dmDisplayFrequency == 23) {
            outNum = 24000; outDen = 1001;
        } else {
            outNum = dm.dmDisplayFrequency; outDen = 1;
        }
    } else {
        outNum = 60;
        outDen = 1;
    }
}

} // namespace

const wchar_t* VendorToString(GpuVendor vendor) {
    switch (vendor) {
        case GpuVendor::Nvidia: return L"NVIDIA";
        case GpuVendor::Amd:    return L"AMD";
        case GpuVendor::Intel:  return L"Intel";
        default:                return L"Other";
    }
}

GpuVendor VendorFromId(uint32_t vendorId) {
    switch (vendorId) {
        case 0x10DE: return GpuVendor::Nvidia;
        case 0x1002: return GpuVendor::Amd;
        case 0x8086: return GpuVendor::Intel;
        default:     return GpuVendor::Other;
    }
}

GpuVendor VendorFromName(const std::wstring& name) {
    const std::wstring lower = ToLower(name);
    if (lower.find(L"nvidia") != std::wstring::npos || lower.find(L"ven_10de") != std::wstring::npos ||
        lower.find(L"geforce") != std::wstring::npos || lower.find(L"rtx") != std::wstring::npos ||
        lower.find(L"nvenc") != std::wstring::npos) {
        return GpuVendor::Nvidia;
    }
    if (lower.find(L"intel") != std::wstring::npos || lower.find(L"ven_8086") != std::wstring::npos ||
        lower.find(L"qsv") != std::wstring::npos || lower.find(L"quicksync") != std::wstring::npos) {
        return GpuVendor::Intel;
    }
    if (lower.find(L"amd") != std::wstring::npos || lower.find(L"ven_1002") != std::wstring::npos ||
        lower.find(L"radeon") != std::wstring::npos || lower.find(L"amf") != std::wstring::npos ||
        lower.find(L"ati") != std::wstring::npos) {
        return GpuVendor::Amd;
    }
    return GpuVendor::Other;
}

void QueryExactMonitorRefreshRate(const std::wstring& deviceName, uint32_t& outNum, uint32_t& outDen) {
    bool hasRefresh = false;
    float sdrWhite = 200.0f;
    std::wstring friendly;
    QueryDisplayConfigMetadata(deviceName, outNum, outDen, hasRefresh, sdrWhite, friendly);
    if (!hasRefresh) {
        QueryRefreshRateFallback(deviceName, outNum, outDen);
    }
}

std::vector<AdapterInfo> EnumerateAdapters() {
    std::vector<AdapterInfo> result;

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return result;
    }

    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        HRESULT hr = factory->EnumAdapters1(i, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(hr)) continue;

        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc))) continue;
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;

        AdapterInfo info;
        info.index = i;
        info.description = desc.Description;
        info.vendorId = desc.VendorId;
        info.deviceId = desc.DeviceId;
        info.vendor = VendorFromId(desc.VendorId);
        if (info.vendor == GpuVendor::Other) {
            info.vendor = VendorFromName(info.description);
        }
        info.luid = desc.AdapterLuid;
        info.dedicatedVideoMemory = desc.DedicatedVideoMemory;

        for (UINT j = 0;; ++j) {
            ComPtr<IDXGIOutput> output;
            hr = adapter->EnumOutputs(j, &output);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            if (FAILED(hr)) continue;

            DXGI_OUTPUT_DESC outDesc{};
            if (FAILED(output->GetDesc(&outDesc))) continue;
            if (!outDesc.AttachedToDesktop) continue;

            MonitorInfo mon;
            mon.handle = outDesc.Monitor;
            mon.deviceName = outDesc.DeviceName;
            mon.desktopCoords = outDesc.DesktopCoordinates;
            mon.width = static_cast<uint32_t>(std::max<LONG>(0, outDesc.DesktopCoordinates.right - outDesc.DesktopCoordinates.left));
            mon.height = static_cast<uint32_t>(std::max<LONG>(0, outDesc.DesktopCoordinates.bottom - outDesc.DesktopCoordinates.top));
            mon.ownedByNvidia = (info.vendorId == 0x10DE);

            bool hasRefresh = false;
            QueryDisplayConfigMetadata(mon.deviceName, mon.refreshNum, mon.refreshDen, hasRefresh, mon.sdrWhiteNits, mon.friendlyName);
            if (!hasRefresh) {
                QueryRefreshRateFallback(mon.deviceName, mon.refreshNum, mon.refreshDen);
            }

            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(mon.handle, &mi)) {
                mon.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            }

            ComPtr<IDXGIOutput6> output6;
            if (SUCCEEDED(output.As(&output6)) && output6) {
                DXGI_OUTPUT_DESC1 desc1{};
                if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                    mon.isHdr = (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                    mon.maxLuminanceNits = (desc1.MaxLuminance > 0.0f) ? desc1.MaxLuminance : 1000.0f;
                    mon.minLuminanceNits = (desc1.MinLuminance >= 0.0f) ? desc1.MinLuminance : 0.01f;
                }
            }

            info.outputs.push_back(std::move(mon));
        }

        result.push_back(std::move(info));
    }

    return result;
}

int FindAdapterForMonitor(const std::vector<AdapterInfo>& adapters, HMONITOR monitor) {
    if (!monitor) return -1;
    for (size_t i = 0; i < adapters.size(); ++i) {
        for (const auto& out : adapters[i].outputs) {
            if (out.handle == monitor) {
                return static_cast<int>(i);
            }
        }
    }
    return -1;
}

int FindAdapterForHwnd(const std::vector<AdapterInfo>& adapters, HWND hwnd) {
    if (!hwnd) return -1;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    return FindAdapterForMonitor(adapters, mon);
}

int FindAdapterByVendor(const std::vector<AdapterInfo>& adapters, GpuVendor vendor) {
    int bestIdx = -1;
    uint64_t bestVram = 0;
    for (size_t i = 0; i < adapters.size(); ++i) {
        if (adapters[i].vendor == vendor) {
            if (bestIdx < 0 || adapters[i].dedicatedVideoMemory > bestVram) {
                bestIdx = static_cast<int>(i);
                bestVram = adapters[i].dedicatedVideoMemory;
            }
        }
    }
    return bestIdx;
}

int FindPrimaryNvidiaAdapter(const std::vector<AdapterInfo>& adapters, HMONITOR preferredMonitor) {
    if (preferredMonitor) {
        const int ownerIdx = FindAdapterForMonitor(adapters, preferredMonitor);
        if (ownerIdx >= 0 && adapters[ownerIdx].vendorId == 0x10DE) {
            return ownerIdx;
        }
    }
    int bestIdx = -1;
    uint64_t bestVram = 0;
    for (size_t i = 0; i < adapters.size(); ++i) {
        if (adapters[i].vendorId == 0x10DE) {
            if (bestIdx < 0 || adapters[i].dedicatedVideoMemory > bestVram) {
                bestIdx = static_cast<int>(i);
                bestVram = adapters[i].dedicatedVideoMemory;
            }
        }
    }
    return bestIdx;
}

bool IsMonitorOwnedByNvidia(const std::vector<AdapterInfo>& adapters, HMONITOR monitor) {
    const int idx = FindAdapterForMonitor(adapters, monitor);
    return idx >= 0 && adapters[idx].vendorId == 0x10DE;
}

bool QueryMonitorHdrState(
    HMONITOR monitor,
    bool& outIsHdr,
    float& outMaxLuminanceNits,
    float& outMinLuminanceNits,
    float& outSdrWhiteNits) {
    outIsHdr = false;
    outMaxLuminanceNits = 1000.0f;
    outMinLuminanceNits = 0.01f;
    outSdrWhiteNits = 200.0f;
    if (!monitor) return false;

    const auto adapters = EnumerateAdapters();
    for (const auto& a : adapters) {
        for (const auto& out : a.outputs) {
            if (out.handle == monitor) {
                outIsHdr = out.isHdr;
                outMaxLuminanceNits = out.maxLuminanceNits;
                outMinLuminanceNits = out.minLuminanceNits;
                outSdrWhiteNits = out.sdrWhiteNits;
                return true;
            }
        }
    }
    return false;
}

std::vector<ResolvedMonitor> EnumerateMonitors(const std::vector<AdapterInfo>& adapters) {
    std::vector<ResolvedMonitor> monitors;
    for (size_t i = 0; i < adapters.size(); ++i) {
        for (const auto& out : adapters[i].outputs) {
            monitors.push_back({out, static_cast<int>(i)});
        }
    }
    std::stable_sort(monitors.begin(), monitors.end(), [](const ResolvedMonitor& a, const ResolvedMonitor& b) {
        return a.monitor.isPrimary && !b.monitor.isPrimary;
    });
    return monitors;
}

HRESULT CreateD3D11DeviceForAdapter(
    const AdapterInfo& adapter,
    ComPtr<ID3D11Device>& outDevice,
    ComPtr<ID3D11DeviceContext>& outContext) {
    outDevice.Reset();
    outContext.Reset();

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;

    ComPtr<IDXGIAdapter1> dxgiAdapter;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> candidate;
        hr = factory->EnumAdapters1(i, &candidate);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(hr)) continue;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(candidate->GetDesc1(&desc)) &&
            desc.AdapterLuid.LowPart == adapter.luid.LowPart &&
            desc.AdapterLuid.HighPart == adapter.luid.HighPart) {
            dxgiAdapter = candidate;
            break;
        }
    }

    if (!dxgiAdapter) return DXGI_ERROR_NOT_FOUND;

    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    D3D_FEATURE_LEVEL achieved{};

    hr = D3D11CreateDevice(
        dxgiAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
        levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
        &outDevice, &achieved, &outContext);

    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            dxgiAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
            &levels[1], 1, D3D11_SDK_VERSION,
            &outDevice, &achieved, &outContext);
        if (FAILED(hr)) return hr;
    }

    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(outDevice.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
    }

    return S_OK;
}

void ConfigureBackgroundGpuPriority(ID3D11Device* device, int gpuPriority) {
    if (!device) return;
    ComPtr<IDXGIDevice1> dxgi1;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi1))) && dxgi1) {
        dxgi1->SetGPUThreadPriority(std::clamp(gpuPriority, -7, 7));
        dxgi1->SetMaximumFrameLatency(1);
    } else {
        ComPtr<IDXGIDevice> dxgi;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && dxgi) {
            dxgi->SetGPUThreadPriority(std::clamp(gpuPriority, -7, 7));
        }
    }
}

} // namespace zerocap
