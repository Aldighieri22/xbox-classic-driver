#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <setupapi.h>
#include <objbase.h>

#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <string>
#include <vector>

namespace xbox_xid {

inline std::wstring ToUpperW(std::wstring s) {
    for (wchar_t& c : s) c = static_cast<wchar_t>(std::towupper(c));
    return s;
}

inline std::wstring FormatVidPidW(uint16_t vid, uint16_t pid) {
    wchar_t buf[32];
    std::swprintf(buf, 32, L"VID_%04X&PID_%04X", vid, pid);
    return buf;
}

inline bool IsKnownMicrosoftXboxClassicId(const std::wstring& upper_inst_id) {
    static constexpr const wchar_t* kKnownIds[] = {
        L"VID_045E&PID_0202",  // Xbox Controller (Duke)
        L"VID_045E&PID_0285",  // Xbox Controller S (Japan)
        L"VID_045E&PID_0287",  // Xbox Controller S
        L"VID_045E&PID_0288",  // Xbox Controller S v2
        L"VID_045E&PID_0289",  // Xbox Controller S (US v2)
    };
    for (const wchar_t* id : kKnownIds) {
        if (upper_inst_id.find(id) != std::wstring::npos) return true;
    }
    return false;
}

inline bool HasXboxXidCompatibleClass(HDEVINFO dev_info, PSP_DEVINFO_DATA dev_data) {
    wchar_t buf[1024]{};
    DWORD req_size = 0;
    if (!SetupDiGetDeviceRegistryPropertyW(
            dev_info, dev_data, SPDRP_COMPATIBLEIDS, nullptr,
            reinterpret_cast<PBYTE>(buf), sizeof(buf) - sizeof(wchar_t), &req_size)) {
        return false;
    }
    for (const wchar_t* p = buf; *p != L'\0'; p += std::wcslen(p) + 1) {
        std::wstring entry = ToUpperW(p);
        if (entry.find(L"CLASS_58&SUBCLASS_42") != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

inline bool ExtractVidPidTag(const std::wstring& upper_inst_id, std::wstring& out_tag) {
    size_t pos = upper_inst_id.find(L"VID_");
    if (pos == std::wstring::npos || pos + 17 > upper_inst_id.size()) return false;
    out_tag = upper_inst_id.substr(pos, 17);  // VID_XXXX&PID_YYYY
    return true;
}

inline std::wstring ResolveDeviceInterfacePath(const GUID& guid, const std::wstring& upper_vid_pid) {
    HDEVINFO dev_info = SetupDiGetClassDevsW(
        &guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (dev_info == INVALID_HANDLE_VALUE) return {};

    SP_DEVICE_INTERFACE_DATA iface_data{};
    iface_data.cbSize = sizeof(iface_data);
    std::wstring result;

    for (DWORD idx = 0;
         SetupDiEnumDeviceInterfaces(dev_info, nullptr, &guid, idx, &iface_data); ++idx) {
        DWORD req_size = 0;
        SetupDiGetDeviceInterfaceDetailW(dev_info, &iface_data, nullptr, 0, &req_size, nullptr);
        if (req_size == 0) continue;

        std::vector<uint8_t> detail_buf(req_size);
        auto* detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(detail_buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(dev_info, &iface_data, detail, req_size, nullptr, nullptr)) {
            if (upper_vid_pid.empty() ||
                ToUpperW(detail->DevicePath).find(upper_vid_pid) != std::wstring::npos) {
                result = detail->DevicePath;
                break;
            }
        }
    }
    SetupDiDestroyDeviceInfoList(dev_info);
    return result;
}

inline bool FindXboxWinUsbDevice(uint16_t cfg_vid, uint16_t cfg_pid,
                                 std::wstring& out_dev_path, std::wstring& out_vid_pid) {
    HDEVINFO dev_info = SetupDiGetClassDevsW(
        nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (dev_info == INVALID_HANDLE_VALUE) return false;

    std::wstring cfg_tag = FormatVidPidW(cfg_vid, cfg_pid);
    SP_DEVINFO_DATA dev_data{};
    dev_data.cbSize = sizeof(dev_data);
    bool found = false;

    for (DWORD idx = 0; SetupDiEnumDeviceInfo(dev_info, idx, &dev_data); ++idx) {
        wchar_t inst_id[512]{};
        if (!SetupDiGetDeviceInstanceIdW(dev_info, &dev_data, inst_id, 512, nullptr)) {
            continue;
        }
        std::wstring upper_id = ToUpperW(inst_id);
        bool matches = (upper_id.find(cfg_tag) != std::wstring::npos) ||
                       IsKnownMicrosoftXboxClassicId(upper_id) ||
                       HasXboxXidCompatibleClass(dev_info, &dev_data);
        if (!matches) continue;

        HKEY hkey = SetupDiOpenDevRegKey(
            dev_info, &dev_data, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (hkey == INVALID_HANDLE_VALUE) continue;

        wchar_t guid_buf[256]{};
        DWORD size = sizeof(guid_buf);
        GUID iface_guid{};
        if (RegQueryValueExW(hkey, L"DeviceInterfaceGUIDs", nullptr, nullptr,
                             reinterpret_cast<LPBYTE>(guid_buf), &size) == ERROR_SUCCESS &&
            SUCCEEDED(CLSIDFromString(guid_buf, &iface_guid))) {
            std::wstring vid_pid;
            ExtractVidPidTag(upper_id, vid_pid);
            std::wstring dev_path = ResolveDeviceInterfacePath(iface_guid, vid_pid);
            if (!dev_path.empty()) {
                out_dev_path = std::move(dev_path);
                out_vid_pid = !vid_pid.empty() ? vid_pid : cfg_tag;
                found = true;
            }
        }
        RegCloseKey(hkey);
        if (found) break;
    }

    SetupDiDestroyDeviceInfoList(dev_info);
    return found;
}

}  // namespace xbox_xid
