/*
 * Xbox Classic (Original Xbox) USB Controller -> Virtual Xbox 360 (ViGEmBus)
 * Native C++ implementation using Windows WinUSB + SetupAPI + ViGEmClient,
 * with System Tray UI (Start/Pause, Test Controller, About, Donate, Exit).
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <shellapi.h>
#include <setupapi.h>
#include <winusb.h>
#include <objbase.h>

#include <ViGEm/Client.h>

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr uint16_t DEFAULT_VID = 0x045E;
constexpr uint16_t DEFAULT_PID = 0x0289;
constexpr size_t XID_REPORT_SIZE = 20;

constexpr UINT WM_TRAYICON = WM_APP + 1;
constexpr UINT WM_DRIVER_STATUS = WM_APP + 2;
constexpr UINT ID_TRAY_ICON = 1;
constexpr UINT IDM_TOGGLE = 1001;
constexpr UINT IDM_TESTER = 1002;
constexpr UINT IDM_AUTOSTART = 1003;
constexpr UINT IDM_ABOUT = 1004;
constexpr UINT IDM_DONATE = 1005;
constexpr UINT IDM_EXIT = 1006;

constexpr const wchar_t* kRunRegKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const wchar_t* kRunValueName = L"XboxClassicDriver";

constexpr const wchar_t* kDonateUrl =
    L"https://www.paypal.com/donate/?business=MQVX7JU9V9EDW&no_recurring=0&currency_code=BRL";

std::atomic<bool> g_cli_running{true};

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_CLOSE_EVENT ||
        ctrl_type == CTRL_BREAK_EVENT) {
        g_cli_running = false;
        return TRUE;
    }
    return FALSE;
}

struct DriverConfig {
    uint16_t vid = DEFAULT_VID;
    uint16_t pid = DEFAULT_PID;
    int poll_timeout_ms = 100;
    int analog_button_threshold = 32;
    int deadzone_left_stick = 4000;
    int deadzone_right_stick = 4000;
    int deadzone_left_trigger = 5;
    int deadzone_right_trigger = 5;
    bool rumble_enabled = true;
    std::unordered_map<std::string, USHORT> button_map;
};

USHORT ParseXusbButton(const std::string& name) {
    static const std::unordered_map<std::string, USHORT> kMap = {
        {"DPAD_UP", XUSB_GAMEPAD_DPAD_UP},
        {"DPAD_DOWN", XUSB_GAMEPAD_DPAD_DOWN},
        {"DPAD_LEFT", XUSB_GAMEPAD_DPAD_LEFT},
        {"DPAD_RIGHT", XUSB_GAMEPAD_DPAD_RIGHT},
        {"START", XUSB_GAMEPAD_START},
        {"BACK", XUSB_GAMEPAD_BACK},
        {"LEFT_THUMB", XUSB_GAMEPAD_LEFT_THUMB},
        {"RIGHT_THUMB", XUSB_GAMEPAD_RIGHT_THUMB},
        {"LEFT_SHOULDER", XUSB_GAMEPAD_LEFT_SHOULDER},
        {"RIGHT_SHOULDER", XUSB_GAMEPAD_RIGHT_SHOULDER},
        {"GUIDE", XUSB_GAMEPAD_GUIDE},
        {"A", XUSB_GAMEPAD_A},
        {"B", XUSB_GAMEPAD_B},
        {"X", XUSB_GAMEPAD_X},
        {"Y", XUSB_GAMEPAD_Y},
    };
    std::string upper;
    upper.reserve(name.size());
    for (char c : name) {
        upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    auto it = kMap.find(upper);
    return (it != kMap.end()) ? it->second : 0;
}

DriverConfig DefaultConfig() {
    DriverConfig cfg;
    cfg.button_map = {
        {"dpad_up", XUSB_GAMEPAD_DPAD_UP},
        {"dpad_down", XUSB_GAMEPAD_DPAD_DOWN},
        {"dpad_left", XUSB_GAMEPAD_DPAD_LEFT},
        {"dpad_right", XUSB_GAMEPAD_DPAD_RIGHT},
        {"start", XUSB_GAMEPAD_START},
        {"back", XUSB_GAMEPAD_BACK},
        {"left_thumb", XUSB_GAMEPAD_LEFT_THUMB},
        {"right_thumb", XUSB_GAMEPAD_RIGHT_THUMB},
        {"a", XUSB_GAMEPAD_A},
        {"b", XUSB_GAMEPAD_B},
        {"x", XUSB_GAMEPAD_X},
        {"y", XUSB_GAMEPAD_Y},
        {"white", XUSB_GAMEPAD_LEFT_SHOULDER},
        {"black", XUSB_GAMEPAD_RIGHT_SHOULDER},
    };
    return cfg;
}

bool ExtractJsonString(const std::string& json, const std::string& key, std::string& out) {
    std::string pattern = "\"" + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) return false;
    size_t q1 = json.find('"', pos + 1);
    if (q1 == std::string::npos) return false;
    size_t q2 = json.find('"', q1 + 1);
    if (q2 == std::string::npos) return false;
    out = json.substr(q1 + 1, q2 - q1 - 1);
    return true;
}

bool ExtractJsonInt(const std::string& json, const std::string& key, int& out) {
    std::string pattern = "\"" + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) return false;
    pos++;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) pos++;
    if (pos >= json.size()) return false;
    char* end = nullptr;
    long val = std::strtol(json.c_str() + pos, &end, 0);
    if (end == json.c_str() + pos) return false;
    out = static_cast<int>(val);
    return true;
}

DriverConfig LoadConfigFile(const std::string& path) {
    DriverConfig cfg = DefaultConfig();
    std::ifstream file(path);
    if (!file.is_open()) {
        return cfg;
    }
    std::ostringstream ss;
    ss << file.rdbuf();
    std::string json = ss.str();

    std::string s;
    int v = 0;
    if (ExtractJsonString(json, "vid", s)) cfg.vid = static_cast<uint16_t>(std::strtoul(s.c_str(), nullptr, 0));
    if (ExtractJsonString(json, "pid", s)) cfg.pid = static_cast<uint16_t>(std::strtoul(s.c_str(), nullptr, 0));
    if (ExtractJsonInt(json, "poll_timeout_ms", v)) cfg.poll_timeout_ms = v;
    if (ExtractJsonInt(json, "analog_button_threshold", v)) cfg.analog_button_threshold = v;
    if (ExtractJsonInt(json, "left_stick", v)) cfg.deadzone_left_stick = v;
    if (ExtractJsonInt(json, "right_stick", v)) cfg.deadzone_right_stick = v;
    if (ExtractJsonInt(json, "left_trigger", v)) cfg.deadzone_left_trigger = v;
    if (ExtractJsonInt(json, "right_trigger", v)) cfg.deadzone_right_trigger = v;

    size_t rumble_pos = json.find("\"rumble_enabled\"");
    if (rumble_pos != std::string::npos) {
        size_t false_pos = json.find("false", rumble_pos);
        size_t true_pos = json.find("true", rumble_pos);
        if (false_pos != std::string::npos && (true_pos == std::string::npos || false_pos < true_pos)) {
            if (false_pos - rumble_pos < 30) cfg.rumble_enabled = false;
        }
    }

    const char* src_keys[] = {
        "dpad_up", "dpad_down", "dpad_left", "dpad_right",
        "start", "back", "left_thumb", "right_thumb",
        "a", "b", "x", "y", "white", "black"
    };
    for (const char* k : src_keys) {
        if (ExtractJsonString(json, k, s)) {
            USHORT btn = ParseXusbButton(s);
            if (btn != 0) cfg.button_map[k] = btn;
        }
    }
    return cfg;
}

struct XIDState {
    std::unordered_map<std::string, bool> buttons;
    uint8_t left_trigger = 0;
    uint8_t right_trigger = 0;
    int16_t left_x = 0;
    int16_t left_y = 0;
    int16_t right_x = 0;
    int16_t right_y = 0;
};

int16_t ReadInt16LE(const uint8_t* p) {
    return static_cast<int16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

bool ParseXIDReport(const uint8_t* data, size_t len, int threshold, XIDState& out) {
    if (len < XID_REPORT_SIZE) return false;
    uint8_t mask = data[2];
    out.buttons["dpad_up"]     = (mask & 0x01) != 0;
    out.buttons["dpad_down"]   = (mask & 0x02) != 0;
    out.buttons["dpad_left"]   = (mask & 0x04) != 0;
    out.buttons["dpad_right"]  = (mask & 0x08) != 0;
    out.buttons["start"]       = (mask & 0x10) != 0;
    out.buttons["back"]        = (mask & 0x20) != 0;
    out.buttons["left_thumb"]  = (mask & 0x40) != 0;
    out.buttons["right_thumb"] = (mask & 0x80) != 0;

    out.buttons["a"]     = data[4] >= threshold;
    out.buttons["b"]     = data[5] >= threshold;
    out.buttons["x"]     = data[6] >= threshold;
    out.buttons["y"]     = data[7] >= threshold;
    out.buttons["black"] = data[8] >= threshold;
    out.buttons["white"] = data[9] >= threshold;

    out.left_trigger  = data[10];
    out.right_trigger = data[11];
    out.left_x  = ReadInt16LE(data + 12);
    out.left_y  = ReadInt16LE(data + 14);
    out.right_x = ReadInt16LE(data + 16);
    out.right_y = ReadInt16LE(data + 18);
    return true;
}

int16_t ApplyAxisDeadzone(int16_t value, int deadzone) {
    int abs_val = std::abs(static_cast<int>(value));
    if (abs_val <= deadzone) return 0;
    constexpr double kMax = 32767.0;
    double scaled = (abs_val - deadzone) / (kMax - deadzone) * kMax;
    int res = static_cast<int>(scaled) * (value > 0 ? 1 : -1);
    if (res > 32767) res = 32767;
    if (res < -32768) res = -32768;
    return static_cast<int16_t>(res);
}

uint8_t ApplyTriggerDeadzone(uint8_t value, int deadzone) {
    if (value <= deadzone) return 0;
    double scaled = (static_cast<double>(value) - deadzone) / (255.0 - deadzone) * 255.0;
    int res = static_cast<int>(scaled);
    if (res > 255) res = 255;
    if (res < 0) res = 0;
    return static_cast<uint8_t>(res);
}

class XboxClassicWinUSB {
public:
    ~XboxClassicWinUSB() { Close(); }

    bool Connect(uint16_t vid, uint16_t pid, ULONG timeout_ms, bool quiet = false) {
        GUID iface_guid{};
        if (!FindDeviceInterfaceGuid(vid, pid, iface_guid)) {
            if (!quiet) {
                std::cerr << "Controle USB (VID=0x" << std::hex << vid
                          << " PID=0x" << pid << std::dec
                          << ") nao encontrado ou sem driver WinUSB.\n";
            }
            return false;
        }

        std::wstring dev_path = GetDevicePath(iface_guid, vid, pid);
        if (dev_path.empty()) {
            if (!quiet) std::cerr << "Nao foi possivel obter o caminho da interface WinUSB.\n";
            return false;
        }

        dev_handle_ = CreateFileW(
            dev_path.c_str(),
            GENERIC_WRITE | GENERIC_READ,
            FILE_SHARE_WRITE | FILE_SHARE_READ,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
            nullptr);
        if (dev_handle_ == INVALID_HANDLE_VALUE) {
            if (!quiet) std::cerr << "CreateFileW falhou (erro " << GetLastError() << ").\n";
            return false;
        }

        if (!WinUsb_Initialize(dev_handle_, &winusb_handle_)) {
            if (!quiet) std::cerr << "WinUsb_Initialize falhou (erro " << GetLastError() << ").\n";
            Close();
            return false;
        }

        USB_INTERFACE_DESCRIPTOR iface_desc{};
        if (!WinUsb_QueryInterfaceSettings(winusb_handle_, 0, &iface_desc)) {
            Close();
            return false;
        }

        for (UCHAR i = 0; i < iface_desc.bNumEndpoints; ++i) {
            WINUSB_PIPE_INFORMATION pipe{};
            if (WinUsb_QueryPipe(winusb_handle_, 0, i, &pipe)) {
                if (pipe.PipeType == UsbdPipeTypeInterrupt) {
                    if (USB_ENDPOINT_DIRECTION_IN(pipe.PipeId) && pipe_in_ == 0) {
                        pipe_in_ = pipe.PipeId;
                        max_packet_in_ = pipe.MaximumPacketSize ? pipe.MaximumPacketSize : 32;
                    } else if (USB_ENDPOINT_DIRECTION_OUT(pipe.PipeId) && pipe_out_ == 0) {
                        pipe_out_ = pipe.PipeId;
                    }
                }
            }
        }

        if (pipe_in_ == 0) {
            Close();
            return false;
        }

        WinUsb_SetPipePolicy(winusb_handle_, pipe_in_, PIPE_TRANSFER_TIMEOUT,
                             sizeof(timeout_ms), &timeout_ms);
        if (pipe_out_ != 0) {
            WinUsb_SetPipePolicy(winusb_handle_, pipe_out_, PIPE_TRANSFER_TIMEOUT,
                                 sizeof(timeout_ms), &timeout_ms);
        }
        return true;
    }

    enum class ReadStatus { Ok, Timeout, Error };

    ReadStatus ReadReport(std::vector<uint8_t>& buf) {
        buf.resize(max_packet_in_);
        ULONG bytes_read = 0;
        if (!WinUsb_ReadPipe(winusb_handle_, pipe_in_, buf.data(),
                             static_cast<ULONG>(buf.size()), &bytes_read, nullptr)) {
            DWORD err = GetLastError();
            if (err == ERROR_SEM_TIMEOUT || err == ERROR_IO_PENDING) {
                return ReadStatus::Timeout;
            }
            return ReadStatus::Error;
        }
        buf.resize(bytes_read);
        return (bytes_read >= XID_REPORT_SIZE) ? ReadStatus::Ok : ReadStatus::Timeout;
    }

    void SetRumble(uint8_t left_motor, uint8_t right_motor) {
        if (winusb_handle_ == nullptr || pipe_out_ == 0) return;
        uint8_t pkt[6] = {0x00, 0x06, 0x00, left_motor, 0x00, right_motor};
        ULONG written = 0;
        WinUsb_WritePipe(winusb_handle_, pipe_out_, pkt, sizeof(pkt), &written, nullptr);
    }

    UCHAR PipeIn() const { return pipe_in_; }
    UCHAR PipeOut() const { return pipe_out_; }

    void Close() {
        if (winusb_handle_ != nullptr) {
            SetRumble(0, 0);
            WinUsb_Free(winusb_handle_);
            winusb_handle_ = nullptr;
        }
        if (dev_handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(dev_handle_);
            dev_handle_ = INVALID_HANDLE_VALUE;
        }
        pipe_in_ = 0;
        pipe_out_ = 0;
    }

private:
    static std::wstring FormatVidPid(uint16_t vid, uint16_t pid) {
        wchar_t buf[32];
        std::swprintf(buf, 32, L"VID_%04X&PID_%04X", vid, pid);
        return buf;
    }

    static std::wstring ToUpper(std::wstring s) {
        for (wchar_t& c : s) c = towupper(c);
        return s;
    }

    static bool FindDeviceInterfaceGuid(uint16_t vid, uint16_t pid, GUID& out_guid) {
        HDEVINFO dev_info = SetupDiGetClassDevsW(
            nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
        if (dev_info == INVALID_HANDLE_VALUE) return false;

        std::wstring target = FormatVidPid(vid, pid);
        SP_DEVINFO_DATA dev_data{};
        dev_data.cbSize = sizeof(dev_data);

        bool found = false;
        for (DWORD idx = 0; SetupDiEnumDeviceInfo(dev_info, idx, &dev_data); ++idx) {
            wchar_t inst_id[512]{};
            if (!SetupDiGetDeviceInstanceIdW(dev_info, &dev_data, inst_id, 512, nullptr)) {
                continue;
            }
            if (ToUpper(inst_id).find(target) == std::wstring::npos) {
                continue;
            }
            HKEY hkey = SetupDiOpenDevRegKey(
                dev_info, &dev_data, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
            if (hkey == INVALID_HANDLE_VALUE) continue;

            wchar_t guid_buf[256]{};
            DWORD size = sizeof(guid_buf);
            DWORD type = 0;
            if (RegQueryValueExW(hkey, L"DeviceInterfaceGUIDs", nullptr, &type,
                                 reinterpret_cast<LPBYTE>(guid_buf), &size) == ERROR_SUCCESS) {
                if (SUCCEEDED(CLSIDFromString(guid_buf, &out_guid))) {
                    found = true;
                }
            }
            RegCloseKey(hkey);
            if (found) break;
        }
        SetupDiDestroyDeviceInfoList(dev_info);
        return found;
    }

    static std::wstring GetDevicePath(const GUID& guid, uint16_t vid, uint16_t pid) {
        HDEVINFO dev_info = SetupDiGetClassDevsW(
            &guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (dev_info == INVALID_HANDLE_VALUE) return {};

        std::wstring target = FormatVidPid(vid, pid);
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
                if (ToUpper(detail->DevicePath).find(target) != std::wstring::npos) {
                    result = detail->DevicePath;
                    break;
                }
            }
        }
        SetupDiDestroyDeviceInfoList(dev_info);
        return result;
    }

    HANDLE dev_handle_ = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE winusb_handle_ = nullptr;
    UCHAR pipe_in_ = 0;
    UCHAR pipe_out_ = 0;
    USHORT max_packet_in_ = 32;
};

VOID CALLBACK OnVigemNotification(
    PVIGEM_CLIENT /*client*/,
    PVIGEM_TARGET /*target*/,
    UCHAR large_motor,
    UCHAR small_motor,
    UCHAR /*led_number*/,
    LPVOID user_data) {
    auto* usb = static_cast<XboxClassicWinUSB*>(user_data);
    if (usb != nullptr) {
        usb->SetRumble(large_motor, small_motor);
    }
}

