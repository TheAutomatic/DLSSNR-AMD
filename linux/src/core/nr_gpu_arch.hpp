#pragma once
// The GPU's architecture on Linux / Proton, which decides the SPIR-V network NR runs on it (RDNA4 FP8 WMMA vs
// RDNA3 / RDNA3.5 FP16 WMMA). Every architecture is identified by exact PCI device ID in nr_gpu_arch_ids.hpp
// (no ID ranges, no names, no guesses). When Vulkan spoofing hides the AMD vendor ID under Proton, Wine's device
// registry (populated from the host PCI device) is queried using wide Win32 registry APIs.
#include "nr_gpu_arch_ids.hpp"

#include <vulkan/vulkan.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#endif

namespace nr::arch {

// dlssnr-amd.ini [GPU] Architecture as the program reads it (nr_pe_config.cpp registers its reader when it loads;
// a program without it is always auto): unknown = auto; `said` its value as read.
using ManualReader = GpuArch (*)(std::string* said);
inline ManualReader& manual_reader() { static ManualReader r = nullptr; return r; }
inline GpuArch manual(std::string* said = nullptr) {
    if (const ManualReader r = manual_reader()) return r(said);
    if (said) *said = "auto";
    return GpuArch::unknown;
}

// The architecture set by hand ([GPU] Architecture) over what was found: the fallback for a GPU auto cannot tell,
// used as set (with a warning if PCI IDs named a different architecture).
inline Identity with_manual(Identity r) {
    std::string said;
    const GpuArch m = manual(&said);
    if (m == GpuArch::unknown) {
        if (!has_network(r.arch))
            r.how += "; dlssnr-amd.ini [GPU] Architecture (NR Control > Network) can set it by hand: rdna4 or rdna3";
        return r;
    }
    const std::string found = r.how;
    const bool other = r.arch != GpuArch::unknown && r.arch != m;
    r.how = std::string("set by hand: dlssnr-amd.ini [GPU] Architecture = ") + said +
            (other ? std::string(" - WARNING: the PCI IDs name ") + name(r.arch) + "; shaders for " + name(m) +
                     " run on it as set" : "") + " (auto: " + name(r.arch) + ", " + found + ")";
    r.arch = m;
    return r;
}

namespace detail {
// Cached auto-detected identity per physical device (LUID when valid, else UUID), mirroring windows/nr_gpu_arch.hpp.
struct Known {
    uint8_t key[VK_UUID_SIZE]{};
    bool is_luid = false;
    Identity id;
};
inline std::mutex& known_lock() { static std::mutex m; return m; }
inline std::vector<Known>& known() { static std::vector<Known> v; return v; }

inline void make_key(const VkPhysicalDeviceIDProperties& idp, uint8_t out[VK_UUID_SIZE], bool& is_luid) {
    std::memset(out, 0, VK_UUID_SIZE);
    if (idp.deviceLUIDValid) {
        is_luid = true;
        std::memcpy(out, idp.deviceLUID, VK_LUID_SIZE);
    } else {
        is_luid = false;
        std::memcpy(out, idp.deviceUUID, VK_UUID_SIZE);
    }
}

inline bool find_known(const uint8_t key[VK_UUID_SIZE], bool is_luid, Identity* out) {
    for (const Known& k : known()) {
        if (k.is_luid == is_luid && std::memcmp(k.key, key, VK_UUID_SIZE) == 0) {
            if (out) *out = k.id;
            return true;
        }
    }
    return false;
}

inline void save_known(const uint8_t key[VK_UUID_SIZE], bool is_luid, const Identity& id) {
    Known k;
    std::memcpy(k.key, key, VK_UUID_SIZE);
    k.is_luid = is_luid;
    k.id = id;
    known().push_back(std::move(k));
}

#ifdef _WIN32
inline bool is_wine_runtime() {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

struct RegKey {
    HKEY h = nullptr;
    ~RegKey() { if (h) RegCloseKey(h); }
    RegKey() = default;
    RegKey(const RegKey&) = delete;
    RegKey& operator=(const RegKey&) = delete;
};

// Query Wine's Windows device registry for the host AMD PCI device ID (wide APIs only).
// Prefers exact AdapterLuid match in HKLM\SOFTWARE\Microsoft\DirectX\{GUID}; falls back to Enum\PCI display instances.
inline bool registry_amd_device_id(const uint8_t* luid, uint32_t reported_vendor, bool driver_is_amd,
                                   uint32_t& out_dev, std::string& conflict_how) {
    out_dev = 0;
    conflict_how.clear();
    auto reg_str = [](HKEY k, const wchar_t* name) -> std::wstring {
        wchar_t buf[256] = {};
        DWORD sz = sizeof buf;
        if (RegGetValueW(k, nullptr, name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, nullptr, buf, &sz) != ERROR_SUCCESS)
            return {};
        return buf;
    };
    auto reg_dword = [](HKEY k, const wchar_t* name, uint32_t& dst) -> bool {
        DWORD val = 0, sz = sizeof val;
        if (RegGetValueW(k, nullptr, name, RRF_RT_REG_DWORD, nullptr, &val, &sz) != ERROR_SUCCESS) return false;
        dst = val;
        return true;
    };
    auto reg_qword = [](HKEY k, const wchar_t* name, uint64_t& dst) -> bool {
        uint64_t val = 0;
        DWORD sz = sizeof val;
        if (RegGetValueW(k, nullptr, name, RRF_RT_REG_QWORD, nullptr, &val, &sz) != ERROR_SUCCESS) return false;
        dst = val;
        return true;
    };
    auto lower_copy = [](std::wstring s) {
        std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
        return s;
    };

    // Pass 1 (Wine/Proton 10+): exact LUID match in HKLM\SOFTWARE\Microsoft\DirectX\{GUID}.
    if (luid) {
        uint64_t target_luid = 0;
        std::memcpy(&target_luid, luid, sizeof target_luid);
        RegKey dx;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\DirectX", 0, KEY_READ | KEY_WOW64_64KEY, &dx.h) == ERROR_SUCCESS && dx.h) {
            for (DWORD idx = 0;; ++idx) {
                wchar_t sub[128];
                DWORD n = 128;
                if (RegEnumKeyExW(dx.h, idx, sub, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
                RegKey k;
                if (RegOpenKeyExW(dx.h, sub, 0, KEY_READ | KEY_WOW64_64KEY, &k.h) != ERROR_SUCCESS || !k.h) continue;
                uint64_t entry_luid = 0;
                if (!reg_qword(k.h, L"AdapterLuid", entry_luid) || entry_luid != target_luid) continue;
                uint32_t ven = 0, dev = 0;
                if (!reg_dword(k.h, L"VendorId", ven)) continue;
                if (ven != 0x1002u) return false;
                if (reg_dword(k.h, L"DeviceId", dev) && dev != 0) {
                    out_dev = dev;
                    return true;
                }
            }
        }
    }

    // Pass 2 (older Wine prefixes or no valid deviceLUID): display-class PCI instances.
    auto parse_ids = [&](const std::wstring& s, uint32_t& ven, uint32_t& dev) -> bool {
        const std::wstring low = lower_copy(s);
        auto grab = [&](const wchar_t* key, uint32_t& dst) -> bool {
            const size_t p = low.find(key);
            if (p == std::wstring::npos || p + 8 > low.size()) return false;
            wchar_t tmp[5] = {};
            for (int i = 0; i < 4; ++i) {
                if (!std::iswxdigit(low[p + 4 + i])) return false;
                tmp[i] = low[p + 4 + i];
            }
            dst = uint32_t(std::wcstoul(tmp, nullptr, 16));
            return dst != 0;
        };
        return grab(L"ven_", ven) && grab(L"dev_", dev);
    };
    std::vector<std::pair<uint32_t, uint32_t>> cands;
    RegKey ep;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\PCI", 0, KEY_READ | KEY_WOW64_64KEY, &ep.h) == ERROR_SUCCESS && ep.h) {
        for (DWORD idx = 0;; ++idx) {
            wchar_t sub[256];
            DWORD n = 256;
            if (RegEnumKeyExW(ep.h, idx, sub, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            uint32_t ven = 0, dev = 0;
            if (!parse_ids(std::wstring(sub, n), ven, dev)) continue;
            RegKey dk;
            if (RegOpenKeyExW(ep.h, sub, 0, KEY_READ | KEY_WOW64_64KEY, &dk.h) != ERROR_SUCCESS || !dk.h) continue;
            for (DWORD iidx = 0;; ++iidx) {
                wchar_t isub[256];
                DWORD in = 256;
                if (RegEnumKeyExW(dk.h, iidx, isub, &in, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
                RegKey ik;
                if (RegOpenKeyExW(dk.h, isub, 0, KEY_READ | KEY_WOW64_64KEY, &ik.h) != ERROR_SUCCESS || !ik.h) continue;
                if (lower_copy(reg_str(ik.h, L"ClassGUID")) != L"{4d36e968-e325-11ce-bfc1-08002be10318}") continue;
                const auto entry = std::make_pair(ven, dev);
                if (std::find(cands.begin(), cands.end(), entry) == cands.end()) cands.push_back(entry);
            }
        }
    }
    if (!driver_is_amd && reported_vendor != 0) {
        for (const auto& c : cands)
            if (c.first == reported_vendor) return false;
    }
    std::vector<uint32_t> amd_devs;
    for (const auto& c : cands)
        if (c.first == 0x1002u) amd_devs.push_back(c.second);
    if (amd_devs.empty()) return false;
    const GpuArch first_arch = from_device_id(0x1002u, amd_devs[0]);
    bool all_same = true;
    for (size_t i = 1; i < amd_devs.size(); ++i) {
        if (from_device_id(0x1002u, amd_devs[i]) != first_arch) {
            all_same = false;
            break;
        }
    }
    if (all_same) {
        out_dev = amd_devs[0];
        return true;
    }
    std::vector<uint32_t> supported_devs;
    for (uint32_t dev : amd_devs) {
        if (has_network(from_device_id(0x1002u, dev))) supported_devs.push_back(dev);
    }
    if (!supported_devs.empty()) {
        const GpuArch sup_arch = from_device_id(0x1002u, supported_devs[0]);
        bool sup_same = true;
        for (size_t i = 1; i < supported_devs.size(); ++i) {
            if (from_device_id(0x1002u, supported_devs[i]) != sup_arch) {
                sup_same = false;
                break;
            }
        }
        if (sup_same) {
            out_dev = supported_devs[0];
            return true;
        }
    }
    conflict_how = "ambiguous AMD display adapters in Wine's device registry (";
    for (size_t j = 0; j < amd_devs.size(); ++j) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%s1002:%04x=%s", j ? ", " : "",
                      unsigned(amd_devs[j]), name(from_device_id(0x1002u, amd_devs[j])));
        conflict_how += buf;
    }
    conflict_how += ")";
    return false;
}
#endif
}  // namespace detail

inline Identity identify(VkPhysicalDevice physical, bool manual = true) {
    VkPhysicalDeviceIDProperties idp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &idp};
    VkPhysicalDeviceProperties2 asked{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
    vkGetPhysicalDeviceProperties2(physical, &asked);
    uint8_t key[VK_UUID_SIZE]{};
    bool is_luid = false;
    detail::make_key(idp, key, is_luid);
    const bool has_key = is_luid || std::any_of(key, key + VK_UUID_SIZE, [](uint8_t b) { return b != 0; });
    Identity r;
    bool hit = false;
    if (has_key) {
        std::lock_guard<std::mutex> guard(detail::known_lock());
        hit = detail::find_known(key, is_luid, &r);
    }
    if (hit) {
        if (manual) r = with_manual(r);
        return r;
    }
    const VkPhysicalDeviceProperties& props = asked.properties;
    if (props.vendorID == 0x1002u) {
        r = decide(0, "no driver compiler probe on Linux", "the Vulkan loader reports them", props.vendorID, props.deviceID);
    } else {
#ifdef _WIN32
        const bool driver_is_amd =
            drv.driverID == VK_DRIVER_ID_MESA_RADV ||
            drv.driverID == VK_DRIVER_ID_AMD_PROPRIETARY ||
            drv.driverID == VK_DRIVER_ID_AMD_OPEN_SOURCE;
        const bool may_probe_reg = detail::is_wine_runtime() && (drv.driverID == 0 || driver_is_amd);
        uint32_t reg_dev = 0;
        std::string conflict_how;
        if (may_probe_reg && detail::registry_amd_device_id(idp.deviceLUIDValid ? idp.deviceLUID : nullptr,
                                                            props.vendorID, driver_is_amd, reg_dev, conflict_how)) {
            r = decide(0, "no driver compiler probe on Linux", "Wine's device registry reports them", 0x1002u, reg_dev);
        } else if (!conflict_how.empty()) {
            r.arch = GpuArch::unknown;
            r.how = conflict_how;
        } else {
            r = decide(0, "no driver compiler probe on Linux", "the Vulkan loader reports them", props.vendorID, props.deviceID);
        }
#else
        r = decide(0, "no driver compiler probe on Linux", "the Vulkan loader reports them", props.vendorID, props.deviceID);
#endif
    }
    if (has_key) {
        std::lock_guard<std::mutex> guard(detail::known_lock());
        if (!detail::find_known(key, is_luid, nullptr))
            detail::save_known(key, is_luid, r);
    }
    if (manual) r = with_manual(r);
    return r;
}

inline GpuArch of(VkPhysicalDevice physical, std::string* how = nullptr, bool manual = true) {
    const Identity id = identify(physical, manual);
    if (how) *how = id.how;
    return id.arch;
}

}  // namespace nr::arch
