/*
 * Xbox Classic Controller Tester & Remapper (Win32 + GDI+ + WinUSB)
 * Visual controller test (like joy.cpl) with live button/stick/trigger display
 * and interactive button remapping saved to config.json.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <objidl.h>
#include <gdiplus.h>
#include <setupapi.h>
#include <winusb.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace Gdiplus;

namespace {

constexpr uint16_t kDefaultVid = 0x045E;
constexpr uint16_t kDefaultPid = 0x0289;
constexpr size_t kXidReportSize = 20;

constexpr int kWinWidth = 990;
constexpr int kWinHeight = 660;
constexpr int kLeftPanelWidth = 635;
constexpr RECT kLeftPanelRect{0, 0, kLeftPanelWidth, 555};
constexpr int kIdSaveBtn = 2001;
constexpr int kIdResetBtn = 2002;
constexpr int kIdRumbleLeftBtn = 2003;
constexpr int kIdRumbleRightBtn = 2004;
constexpr int kIdRumbleBothBtn = 2005;
constexpr int kIdDzLeftSlider = 2006;
constexpr int kIdDzRightSlider = 2007;
constexpr int kIdComboBase = 3000;

struct MappingEntry {
    const char* src_key;
    const wchar_t* label;
    const char* default_target;
};

const MappingEntry kMappings[] = {
    {"a",          L"A",            "A"},
    {"b",          L"B",            "B"},
    {"x",          L"X",            "X"},
    {"y",          L"Y",            "Y"},
    {"black",      L"Black",        "RIGHT_SHOULDER"},
    {"white",      L"White",        "LEFT_SHOULDER"},
    {"start",      L"Start",        "START"},
    {"back",       L"Back",         "BACK"},
    {"left_thumb", L"L3 (Anal. E)", "LEFT_THUMB"},
    {"right_thumb",L"R3 (Anal. D)", "RIGHT_THUMB"},
    {"dpad_up",    L"D-Pad Cima",   "DPAD_UP"},
    {"dpad_down",  L"D-Pad Baixo",  "DPAD_DOWN"},
    {"dpad_left",  L"D-Pad Esq",    "DPAD_LEFT"},
    {"dpad_right", L"D-Pad Dir",    "DPAD_RIGHT"},
};

const wchar_t* kTargetOptions[] = {
    L"A", L"B", L"X", L"Y",
    L"LEFT_SHOULDER", L"RIGHT_SHOULDER",
    L"START", L"BACK",
    L"LEFT_THUMB", L"RIGHT_THUMB",
    L"DPAD_UP", L"DPAD_DOWN", L"DPAD_LEFT", L"DPAD_RIGHT",
    L"GUIDE"
};

struct ControllerState {
    bool connected = false;
    std::wstring status_text = L"Procurando controle USB (VID_045E&PID_0289)...";
    bool dpad_up = false, dpad_down = false, dpad_left = false, dpad_right = false;
    bool start = false, back = false, l3 = false, r3 = false;
    bool a = false, b = false, x = false, y = false, black = false, white = false;
    uint8_t lt = 0, rt = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
};

struct AppConfig {
    uint16_t vid = kDefaultVid;
    uint16_t pid = kDefaultPid;
    int poll_timeout_ms = 50;
    int analog_threshold = 32;
    int dz_left_stick = 4000;
    int dz_right_stick = 4000;
    int dz_left_trigger = 5;
    int dz_right_trigger = 5;
    bool rumble_enabled = true;
    std::unordered_map<std::string, std::string> button_map;
};

std::mutex g_state_mutex;
std::mutex g_usb_mutex;
WINUSB_INTERFACE_HANDLE g_active_wusb = nullptr;
UCHAR g_active_pipe_out = 0;
ControllerState g_state;
AppConfig g_config;
std::string g_config_path = "config.json";
std::atomic<bool> g_running{true};
HWND g_hwnd = nullptr;
std::vector<HWND> g_combos;
HWND g_dz_left_slider = nullptr;
HWND g_dz_right_slider = nullptr;
HWND g_dz_left_lbl = nullptr;
HWND g_dz_right_lbl = nullptr;
HFONT g_ui_font = nullptr;

int DeadzoneToPercent(int dz) {
    int pct = static_cast<int>(std::lround(static_cast<double>(dz) * 100.0 / 32767.0));
    if (pct < 0) pct = 0;
    if (pct > 50) pct = 50;
    return pct;
}

int PercentToDeadzone(int pct) {
    if (pct <= 0) return 0;
    if (pct > 50) pct = 50;
    return static_cast<int>(std::lround(static_cast<double>(pct) * 32767.0 / 100.0));
}

void InvalidateControllerCanvas() {
    if (g_hwnd) {
        InvalidateRect(g_hwnd, &kLeftPanelRect, FALSE);
    }
}

void SendRumble(uint8_t left_motor, uint8_t right_motor) {
    std::lock_guard<std::mutex> lk(g_usb_mutex);
    if (g_active_wusb == nullptr || g_active_pipe_out == 0) return;
    uint8_t pkt[6] = {0x00, 0x06, 0x00, left_motor, 0x00, right_motor};
    ULONG written = 0;
    WinUsb_WritePipe(g_active_wusb, g_active_pipe_out, pkt, sizeof(pkt), &written, nullptr);
}

void PulseRumbleAsync(uint8_t left_motor, uint8_t right_motor, DWORD duration_ms = 600) {
    std::thread([left_motor, right_motor, duration_ms]() {
        SendRumble(left_motor, right_motor);
        Sleep(duration_ms);
        SendRumble(0, 0);
    }).detach();
}

int16_t ReadInt16LE(const uint8_t* p) {
    return static_cast<int16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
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
    while (pos < json.size() && isspace(static_cast<unsigned char>(json[pos]))) pos++;
    if (pos >= json.size()) return false;
    char* end = nullptr;
    long val = std::strtol(json.c_str() + pos, &end, 0);
    if (end == json.c_str() + pos) return false;
    out = static_cast<int>(val);
    return true;
}

AppConfig DefaultConfig() {
    AppConfig cfg;
    for (const auto& m : kMappings) {
        cfg.button_map[m.src_key] = m.default_target;
    }
    return cfg;
}

AppConfig LoadConfig(const std::string& path) {
    AppConfig cfg = DefaultConfig();
    std::ifstream file(path);
    if (!file.is_open()) return cfg;
    std::ostringstream ss;
    ss << file.rdbuf();
    std::string json = ss.str();

    std::string s;
    int v = 0;
    if (ExtractJsonString(json, "vid", s)) cfg.vid = static_cast<uint16_t>(std::strtoul(s.c_str(), nullptr, 0));
    if (ExtractJsonString(json, "pid", s)) cfg.pid = static_cast<uint16_t>(std::strtoul(s.c_str(), nullptr, 0));
    if (ExtractJsonInt(json, "poll_timeout_ms", v)) cfg.poll_timeout_ms = v;
    if (ExtractJsonInt(json, "analog_button_threshold", v)) cfg.analog_threshold = v;
    if (ExtractJsonInt(json, "left_stick", v)) cfg.dz_left_stick = v;
    if (ExtractJsonInt(json, "right_stick", v)) cfg.dz_right_stick = v;
    if (ExtractJsonInt(json, "left_trigger", v)) cfg.dz_left_trigger = v;
    if (ExtractJsonInt(json, "right_trigger", v)) cfg.dz_right_trigger = v;

    for (const auto& m : kMappings) {
        if (ExtractJsonString(json, m.src_key, s)) {
            cfg.button_map[m.src_key] = s;
        }
    }
    return cfg;
}

bool SaveConfig(const std::string& path, const AppConfig& cfg) {
    std::ofstream out(path, std::ios::binary);
    if (!out.is_open()) return false;
    char vid_buf[16], pid_buf[16];
    std::snprintf(vid_buf, sizeof(vid_buf), "0x%04X", cfg.vid);
    std::snprintf(pid_buf, sizeof(pid_buf), "0x%04X", cfg.pid);

    out << "{\n"
        << "  \"device\": {\n"
        << "    \"vid\": \"" << vid_buf << "\",\n"
        << "    \"pid\": \"" << pid_buf << "\",\n"
        << "    \"poll_timeout_ms\": " << cfg.poll_timeout_ms << "\n"
        << "  },\n"
        << "  \"analog_button_threshold\": " << cfg.analog_threshold << ",\n"
        << "  \"deadzone\": {\n"
        << "    \"left_stick\": " << cfg.dz_left_stick << ",\n"
        << "    \"right_stick\": " << cfg.dz_right_stick << ",\n"
        << "    \"left_trigger\": " << cfg.dz_left_trigger << ",\n"
        << "    \"right_trigger\": " << cfg.dz_right_trigger << "\n"
        << "  },\n"
        << "  \"rumble_enabled\": " << (cfg.rumble_enabled ? "true" : "false") << ",\n"
        << "  \"button_mapping\": {\n";

    constexpr size_t n = sizeof(kMappings) / sizeof(kMappings[0]);
    for (size_t i = 0; i < n; ++i) {
        const char* k = kMappings[i].src_key;
        auto it = cfg.button_map.find(k);
        std::string val = (it != cfg.button_map.end()) ? it->second : kMappings[i].default_target;
        out << "    \"" << k << "\": \"" << val << "\"" << (i + 1 < n ? "," : "") << "\n";
    }
    out << "  }\n}\n";
    return out.good();
}

std::wstring ToUpperW(std::wstring s) {
    for (wchar_t& c : s) c = towupper(c);
    return s;
}

bool FindDeviceInterfaceGuid(uint16_t vid, uint16_t pid, GUID& out_guid) {
    HDEVINFO dev_info = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (dev_info == INVALID_HANDLE_VALUE) return false;

    wchar_t target[32];
    std::swprintf(target, 32, L"VID_%04X&PID_%04X", vid, pid);
    SP_DEVINFO_DATA dev_data{};
    dev_data.cbSize = sizeof(dev_data);

    bool found = false;
    for (DWORD idx = 0; SetupDiEnumDeviceInfo(dev_info, idx, &dev_data); ++idx) {
        wchar_t inst_id[512]{};
        if (!SetupDiGetDeviceInstanceIdW(dev_info, &dev_data, inst_id, 512, nullptr)) continue;
        if (ToUpperW(inst_id).find(target) == std::wstring::npos) continue;

        HKEY hkey = SetupDiOpenDevRegKey(dev_info, &dev_data, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (hkey == INVALID_HANDLE_VALUE) continue;

        wchar_t guid_buf[256]{};
        DWORD size = sizeof(guid_buf);
        if (RegQueryValueExW(hkey, L"DeviceInterfaceGUIDs", nullptr, nullptr,
                             reinterpret_cast<LPBYTE>(guid_buf), &size) == ERROR_SUCCESS) {
            if (SUCCEEDED(CLSIDFromString(guid_buf, &out_guid))) found = true;
        }
        RegCloseKey(hkey);
        if (found) break;
    }
    SetupDiDestroyDeviceInfoList(dev_info);
    return found;
}

std::wstring GetDevicePath(const GUID& guid, uint16_t vid, uint16_t pid) {
    HDEVINFO dev_info = SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (dev_info == INVALID_HANDLE_VALUE) return {};

    wchar_t target[32];
    std::swprintf(target, 32, L"VID_%04X&PID_%04X", vid, pid);
    SP_DEVICE_INTERFACE_DATA iface_data{};
    iface_data.cbSize = sizeof(iface_data);

    std::wstring result;
    for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(dev_info, nullptr, &guid, idx, &iface_data); ++idx) {
        DWORD req_size = 0;
        SetupDiGetDeviceInterfaceDetailW(dev_info, &iface_data, nullptr, 0, &req_size, nullptr);
        if (req_size == 0) continue;
        std::vector<uint8_t> buf(req_size);
        auto* detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(dev_info, &iface_data, detail, req_size, nullptr, nullptr)) {
            if (ToUpperW(detail->DevicePath).find(target) != std::wstring::npos) {
                result = detail->DevicePath;
                break;
            }
        }
    }
    SetupDiDestroyDeviceInfoList(dev_info);
    return result;
}

void UsbPollingThread() {
    while (g_running) {
        GUID guid{};
        if (!FindDeviceInterfaceGuid(g_config.vid, g_config.pid, guid)) {
            {
                std::lock_guard<std::mutex> lk(g_state_mutex);
                g_state.connected = false;
                g_state.status_text = L"Controle nao encontrado (conecte na USB ou rode instalador_driver.exe)";
            }
            InvalidateControllerCanvas();
            Sleep(500);
            continue;
        }

        std::wstring path = GetDevicePath(guid, g_config.vid, g_config.pid);
        HANDLE hdev = path.empty() ? INVALID_HANDLE_VALUE : CreateFileW(
            path.c_str(), GENERIC_WRITE | GENERIC_READ, FILE_SHARE_WRITE | FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);

        if (hdev == INVALID_HANDLE_VALUE) {
            {
                std::lock_guard<std::mutex> lk(g_state_mutex);
                g_state.connected = false;
                g_state.status_text = L"Porta USB ocupada (feche o xbox_classic_driver.exe para testar)";
            }
            InvalidateControllerCanvas();
            Sleep(500);
            continue;
        }

        WINUSB_INTERFACE_HANDLE wusb = nullptr;
        if (!WinUsb_Initialize(hdev, &wusb)) {
            CloseHandle(hdev);
            Sleep(500);
            continue;
        }

        USB_INTERFACE_DESCRIPTOR idesc{};
        UCHAR pipe_in = 0;
        UCHAR pipe_out = 0;
        USHORT max_pkt = 32;
        if (WinUsb_QueryInterfaceSettings(wusb, 0, &idesc)) {
            for (UCHAR i = 0; i < idesc.bNumEndpoints; ++i) {
                WINUSB_PIPE_INFORMATION pipe{};
                if (WinUsb_QueryPipe(wusb, 0, i, &pipe) && pipe.PipeType == UsbdPipeTypeInterrupt) {
                    if (USB_ENDPOINT_DIRECTION_IN(pipe.PipeId) && pipe_in == 0) {
                        pipe_in = pipe.PipeId;
                        max_pkt = pipe.MaximumPacketSize ? pipe.MaximumPacketSize : 32;
                    } else if (USB_ENDPOINT_DIRECTION_OUT(pipe.PipeId) && pipe_out == 0) {
                        pipe_out = pipe.PipeId;
                    }
                }
            }
        }

        if (pipe_in == 0) {
            WinUsb_Free(wusb);
            CloseHandle(hdev);
            Sleep(500);
            continue;
        }

        ULONG timeout = 50;
        WinUsb_SetPipePolicy(wusb, pipe_in, PIPE_TRANSFER_TIMEOUT, sizeof(timeout), &timeout);
        if (pipe_out != 0) {
            WinUsb_SetPipePolicy(wusb, pipe_out, PIPE_TRANSFER_TIMEOUT, sizeof(timeout), &timeout);
        }

        {
            std::lock_guard<std::mutex> ulk(g_usb_mutex);
            g_active_wusb = wusb;
            g_active_pipe_out = pipe_out;
        }
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            g_state.connected = true;
            g_state.status_text = L"Conectado: Xbox Classic Controller (VID_045E & PID_0289)";
        }
        InvalidateControllerCanvas();

        std::vector<uint8_t> buf(max_pkt);
        while (g_running) {
            ULONG read_len = 0;
            if (!WinUsb_ReadPipe(wusb, pipe_in, buf.data(), static_cast<ULONG>(buf.size()), &read_len, nullptr)) {
                DWORD err = GetLastError();
                if (err == ERROR_SEM_TIMEOUT || err == ERROR_IO_PENDING) {
                    continue;
                }
                break;  // Disconnected
            }
            if (read_len >= kXidReportSize) {
                std::lock_guard<std::mutex> lk(g_state_mutex);
                uint8_t mask = buf[2];
                int thr = g_config.analog_threshold;
                g_state.dpad_up    = (mask & 0x01) != 0;
                g_state.dpad_down  = (mask & 0x02) != 0;
                g_state.dpad_left  = (mask & 0x04) != 0;
                g_state.dpad_right = (mask & 0x08) != 0;
                g_state.start      = (mask & 0x10) != 0;
                g_state.back       = (mask & 0x20) != 0;
                g_state.l3         = (mask & 0x40) != 0;
                g_state.r3         = (mask & 0x80) != 0;
                g_state.a          = buf[4] >= thr;
                g_state.b          = buf[5] >= thr;
                g_state.x          = buf[6] >= thr;
                g_state.y          = buf[7] >= thr;
                g_state.black      = buf[8] >= thr;
                g_state.white      = buf[9] >= thr;
                g_state.lt         = buf[10];
                g_state.rt         = buf[11];
                g_state.lx         = ReadInt16LE(buf.data() + 12);
                g_state.ly         = ReadInt16LE(buf.data() + 14);
                g_state.rx         = ReadInt16LE(buf.data() + 16);
                g_state.ry         = ReadInt16LE(buf.data() + 18);
                InvalidateControllerCanvas();
            }
        }

        {
            std::lock_guard<std::mutex> ulk(g_usb_mutex);
            g_active_wusb = nullptr;
            g_active_pipe_out = 0;
        }
        WinUsb_Free(wusb);
        CloseHandle(hdev);
    }
}

void DrawButtonCircle(Graphics& g, float cx, float cy, float r, bool pressed,
                      Color base_col, Color lit_col, const wchar_t* label,
                      const Font& font, const StringFormat& fmt) {
    SolidBrush fill(pressed ? lit_col : base_col);
    Pen border(pressed ? Color(255, 255, 255, 255) : Color(255, 110, 115, 130), pressed ? 2.5f : 1.5f);
    if (pressed) {
        SolidBrush glow(Color(90, lit_col.GetR(), lit_col.GetG(), lit_col.GetB()));
        g.FillEllipse(&glow, cx - r - 5, cy - r - 5, (r + 5) * 2, (r + 5) * 2);
    }
    g.FillEllipse(&fill, cx - r, cy - r, r * 2, r * 2);
    g.DrawEllipse(&border, cx - r, cy - r, r * 2, r * 2);

    SolidBrush text_brush(pressed ? Color(255, 15, 15, 15) : Color(255, 235, 235, 240));
    RectF rc(cx - r, cy - r, r * 2, r * 2);
    g.DrawString(label, -1, &font, rc, &fmt, &text_brush);
}

void DrawStick(Graphics& g, float cx, float cy, float r, int16_t vx, int16_t vy,
               int dz_raw, bool clicked, const wchar_t* title, const Font& font, const StringFormat& fmt) {
    SolidBrush bg(Color(255, 24, 26, 32));
    Pen ring(clicked ? Color(255, 60, 230, 100) : Color(255, 95, 100, 115), clicked ? 3.0f : 1.8f);
    g.FillEllipse(&bg, cx - r, cy - r, r * 2, r * 2);

    float max_travel = r - 10.0f;
    float dz_norm = static_cast<float>(dz_raw) / 32767.0f;
    if (dz_norm > 0.0f) {
        float dz_r = dz_norm * max_travel;
        SolidBrush dz_fill(Color(55, 255, 175, 40));
        Pen dz_pen(Color(190, 255, 175, 40), 1.4f);
        g.FillEllipse(&dz_fill, cx - dz_r, cy - dz_r, dz_r * 2, dz_r * 2);
        g.DrawEllipse(&dz_pen, cx - dz_r, cy - dz_r, dz_r * 2, dz_r * 2);
    }

    g.DrawEllipse(&ring, cx - r, cy - r, r * 2, r * 2);

    Pen cross(Color(90, 130, 135, 150), 1.0f);
    g.DrawLine(&cross, cx - r + 4, cy, cx + r - 4, cy);
    g.DrawLine(&cross, cx, cy - r + 4, cx, cy + r - 4);

    float nx = static_cast<float>(vx) / 32768.0f;
    float ny = -static_cast<float>(vy) / 32768.0f;  // +Y is up on controller
    float px = cx + nx * max_travel;
    float py = cy + ny * max_travel;

    bool in_dz = (std::abs(static_cast<int>(vx)) <= dz_raw && std::abs(static_cast<int>(vy)) <= dz_raw);
    Color knob_col = clicked
        ? Color(255, 80, 245, 120)
        : (in_dz && dz_raw > 0 ? Color(255, 160, 165, 175) : Color(255, 45, 175, 85));
    SolidBrush knob(knob_col);
    g.FillEllipse(&knob, px - 10.0f, py - 10.0f, 20.0f, 20.0f);

    wchar_t coords[64];
    std::swprintf(coords, 64, L"%s: (%d, %d)", title, static_cast<int>(vx), static_cast<int>(vy));
    SolidBrush txt(Color(255, 185, 190, 205));
    RectF trc(cx - 85, cy + r + 8, 170, 22);
    g.DrawString(coords, -1, &font, trc, &fmt, &txt);
}

void DrawTriggerBar(Graphics& g, float x, float y, float w, float h, uint8_t val,
                    const wchar_t* label, const Font& font, const StringFormat& fmt) {
    SolidBrush bg(Color(255, 30, 33, 42));
    Pen border(Color(255, 95, 100, 115), 1.5f);
    g.FillRectangle(&bg, x, y, w, h);

    float fill_w = (static_cast<float>(val) / 255.0f) * w;
    if (fill_w > 0) {
        SolidBrush fill(Color(255, 35, 195, 85));
        g.FillRectangle(&fill, x, y, fill_w, h);
    }
    g.DrawRectangle(&border, x, y, w, h);

    wchar_t txt_buf[32];
    std::swprintf(txt_buf, 32, L"%s: %3d", label, static_cast<int>(val));
    SolidBrush tb(Color(255, 235, 240, 245));
    RectF rc(x, y, w, h);
    g.DrawString(txt_buf, -1, &font, rc, &fmt, &tb);
}

void RenderControllerPanel(Graphics& g) {
    ControllerState st;
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        st = g_state;
    }

    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.Clear(Color(255, 24, 26, 32));

    FontFamily ff(L"Segoe UI");
    Font title_font(&ff, 14, FontStyleBold, UnitPixel);
    Font small_font(&ff, 11, FontStyleRegular, UnitPixel);
    Font btn_font(&ff, 13, FontStyleBold, UnitPixel);

    StringFormat center_fmt;
    center_fmt.SetAlignment(StringAlignmentCenter);
    center_fmt.SetLineAlignment(StringAlignmentCenter);

    // Status banner
    SolidBrush status_bg(st.connected ? Color(255, 20, 62, 32) : Color(255, 65, 35, 30));
    Pen status_border(st.connected ? Color(255, 45, 175, 85) : Color(255, 200, 90, 70), 1.2f);
    g.FillRectangle(&status_bg, 20.0f, 16.0f, 600.0f, 32.0f);
    g.DrawRectangle(&status_border, 20.0f, 16.0f, 600.0f, 32.0f);
    SolidBrush status_txt(Color(255, 235, 240, 245));
    RectF status_rc(20.0f, 16.0f, 600.0f, 32.0f);
    g.DrawString(st.status_text.c_str(), -1, &small_font, status_rc, &center_fmt, &status_txt);

    // Triggers
    DrawTriggerBar(g, 90.0f, 70.0f, 140.0f, 24.0f, st.lt, L"LT", small_font, center_fmt);
    DrawTriggerBar(g, 410.0f, 70.0f, 140.0f, 24.0f, st.rt, L"RT", small_font, center_fmt);

    // Original Xbox Controller S body silhouette
    GraphicsPath body;
    body.AddEllipse(65.0f, 120.0f, 210.0f, 290.0f);
    body.AddEllipse(365.0f, 120.0f, 210.0f, 290.0f);
    body.AddRectangle(RectF(165.0f, 120.0f, 310.0f, 215.0f));
    SolidBrush body_fill(Color(255, 40, 44, 54));
    Pen body_pen(Color(255, 85, 92, 110), 2.5f);
    g.FillPath(&body_fill, &body);
    g.DrawPath(&body_pen, &body);

    // Central Xbox Jewel
    SolidBrush jewel_bg(Color(255, 16, 105, 38));
    Pen jewel_pen(Color(255, 140, 150, 165), 2.0f);
    g.FillEllipse(&jewel_bg, 282.0f, 142.0f, 76.0f, 76.0f);
    g.DrawEllipse(&jewel_pen, 282.0f, 142.0f, 76.0f, 76.0f);
    SolidBrush x_txt(Color(255, 220, 245, 225));
    g.DrawString(L"XBOX", -1, &title_font, RectF(282.0f, 142.0f, 76.0f, 76.0f), &center_fmt, &x_txt);

    // Back & Start (bottom-left grip, symmetric with White & Black)
    DrawButtonCircle(g, 108.0f, 315.0f, 13.0f, st.back,
                     Color(255, 58, 62, 74), Color(255, 70, 220, 120),
                     L"BK", small_font, center_fmt);
    DrawButtonCircle(g, 136.0f, 355.0f, 13.0f, st.start,
                     Color(255, 58, 62, 74), Color(255, 70, 220, 120),
                     L"ST", small_font, center_fmt);

    // Left Stick (top-left on Controller S)
    DrawStick(g, 160.0f, 200.0f, 44.0f, st.lx, st.ly, g_config.dz_left_stick, st.l3, L"L", small_font, center_fmt);

    // D-Pad (bottom-left on Controller S)
    float dcx = 225.0f, dcy = 325.0f;
    SolidBrush dpad_bg(Color(255, 26, 28, 35));
    g.FillEllipse(&dpad_bg, dcx - 38.0f, dcy - 38.0f, 76.0f, 76.0f);
    auto draw_dir = [&](float x, float y, float w, float h, bool on) {
        SolidBrush b(on ? Color(255, 70, 235, 110) : Color(255, 75, 80, 95));
        g.FillRectangle(&b, x, y, w, h);
    };
    draw_dir(dcx - 9, dcy - 30, 18, 22, st.dpad_up);
    draw_dir(dcx - 9, dcy + 8,  18, 22, st.dpad_down);
    draw_dir(dcx - 30, dcy - 9, 22, 18, st.dpad_left);
    draw_dir(dcx + 8,  dcy - 9, 22, 18, st.dpad_right);

    // Right Stick (bottom-right on Controller S)
    DrawStick(g, 415.0f, 325.0f, 44.0f, st.rx, st.ry, g_config.dz_right_stick, st.r3, L"R", small_font, center_fmt);

    // Face Buttons A, B, X, Y + White, Black
    DrawButtonCircle(g, 475.0f, 240.0f, 17.0f, st.a,
                     Color(255, 25, 105, 42), Color(255, 65, 245, 95), L"A", btn_font, center_fmt);
    DrawButtonCircle(g, 513.0f, 205.0f, 17.0f, st.b,
                     Color(255, 130, 30, 30), Color(255, 255, 75, 75), L"B", btn_font, center_fmt);
    DrawButtonCircle(g, 437.0f, 205.0f, 17.0f, st.x,
                     Color(255, 25, 75, 145), Color(255, 70, 165, 255), L"X", btn_font, center_fmt);
    DrawButtonCircle(g, 475.0f, 170.0f, 17.0f, st.y,
                     Color(255, 145, 120, 20), Color(255, 255, 225, 50), L"Y", btn_font, center_fmt);

    // White & Black (bottom-right grip, symmetric with Back & Start)
    DrawButtonCircle(g, 504.0f, 355.0f, 13.0f, st.white,
                     Color(255, 135, 140, 150), Color(255, 255, 255, 255), L"W", small_font, center_fmt);
    DrawButtonCircle(g, 532.0f, 315.0f, 13.0f, st.black,
                     Color(255, 22, 24, 28), Color(255, 180, 185, 195), L"BK", small_font, center_fmt);
}

void PopulateComboSelections() {
    constexpr size_t n = sizeof(kMappings) / sizeof(kMappings[0]);
    constexpr size_t opt_count = sizeof(kTargetOptions) / sizeof(kTargetOptions[0]);
    for (size_t i = 0; i < n; ++i) {
        std::string cur = g_config.button_map[kMappings[i].src_key];
        std::wstring cur_w(cur.begin(), cur.end());
        int sel = 0;
        for (size_t j = 0; j < opt_count; ++j) {
            if (_wcsicmp(cur_w.c_str(), kTargetOptions[j]) == 0) {
                sel = static_cast<int>(j);
                break;
            }
        }
        SendMessageW(g_combos[i], CB_SETCURSEL, sel, 0);
    }

    int l_pct = DeadzoneToPercent(g_config.dz_left_stick);
    int r_pct = DeadzoneToPercent(g_config.dz_right_stick);
    if (g_dz_left_slider) SendMessageW(g_dz_left_slider, TBM_SETPOS, TRUE, l_pct);
    if (g_dz_right_slider) SendMessageW(g_dz_right_slider, TBM_SETPOS, TRUE, r_pct);
    wchar_t buf[32];
    if (g_dz_left_lbl) {
        std::swprintf(buf, 32, L"DZ Esq: %2d%%", l_pct);
        SetWindowTextW(g_dz_left_lbl, buf);
    }
    if (g_dz_right_lbl) {
        std::swprintf(buf, 32, L"DZ Dir: %2d%%", r_pct);
        SetWindowTextW(g_dz_right_lbl, buf);
    }
}

void CreateRemapControls(HWND hwnd) {
    g_ui_font = CreateFontW(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

    HWND header = CreateWindowW(L"STATIC", L"Mapeamento para Xbox 360 (config.json):",
                                WS_CHILD | WS_VISIBLE, 645, 18, 310, 22, hwnd, nullptr, nullptr, nullptr);
    SendMessageW(header, WM_SETFONT, reinterpret_cast<WPARAM>(g_ui_font), TRUE);

    constexpr size_t n = sizeof(kMappings) / sizeof(kMappings[0]);
    constexpr size_t opt_count = sizeof(kTargetOptions) / sizeof(kTargetOptions[0]);

    for (size_t i = 0; i < n; ++i) {
        int y = 48 + static_cast<int>(i) * 32;
        HWND lbl = CreateWindowW(L"STATIC", kMappings[i].label, WS_CHILD | WS_VISIBLE,
                                 645, y + 3, 105, 22, hwnd, nullptr, nullptr, nullptr);
        SendMessageW(lbl, WM_SETFONT, reinterpret_cast<WPARAM>(g_ui_font), TRUE);

        HWND cb = CreateWindowW(WC_COMBOBOXW, L"",
                                WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                                755, y, 200, 220, hwnd,
                                reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdComboBase + i)),
                                nullptr, nullptr);
        SendMessageW(cb, WM_SETFONT, reinterpret_cast<WPARAM>(g_ui_font), TRUE);
        for (size_t j = 0; j < opt_count; ++j) {
            SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(kTargetOptions[j]));
        }
        g_combos.push_back(cb);
    }

    g_dz_left_lbl = CreateWindowW(L"STATIC", L"DZ Esq: 12%", WS_CHILD | WS_VISIBLE,
                                  645, 508, 100, 22, hwnd, nullptr, nullptr, nullptr);
    SendMessageW(g_dz_left_lbl, WM_SETFONT, reinterpret_cast<WPARAM>(g_ui_font), TRUE);
    g_dz_left_slider = CreateWindowW(TRACKBAR_CLASSW, L"",
                                     WS_CHILD | WS_VISIBLE | TBS_AUTOTICKS,
                                     750, 502, 205, 30, hwnd,
                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdDzLeftSlider)),
                                     nullptr, nullptr);
    SendMessageW(g_dz_left_slider, TBM_SETRANGE, TRUE, MAKELPARAM(0, 50));
    SendMessageW(g_dz_left_slider, TBM_SETTICFREQ, 5, 0);

    g_dz_right_lbl = CreateWindowW(L"STATIC", L"DZ Dir: 12%", WS_CHILD | WS_VISIBLE,
                                   645, 542, 100, 22, hwnd, nullptr, nullptr, nullptr);
    SendMessageW(g_dz_right_lbl, WM_SETFONT, reinterpret_cast<WPARAM>(g_ui_font), TRUE);
    g_dz_right_slider = CreateWindowW(TRACKBAR_CLASSW, L"",
                                      WS_CHILD | WS_VISIBLE | TBS_AUTOTICKS,
                                      750, 536, 205, 30, hwnd,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdDzRightSlider)),
                                      nullptr, nullptr);
    SendMessageW(g_dz_right_slider, TBM_SETRANGE, TRUE, MAKELPARAM(0, 50));
    SendMessageW(g_dz_right_slider, TBM_SETTICFREQ, 5, 0);

    PopulateComboSelections();

    HWND reset_btn = CreateWindowW(L"BUTTON", L"Restaurar Padrao",
                                   WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                   645, 580, 145, 34, hwnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdResetBtn)),
                                   nullptr, nullptr);
    HWND save_btn = CreateWindowW(L"BUTTON", L"Salvar config.json",
                                  WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                                  805, 580, 150, 34, hwnd,
                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdSaveBtn)),
                                  nullptr, nullptr);
    SendMessageW(reset_btn, WM_SETFONT, reinterpret_cast<WPARAM>(g_ui_font), TRUE);
    SendMessageW(save_btn, WM_SETFONT, reinterpret_cast<WPARAM>(g_ui_font), TRUE);

    HWND rumble_l_btn = CreateWindowW(L"BUTTON", L"Vibrar Esq (Forte)",
                                      WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                      45, 580, 165, 34, hwnd,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdRumbleLeftBtn)),
                                      nullptr, nullptr);
    HWND rumble_r_btn = CreateWindowW(L"BUTTON", L"Vibrar Dir (Leve)",
                                      WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                      225, 580, 165, 34, hwnd,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdRumbleRightBtn)),
                                      nullptr, nullptr);
    HWND rumble_b_btn = CreateWindowW(L"BUTTON", L"Vibrar Ambos",
                                      WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                      405, 580, 165, 34, hwnd,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdRumbleBothBtn)),
                                      nullptr, nullptr);
    SendMessageW(rumble_l_btn, WM_SETFONT, reinterpret_cast<WPARAM>(g_ui_font), TRUE);
    SendMessageW(rumble_r_btn, WM_SETFONT, reinterpret_cast<WPARAM>(g_ui_font), TRUE);
    SendMessageW(rumble_b_btn, WM_SETFONT, reinterpret_cast<WPARAM>(g_ui_font), TRUE);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE:
            CreateRemapControls(hwnd);
            return 0;

        case WM_HSCROLL: {
            HWND slider = reinterpret_cast<HWND>(lp);
            if (slider == g_dz_left_slider) {
                int pct = static_cast<int>(SendMessageW(g_dz_left_slider, TBM_GETPOS, 0, 0));
                g_config.dz_left_stick = PercentToDeadzone(pct);
                wchar_t buf[32];
                std::swprintf(buf, 32, L"DZ Esq: %2d%%", pct);
                SetWindowTextW(g_dz_left_lbl, buf);
                InvalidateControllerCanvas();
            } else if (slider == g_dz_right_slider) {
                int pct = static_cast<int>(SendMessageW(g_dz_right_slider, TBM_GETPOS, 0, 0));
                g_config.dz_right_stick = PercentToDeadzone(pct);
                wchar_t buf[32];
                std::swprintf(buf, 32, L"DZ Dir: %2d%%", pct);
                SetWindowTextW(g_dz_right_lbl, buf);
                InvalidateControllerCanvas();
            }
            return 0;
        }

        case WM_COMMAND: {
            int id = LOWORD(wp);
            if (id == kIdRumbleLeftBtn) {
                PulseRumbleAsync(255, 0);
            } else if (id == kIdRumbleRightBtn) {
                PulseRumbleAsync(0, 255);
            } else if (id == kIdRumbleBothBtn) {
                PulseRumbleAsync(255, 255);
            } else if (id == kIdResetBtn) {
                g_config = DefaultConfig();
                PopulateComboSelections();
                InvalidateControllerCanvas();
                MessageBoxW(hwnd, L"Mapeamento padrao restaurado. Clique em 'Salvar config.json' para gravar.",
                            L"Xbox Classic Tester", MB_OK | MB_ICONINFORMATION);
            } else if (id == kIdSaveBtn) {
                constexpr size_t n = sizeof(kMappings) / sizeof(kMappings[0]);
                for (size_t i = 0; i < n; ++i) {
                    int idx = static_cast<int>(SendMessageW(g_combos[i], CB_GETCURSEL, 0, 0));
                    if (idx >= 0) {
                        std::wstring wval = kTargetOptions[idx];
                        g_config.button_map[kMappings[i].src_key] = std::string(wval.begin(), wval.end());
                    }
                }
                if (SaveConfig(g_config_path, g_config)) {
                    MessageBoxW(hwnd, L"Mapeamento salvo em config.json!\nReinicie o xbox_classic_driver.exe para aplicar.",
                                L"Xbox Classic Tester", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, L"Erro ao salvar config.json.", L"Erro", MB_OK | MB_ICONERROR);
                }
            }
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);

            if (ps.rcPaint.left < kLeftPanelWidth) {
                // Paint left controller diagram offscreen (zero flicker)
                Bitmap backbuf(kLeftPanelWidth, 555, PixelFormat32bppPARGB);
                Graphics g_mem(&backbuf);
                RenderControllerPanel(g_mem);

                Graphics g_screen(hdc);
                g_screen.DrawImage(&backbuf, 0, 0);

                // Bottom bar behind rumble buttons
                RECT bottom_rc{0, 555, kLeftPanelWidth, kWinHeight};
                HBRUSH left_bg = CreateSolidBrush(RGB(24, 26, 32));
                FillRect(hdc, &bottom_rc, left_bg);
                DeleteObject(left_bg);
            }

            if (ps.rcPaint.right > kLeftPanelWidth) {
                // Paint right panel background
                RECT right_rc{kLeftPanelWidth, 0, kWinWidth, kWinHeight};
                HBRUSH bg = CreateSolidBrush(RGB(34, 37, 46));
                FillRect(hdc, &right_rc, bg);
                DeleteObject(bg);
            }

            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_CTLCOLORSTATIC: {
            HDC hdc_static = reinterpret_cast<HDC>(wp);
            SetTextColor(hdc_static, RGB(230, 235, 240));
            SetBkColor(hdc_static, RGB(34, 37, 46));
            static HBRUSH hbr = CreateSolidBrush(RGB(34, 37, 46));
            return reinterpret_cast<LRESULT>(hbr);
        }

        case WM_DESTROY:
            g_running = false;
            if (g_ui_font) DeleteObject(g_ui_font);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int nCmdShow) {
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES};
    InitCommonControlsEx(&icc);

    GdiplusStartupInput gdi_input;
    ULONG_PTR gdi_token = 0;
    GdiplusStartup(&gdi_token, &gdi_input, nullptr);

    g_config = LoadConfig(g_config_path);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(1));
    wc.hIconSm = LoadIconW(hInstance, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"XboxClassicTesterClass";
    RegisterClassExW(&wc);

    RECT wr{0, 0, kWinWidth, kWinHeight};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    AdjustWindowRect(&wr, style, FALSE);

    g_hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"Xbox Classic Controller Test & Remapper",
        style, CW_USEDEFAULT, CW_USEDEFAULT,
        wr.right - wr.left, wr.bottom - wr.top,
        nullptr, nullptr, hInstance, nullptr);

    ShowWindow(g_hwnd, nCmdShow);
    UpdateWindow(g_hwnd);

    std::thread poll_thread(UsbPollingThread);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_running = false;
    if (poll_thread.joinable()) poll_thread.join();

    GdiplusShutdown(gdi_token);
    return 0;
}