void PrintMonitor(XboxClassicWinUSB& usb, const DriverConfig& cfg, bool show_raw) {
    std::cout << "Modo monitor ativo. Pressione botoes no controle (Ctrl+C para sair)...\n";
    std::vector<uint8_t> pkt;
    std::string last_line;
    while (g_cli_running) {
        auto st = usb.ReadReport(pkt);
        if (st == XboxClassicWinUSB::ReadStatus::Timeout) continue;
        if (st == XboxClassicWinUSB::ReadStatus::Error) break;

        XIDState state;
        if (!ParseXIDReport(pkt.data(), pkt.size(), cfg.analog_button_threshold, state)) continue;

        std::ostringstream oss;
        if (show_raw) {
            oss << "[";
            for (size_t i = 0; i < pkt.size(); ++i) {
                char hex[4];
                std::snprintf(hex, sizeof(hex), "%02x%s", pkt[i], (i + 1 < pkt.size() ? " " : ""));
                oss << hex;
            }
            oss << "] ";
        }
        oss << "Btns=[";
        bool first = true;
        for (const auto& [k, v] : state.buttons) {
            if (v) {
                if (!first) oss << ",";
                oss << k;
                first = false;
            }
        }
        oss << "] LT=" << static_cast<int>(state.left_trigger)
            << " RT=" << static_cast<int>(state.right_trigger)
            << " L=(" << state.left_x << "," << state.left_y << ")"
            << " R=(" << state.right_x << "," << state.right_y << ")";

        std::string line = oss.str();
        if (line != last_line) {
            std::cout << line << "\n";
            last_line = std::move(line);
        }
    }
}

// ---------- Systray State & Worker ----------

enum class DriverState { Paused, WaitingUSB, Active, VigemError };

std::atomic<bool> g_app_running{true};
std::atomic<bool> g_driver_enabled{true};
std::atomic<DriverState> g_driver_state{DriverState::WaitingUSB};
std::string g_config_path = "config.json";
fs::path g_exe_dir;
HWND g_tray_hwnd = nullptr;
NOTIFYICONDATAW g_nid{};
std::thread g_worker_thread;
std::mutex g_worker_ctrl_mutex;

void UpdateTrayTooltip() {
    if (!g_tray_hwnd) return;
    const wchar_t* tip = L"Xbox Classic Driver";
    switch (g_driver_state.load()) {
        case DriverState::Paused:     tip = L"Xbox Classic Driver - Pausado"; break;
        case DriverState::WaitingUSB: tip = L"Xbox Classic Driver - Aguardando controle USB..."; break;
        case DriverState::Active:     tip = L"Xbox Classic Driver - Ativo (Xbox 360)"; break;
        case DriverState::VigemError: tip = L"Xbox Classic Driver - Erro no ViGEmBus"; break;
    }
    std::wcsncpy(g_nid.szTip, tip, ARRAYSIZE(g_nid.szTip) - 1);
    g_nid.szTip[ARRAYSIZE(g_nid.szTip) - 1] = L'\0';
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

void NotifyStatus(DriverState st) {
    g_driver_state = st;
    if (g_tray_hwnd) {
        PostMessageW(g_tray_hwnd, WM_DRIVER_STATUS, 0, 0);
    }
}

void DriverWorkerLoop() {
    while (g_app_running) {
        if (!g_driver_enabled) {
            NotifyStatus(DriverState::Paused);
            Sleep(100);
            continue;
        }

        DriverConfig cfg = LoadConfigFile(g_config_path);
        XboxClassicWinUSB usb;
        if (!usb.Connect(cfg.vid, cfg.pid, static_cast<ULONG>(cfg.poll_timeout_ms), true)) {
            NotifyStatus(DriverState::WaitingUSB);
            for (int i = 0; i < 10 && g_app_running && g_driver_enabled; ++i) {
                Sleep(100);
            }
            continue;
        }

        PVIGEM_CLIENT client = vigem_alloc();
        if (!client || !VIGEM_SUCCESS(vigem_connect(client))) {
            if (client) vigem_free(client);
            usb.Close();
            NotifyStatus(DriverState::VigemError);
            for (int i = 0; i < 20 && g_app_running && g_driver_enabled; ++i) {
                Sleep(100);
            }
            continue;
        }

        PVIGEM_TARGET target = vigem_target_x360_alloc();
        if (!VIGEM_SUCCESS(vigem_target_add(client, target))) {
            vigem_target_free(target);
            vigem_disconnect(client);
            vigem_free(client);
            usb.Close();
            NotifyStatus(DriverState::VigemError);
            Sleep(1000);
            continue;
        }

        if (cfg.rumble_enabled) {
            vigem_target_x360_register_notification(client, target, &OnVigemNotification, &usb);
        }

        NotifyStatus(DriverState::Active);
        std::vector<uint8_t> pkt;
        XUSB_REPORT report{};

        while (g_app_running && g_driver_enabled) {
            auto st = usb.ReadReport(pkt);
            if (st == XboxClassicWinUSB::ReadStatus::Timeout) continue;
            if (st == XboxClassicWinUSB::ReadStatus::Error) break;

            XIDState state;
            if (!ParseXIDReport(pkt.data(), pkt.size(), cfg.analog_button_threshold, state)) continue;

            USHORT wButtons = 0;
            for (const auto& [src_name, target_bit] : cfg.button_map) {
                auto it = state.buttons.find(src_name);
                if (it != state.buttons.end() && it->second) {
                    wButtons |= target_bit;
                }
            }
            report.wButtons = wButtons;
            report.bLeftTrigger  = ApplyTriggerDeadzone(state.left_trigger, cfg.deadzone_left_trigger);
            report.bRightTrigger = ApplyTriggerDeadzone(state.right_trigger, cfg.deadzone_right_trigger);
            report.sThumbLX = ApplyAxisDeadzone(state.left_x, cfg.deadzone_left_stick);
            report.sThumbLY = ApplyAxisDeadzone(state.left_y, cfg.deadzone_left_stick);
            report.sThumbRX = ApplyAxisDeadzone(state.right_x, cfg.deadzone_right_stick);
            report.sThumbRY = ApplyAxisDeadzone(state.right_y, cfg.deadzone_right_stick);

            vigem_target_x360_update(client, target, report);
        }

        if (cfg.rumble_enabled) {
            vigem_target_x360_unregister_notification(target);
        }
        vigem_target_remove(client, target);
        vigem_target_free(target);
        vigem_disconnect(client);
        vigem_free(client);
        usb.Close();
    }
}

bool IsAutoStartEnabled() {
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegKey, 0, KEY_READ, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD size = 0;
    bool exists = (RegQueryValueExW(hkey, kRunValueName, nullptr, &type, nullptr, &size) == ERROR_SUCCESS);
    RegCloseKey(hkey);
    return exists;
}

void SetAutoStartEnabled(bool enable) {
    HKEY hkey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunRegKey, 0, nullptr, 0, KEY_WRITE, nullptr, &hkey, nullptr) != ERROR_SUCCESS) {
        return;
    }
    if (enable) {
        wchar_t exe_path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(exe_path) + L"\"";
        RegSetValueExW(hkey, kRunValueName, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(cmd.c_str()),
                       static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(hkey, kRunValueName);
    }
    RegCloseKey(hkey);
}

void LaunchTesterPaused() {
    bool was_enabled = g_driver_enabled.exchange(false);
    // Give worker a moment to release WinUSB handle
    Sleep(250);

    fs::path tester_path = g_exe_dir / "xbox_classic_tester.exe";
    if (!fs::exists(tester_path)) {
        MessageBoxW(nullptr,
                    L"Arquivo 'xbox_classic_tester.exe' nao encontrado na mesma pasta.",
                    L"Xbox Classic Driver", MB_OK | MB_ICONWARNING);
        if (was_enabled) g_driver_enabled = true;
        return;
    }

    std::wstring tester_w = tester_path.wstring();
    std::wstring dir_w = g_exe_dir.wstring();

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"open";
    sei.lpFile = tester_w.c_str();
    sei.lpDirectory = dir_w.c_str();
    sei.nShow = SW_SHOWNORMAL;

    if (ShellExecuteExW(&sei) && sei.hProcess) {
        std::thread([hProc = sei.hProcess, was_enabled]() {
            WaitForSingleObject(hProc, INFINITE);
            CloseHandle(hProc);
            if (was_enabled && g_app_running) {
                g_driver_enabled = true;
            }
        }).detach();
    } else if (was_enabled) {
        g_driver_enabled = true;
    }
}

void ShowAboutDialog(HWND hwnd) {
    MessageBoxW(
        hwnd,
        L"Xbox Classic Controller Driver\n"
        L"Vers\u00E3o 1.1 - Dezembro 2026\n\n"
        L"Criado Por Tales Aldighieri Moraes by Antigravity\n"
        L"Contato: aldighieri@ymail.com",
        L"Sobre - Xbox Classic Driver",
        MB_OK | MB_ICONINFORMATION);
}

void ShowTrayMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    bool enabled = g_driver_enabled.load();
    bool autostart = IsAutoStartEnabled();
    AppendMenuW(menu, MF_STRING, IDM_TOGGLE, enabled ? L"Pausar Driver" : L"Iniciar Driver");
    AppendMenuW(menu, MF_STRING, IDM_TESTER, L"Testar Controle");
    AppendMenuW(menu, MF_STRING | (autostart ? MF_CHECKED : MF_UNCHECKED),
                IDM_AUTOSTART, L"Iniciar com o Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_ABOUT, L"Sobre");
    AppendMenuW(menu, MF_STRING, IDM_DONATE, L"Donate (PayPal)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Sair");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

LRESULT CALLBACK TrayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_DRIVER_STATUS:
            UpdateTrayTooltip();
            return 0;

        case WM_TRAYICON:
            if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                ShowTrayMenu(hwnd);
            } else if (lp == WM_LBUTTONDBLCLK) {
                g_driver_enabled = !g_driver_enabled.load();
            }
            return 0;

        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case IDM_TOGGLE:
                    g_driver_enabled = !g_driver_enabled.load();
                    break;
                case IDM_TESTER:
                    LaunchTesterPaused();
                    break;
                case IDM_AUTOSTART:
                    SetAutoStartEnabled(!IsAutoStartEnabled());
                    break;
                case IDM_ABOUT:
                    ShowAboutDialog(hwnd);
                    break;
                case IDM_DONATE:
                    ShellExecuteW(nullptr, L"open", kDonateUrl, nullptr, nullptr, SW_SHOWNORMAL);
                    break;
                case IDM_EXIT:
                    g_app_running = false;
                    g_driver_enabled = false;
                    Shell_NotifyIconW(NIM_DELETE, &g_nid);
                    PostQuitMessage(0);
                    break;
            }
            return 0;

        case WM_DESTROY:
            g_app_running = false;
            g_driver_enabled = false;
            Shell_NotifyIconW(NIM_DELETE, &g_nid);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int RunTrayApp(HINSTANCE hInstance) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TrayWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"XboxClassicDriverTrayClass";
    RegisterClassExW(&wc);

    g_tray_hwnd = CreateWindowExW(0, wc.lpszClassName, L"XboxClassicDriverTray",
                                  0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInstance, nullptr);

    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_tray_hwnd;
    g_nid.uID = ID_TRAY_ICON;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(1));
    std::wcscpy(g_nid.szTip, L"Xbox Classic Driver - Iniciando...");
    Shell_NotifyIconW(NIM_ADD, &g_nid);

    g_worker_thread = std::thread(DriverWorkerLoop);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_app_running = false;
    g_driver_enabled = false;
    if (g_worker_thread.joinable()) g_worker_thread.join();
    return 0;
}

void AttachParentConsoleForCli() {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* f = nullptr;
        freopen_s(&f, "CONOUT$", "w", stdout);
        freopen_s(&f, "CONOUT$", "w", stderr);
        std::cout << std::unitbuf;
        std::cerr << std::unitbuf;
    }
}

}  // namespace

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int) {
    int argc = 0;
    LPWSTR* argv_w = CommandLineToArgvW(GetCommandLineW(), &argc);

    wchar_t exe_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    g_exe_dir = fs::path(exe_path).parent_path();
    g_config_path = (g_exe_dir / "config.json").string();

    bool monitor = false;
    bool raw = false;
    bool self_test = false;
    bool help = false;

    for (int i = 1; i < argc; ++i) {
        std::wstring warg = argv_w[i];
        std::string arg(warg.begin(), warg.end());
        if (arg == "--monitor") {
            monitor = true;
        } else if (arg == "--raw") {
            raw = true;
        } else if (arg == "--test") {
            self_test = true;
        } else if (arg == "--help" || arg == "-h") {
            help = true;
        } else if (arg == "--config" && i + 1 < argc) {
            std::wstring wcfg = argv_w[++i];
            g_config_path = std::string(wcfg.begin(), wcfg.end());
        }
    }
    if (argv_w) LocalFree(argv_w);

    if (help || monitor || self_test) {
        AttachParentConsoleForCli();
        SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

        if (help) {
            std::cout << "Uso: xbox_classic_driver.exe [--config caminho.json] [--monitor] [--raw] [--test]\n";
            return 0;
        }

        DriverConfig cfg = LoadConfigFile(g_config_path);
        XboxClassicWinUSB usb;
        if (!usb.Connect(cfg.vid, cfg.pid, static_cast<ULONG>(cfg.poll_timeout_ms))) {
            return 1;
        }
        std::printf("Conectado ao controle USB VID=0x%04X PID=0x%04X (IN=0x%02X, OUT=0x%02X)\n",
                    cfg.vid, cfg.pid, usb.PipeIn(), usb.PipeOut());

        int rc = 0;
        if (self_test) {
            std::vector<uint8_t> pkt;
            if (usb.ReadReport(pkt) == XboxClassicWinUSB::ReadStatus::Ok) {
                std::printf("Pacote XID (%zu bytes):", pkt.size());
                for (uint8_t b : pkt) std::printf(" %02x", b);
                std::printf("\n");
            }
            PVIGEM_CLIENT client = vigem_alloc();
            if (client && VIGEM_SUCCESS(vigem_connect(client))) {
                std::cout << "ViGEmBus OK!\n";
                vigem_disconnect(client);
                vigem_free(client);
            } else {
                std::cerr << "ViGEmBus nao conectado.\n";
                if (client) vigem_free(client);
                rc = 1;
            }
        } else {
            PrintMonitor(usb, cfg, raw);
        }
        usb.Close();
        return rc;
    }

    // Prevent multiple tray instances
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\XboxClassicDriverTrayMutex");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        return 0;
    }

    int rc = RunTrayApp(hInstance);
    if (mutex) CloseHandle(mutex);
    return rc;
}
