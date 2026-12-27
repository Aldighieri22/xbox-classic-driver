/*
 * Instalador GUI Completo (Win32 + libwdi PKI + ViGEmBus + Binarios Embutidos)
 * - Escolhe pasta de instalacao
 * - Extrai driver, tester e config.json
 * - Instala ViGEmBus e vincula WinUSB via libwdi PKI
 * - Configura inicio com o Windows e atalho opcional
 * - Ao clicar em Finalizar, inicia o driver minimizado no systray
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <commctrl.h>
#include <newdev.h>
#include <objbase.h>
#include <setupapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

extern "C" {
int nWindowsVersion = 100;
void GetWindowsVersion(void) { nWindowsVersion = 100; }
char* wdi_windows_error_str(uint32_t retval) {
    static char err_buf[256];
    std::snprintf(err_buf, sizeof(err_buf), "Windows error 0x%08X", retval);
    return err_buf;
}
BOOL SelfSignFile(LPCSTR szFileName, LPCSTR szCertSubject);
BOOL CreateCat(LPCSTR szCatPath, LPCSTR szHWID, LPCSTR szSearchDir, LPCSTR* szFileList, DWORD cFileList);
}

namespace fs = std::filesystem;

namespace {

#define IDR_VIGEMBUS_EXE 101
#define IDR_DRIVER_EXE   102
#define IDR_TESTER_EXE   103
#define IDR_CONFIG_JSON  104

constexpr const char* kHardwareId = "USB\\VID_045E&PID_0289";
constexpr const wchar_t* kRunRegKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const wchar_t* kRunValueName = L"XboxClassicDriver";

constexpr int kIdPathEdit = 1001;
constexpr int kIdBrowseBtn = 1002;
constexpr int kIdAutoStartChk = 1003;
constexpr int kIdShortcutChk = 1004;
constexpr int kIdProgress = 1005;
constexpr int kIdStatusLbl = 1006;
constexpr int kIdActionBtn = 1007;
constexpr int kIdCancelBtn = 1008;
constexpr int kIdEnglishChk = 1009;

constexpr UINT WM_INSTALL_PROGRESS = WM_APP + 10;
constexpr UINT WM_INSTALL_DONE = WM_APP + 11;

HWND g_hwnd = nullptr;
HWND g_title_lbl = nullptr;
HWND g_sub_lbl = nullptr;
HWND g_path_edit = nullptr;
HWND g_browse_btn = nullptr;
HWND g_autostart_chk = nullptr;
HWND g_shortcut_chk = nullptr;
HWND g_english_chk = nullptr;
HWND g_progress = nullptr;
HWND g_status_lbl = nullptr;
HWND g_action_btn = nullptr;
HWND g_cancel_btn = nullptr;
HFONT g_font = nullptr;
HFONT g_title_font = nullptr;

std::atomic<bool> g_installing{false};
std::atomic<bool> g_lang_en{false};
bool g_install_finished = false;
fs::path g_installed_dir;

inline const wchar_t* Tr(const wchar_t* pt, const wchar_t* en) {
    return g_lang_en.load() ? en : pt;
}

void PostStatus(int percent, const wchar_t* msg) {
    if (!g_hwnd) return;
    auto* copy = _wcsdup(msg);
    PostMessageW(g_hwnd, WM_INSTALL_PROGRESS, static_cast<WPARAM>(percent), reinterpret_cast<LPARAM>(copy));
}

bool ExtractResourceToFile(int res_id, const fs::path& out_path) {
    HRSRC res = FindResourceA(nullptr, MAKEINTRESOURCEA(res_id), RT_RCDATA);
    if (!res) return false;
    HGLOBAL loaded = LoadResource(nullptr, res);
    if (!loaded) return false;
    DWORD size = SizeofResource(nullptr, res);
    const void* data = LockResource(loaded);
    if (!data || size == 0) return false;

    std::ofstream out(out_path, std::ios::binary);
    if (!out.is_open()) return false;
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    return out.good();
}

bool IsViGEmBusInstalled() {
    HDEVINFO dev_info = SetupDiGetClassDevsW(
        nullptr, L"ROOT", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (dev_info == INVALID_HANDLE_VALUE) return false;

    SP_DEVINFO_DATA dev_data{};
    dev_data.cbSize = sizeof(dev_data);
    bool found = false;

    for (DWORD i = 0; SetupDiEnumDeviceInfo(dev_info, i, &dev_data); ++i) {
        wchar_t svc[128]{};
        if (SetupDiGetDeviceRegistryPropertyW(
                dev_info, &dev_data, SPDRP_SERVICE, nullptr,
                reinterpret_cast<PBYTE>(svc), sizeof(svc), nullptr)) {
            if (_wcsicmp(svc, L"vigembus") == 0) {
                found = true;
                break;
            }
        }
    }
    SetupDiDestroyDeviceInfoList(dev_info);
    return found;
}

bool IsKnownOrXidDevice(HDEVINFO dev_info, PSP_DEVINFO_DATA dev_data, const std::string& upper_inst_id) {
    static constexpr const char* kKnownIds[] = {
        "VID_045E&PID_0202", "VID_045E&PID_0285", "VID_045E&PID_0287",
        "VID_045E&PID_0288", "VID_045E&PID_0289"
    };
    for (const char* id : kKnownIds) {
        if (upper_inst_id.find(id) != std::string::npos) return true;
    }
    char compat[1024]{};
    DWORD req = 0;
    if (SetupDiGetDeviceRegistryPropertyA(
            dev_info, dev_data, SPDRP_COMPATIBLEIDS, nullptr,
            reinterpret_cast<PBYTE>(compat), sizeof(compat) - 1, &req)) {
        for (const char* p = compat; *p != '\0'; p += std::strlen(p) + 1) {
            std::string entry(p);
            for (char& c : entry) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            if (entry.find("CLASS_58&SUBCLASS_42") != std::string::npos) return true;
        }
    }
    return false;
}

bool CheckControllerWinUSB(bool& device_present, bool& has_winusb, std::string& out_hw_id) {
    device_present = false;
    has_winusb = false;
    out_hw_id = kHardwareId;

    HDEVINFO dev_info = SetupDiGetClassDevsA(
        nullptr, "USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (dev_info == INVALID_HANDLE_VALUE) return false;

    SP_DEVINFO_DATA dev_data{};
    dev_data.cbSize = sizeof(dev_data);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(dev_info, i, &dev_data); ++i) {
        char inst_id[512]{};
        if (!SetupDiGetDeviceInstanceIdA(dev_info, &dev_data, inst_id, sizeof(inst_id), nullptr)) {
            continue;
        }
        std::string id(inst_id);
        for (char& c : id) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
        if (!IsKnownOrXidDevice(dev_info, &dev_data, id)) continue;

        device_present = true;
        size_t vp = id.find("VID_");
        if (vp != std::string::npos && vp + 17 <= id.size()) {
            out_hw_id = "USB\\" + id.substr(vp, 17);
        }
        char service[128]{};
        if (SetupDiGetDeviceRegistryPropertyA(
                dev_info, &dev_data, SPDRP_SERVICE, nullptr,
                reinterpret_cast<PBYTE>(service), sizeof(service), nullptr)) {
            if (_stricmp(service, "WinUSB") == 0) {
                has_winusb = true;
            }
        }
        break;
    }
    SetupDiDestroyDeviceInfoList(dev_info);
    return true;
}

bool InstallViGEmBus() {
    wchar_t temp_dir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp_dir);
    fs::path installer_path = fs::path(temp_dir) / "ViGEmBus_1.22.0_x64_x86_arm64.exe";
    if (!ExtractResourceToFile(IDR_VIGEMBUS_EXE, installer_path)) {
        return false;
    }

    std::wstring path_w = installer_path.wstring();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"open";
    sei.lpFile = path_w.c_str();
    sei.lpParameters = L"/passive /norestart";
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) {
        return false;
    }
    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, INFINITE);
        DWORD exit_code = 1;
        GetExitCodeProcess(sei.hProcess, &exit_code);
        CloseHandle(sei.hProcess);
        return exit_code == 0;
    }
    return true;
}

bool WriteWinUsbInf(const fs::path& inf_path, const std::string& detected_hw_id) {
    std::ofstream out(inf_path, std::ios::binary);
    if (!out.is_open()) return false;
    out << "; Auto-generated by Xbox Classic Driver Installer (libwdi PKI)\n"
        << "[Version]\n"
        << "Signature   = \"$Windows NT$\"\n"
        << "Class       = USBDevice\n"
        << "ClassGuid   = {88BAE032-5A81-49f0-BC3D-A4FF138216D6}\n"
        << "Provider    = %ManufacturerName%\n"
        << "DriverVer   = 12/26/2026,1.2.0.0\n"
        << "CatalogFile = xbox_classic_winusb.cat\n\n"
        << "[Manufacturer]\n"
        << "%ManufacturerName% = Standard,NTamd64\n\n"
        << "[Standard.NTamd64]\n"
        << "%DeviceName% = USB_Install, USB\\VID_045E&PID_0202\n"
        << "%DeviceName% = USB_Install, USB\\VID_045E&PID_0285\n"
        << "%DeviceName% = USB_Install, USB\\VID_045E&PID_0287\n"
        << "%DeviceName% = USB_Install, USB\\VID_045E&PID_0288\n"
        << "%DeviceName% = USB_Install, USB\\VID_045E&PID_0289\n"
        << "%DeviceName% = USB_Install, USB\\Class_58&SubClass_42\n";
    if (detected_hw_id != "USB\\VID_045E&PID_0202" &&
        detected_hw_id != "USB\\VID_045E&PID_0285" &&
        detected_hw_id != "USB\\VID_045E&PID_0287" &&
        detected_hw_id != "USB\\VID_045E&PID_0288" &&
        detected_hw_id != "USB\\VID_045E&PID_0289") {
        out << "%DeviceName% = USB_Install, " << detected_hw_id << "\n";
    }
    out << "\n[USB_Install]\n"
        << "Include = winusb.inf\n"
        << "Needs   = WINUSB.NT\n\n"
        << "[USB_Install.Services]\n"
        << "Include = winusb.inf\n"
        << "Needs   = WINUSB.NT.Services\n\n"
        << "[USB_Install.HW]\n"
        << "AddReg = Dev_AddReg\n\n"
        << "[Dev_AddReg]\n"
        << "HKR,,DeviceInterfaceGUIDs,0x10000,\"{0949570B-62EF-4BCB-94FF-040E56AB8A63}\"\n\n"
        << "[Strings]\n"
        << "ManufacturerName = \"Xbox Classic WinUSB Bridge\"\n"
        << "DeviceName       = \"Xbox Classic Controller (WinUSB)\"\n";
    return out.good();
}

bool InstallWinUsbWithLibwdi(const std::string& hw_id) {
    char temp_dir[MAX_PATH]{};
    GetTempPathA(MAX_PATH, temp_dir);
    fs::path work_dir = fs::path(temp_dir) / "xbox_classic_winusb_pkg";
    fs::create_directories(work_dir);

    fs::path inf_path = work_dir / "xbox_classic_winusb.inf";
    fs::path cat_path = work_dir / "xbox_classic_winusb.cat";
    if (!WriteWinUsbInf(inf_path, hw_id)) return false;

    LPCSTR file_list[] = {"xbox_classic_winusb.inf"};
    if (!CreateCat(cat_path.string().c_str(), hw_id.c_str(), work_dir.string().c_str(), file_list, 1)) {
        return false;
    }
    if (!SelfSignFile(cat_path.string().c_str(), "CN=Xbox Classic WinUSB Bridge (libwdi)")) {
        return false;
    }
    if (!SetupCopyOEMInfA(inf_path.string().c_str(), work_dir.string().c_str(),
                          SPOST_PATH, 0, nullptr, 0, nullptr, nullptr)) {
        return false;
    }

    BOOL reboot_required = FALSE;
    return UpdateDriverForPlugAndPlayDevicesA(
               nullptr, hw_id.c_str(), inf_path.string().c_str(),
               INSTALLFLAG_FORCE, &reboot_required) != FALSE;
}

void SetAutoStart(const fs::path& driver_exe, bool enable) {
    HKEY hkey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunRegKey, 0, nullptr, 0, KEY_WRITE, nullptr, &hkey, nullptr) != ERROR_SUCCESS) {
        return;
    }
    if (enable) {
        std::wstring cmd = L"\"" + driver_exe.wstring() + L"\"";
        RegSetValueExW(hkey, kRunValueName, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(cmd.c_str()),
                       static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(hkey, kRunValueName);
    }
    RegCloseKey(hkey);
}

void CreateDesktopShortcut(const fs::path& target_exe, const fs::path& work_dir) {
    PWSTR desktop_path = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop_path))) return;

    fs::path lnk_path = fs::path(desktop_path) / L"Xbox Classic Driver.lnk";
    CoTaskMemFree(desktop_path);

    IShellLinkW* psl = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_IShellLinkW, reinterpret_cast<void**>(&psl)))) {
        psl->SetPath(target_exe.wstring().c_str());
        psl->SetWorkingDirectory(work_dir.wstring().c_str());
        psl->SetDescription(L"Xbox Classic Controller Driver");
        psl->SetIconLocation(target_exe.wstring().c_str(), 0);

        IPersistFile* ppf = nullptr;
        if (SUCCEEDED(psl->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&ppf)))) {
            ppf->Save(lnk_path.wstring().c_str(), TRUE);
            ppf->Release();
        }
        psl->Release();
    }
}

void SetLanguageInConfig(const fs::path& cfg_path, bool english) {
    std::ifstream in(cfg_path, std::ios::binary);
    if (!in.is_open()) return;
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    const std::string lang_val = english ? "\"en\"" : "\"pt\"";
    size_t pos = content.find("\"language\"");
    if (pos != std::string::npos) {
        size_t q1 = content.find('"', content.find(':', pos) + 1);
        size_t q2 = (q1 != std::string::npos) ? content.find('"', q1 + 1) : std::string::npos;
        if (q1 != std::string::npos && q2 != std::string::npos) {
            content.replace(q1, q2 - q1 + 1, lang_val);
        }
    } else {
        size_t brace = content.find('{');
        if (brace != std::string::npos) {
            content.insert(brace + 1, "\n  \"language\": " + lang_val + ",");
        }
    }

    std::ofstream out(cfg_path, std::ios::binary | std::ios::trunc);
    if (out.is_open()) {
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
}

void ApplyInstallerLanguage() {
    if (!g_hwnd) return;
    SetWindowTextW(g_hwnd, Tr(L"Instalador - Xbox Classic Controller Driver",
                              L"Setup - Xbox Classic Controller Driver"));
    SetWindowTextW(g_title_lbl, Tr(L"Xbox Classic Controller Driver - Instalacao",
                                   L"Xbox Classic Controller Driver - Setup"));
    SetWindowTextW(g_sub_lbl, Tr(L"Pasta de instalacao:", L"Install location:"));
    SetWindowTextW(g_browse_btn, Tr(L"Procurar...", L"Browse..."));
    SetWindowTextW(g_autostart_chk, Tr(L"Iniciar automaticamente com o Windows",
                                       L"Start automatically with Windows"));
    SetWindowTextW(g_shortcut_chk, Tr(L"Criar atalho na Area de Trabalho",
                                      L"Create Desktop shortcut"));
    SetWindowTextW(g_cancel_btn, Tr(L"Cancelar", L"Cancel"));
    if (g_install_finished) {
        SetWindowTextW(g_action_btn, Tr(L"Finalizar", L"Finish"));
        SetWindowTextW(g_status_lbl, Tr(
            L"Tudo instalado corretamente! Clique em Finalizar para iniciar no systray.",
            L"Everything installed successfully! Click Finish to start in the systray."));
    } else if (!g_installing) {
        SetWindowTextW(g_action_btn, Tr(L"Instalar", L"Install"));
        SetWindowTextW(g_status_lbl, Tr(L"Pronto para instalar os arquivos e drivers.",
                                        L"Ready to install files and drivers."));
    }
}

void RunInstallWorker(fs::path install_dir, bool autostart, bool create_shortcut) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    PostStatus(15, Tr(L"Copiando arquivos para a pasta de instalacao...",
                      L"Copying files to installation folder..."));
    std::error_code ec;
    fs::create_directories(install_dir, ec);
    if (ec) {
        PostMessageW(g_hwnd, WM_INSTALL_DONE, FALSE,
                     reinterpret_cast<LPARAM>(_wcsdup(Tr(L"Erro ao criar a pasta de instalacao.",
                                                         L"Failed to create installation folder."))));
        CoUninitialize();
        return;
    }

    fs::path drv_path = install_dir / "xbox_classic_driver.exe";
    fs::path tst_path = install_dir / "xbox_classic_tester.exe";
    fs::path cfg_path = install_dir / "config.json";

    if (!ExtractResourceToFile(IDR_DRIVER_EXE, drv_path) ||
        !ExtractResourceToFile(IDR_TESTER_EXE, tst_path)) {
        PostMessageW(g_hwnd, WM_INSTALL_DONE, FALSE,
                     reinterpret_cast<LPARAM>(_wcsdup(Tr(
                         L"Erro ao extrair executaveis (feche o driver se estiver aberto).",
                         L"Failed to extract executables (close the driver if running)."))));
        CoUninitialize();
        return;
    }
    if (!fs::exists(cfg_path)) {
        ExtractResourceToFile(IDR_CONFIG_JSON, cfg_path);
    }
    SetLanguageInConfig(cfg_path, g_lang_en.load());

    PostStatus(45, Tr(L"Verificando/Instalando ViGEmBus...",
                      L"Checking/Installing ViGEmBus..."));
    if (!IsViGEmBusInstalled()) {
        if (!InstallViGEmBus()) {
            PostMessageW(g_hwnd, WM_INSTALL_DONE, FALSE,
                         reinterpret_cast<LPARAM>(_wcsdup(Tr(
                             L"Falha ao instalar o driver ViGEmBus.",
                             L"Failed to install ViGEmBus driver."))));
            CoUninitialize();
            return;
        }
    }

    PostStatus(75, Tr(L"Verificando controle USB e vinculando WinUSB...",
                      L"Checking USB controller and binding WinUSB..."));
    bool dev_present = false;
    bool has_winusb = false;
    std::string detected_hw_id;
    CheckControllerWinUSB(dev_present, has_winusb, detected_hw_id);
    if (dev_present && !has_winusb) {
        if (!InstallWinUsbWithLibwdi(detected_hw_id)) {
            PostMessageW(g_hwnd, WM_INSTALL_DONE, FALSE,
                         reinterpret_cast<LPARAM>(_wcsdup(Tr(
                             L"Falha ao vincular o driver WinUSB ao controle.",
                             L"Failed to bind WinUSB driver to controller."))));
            CoUninitialize();
            return;
        }
    }

    PostStatus(90, Tr(L"Configurando atalhos e inicializacao...",
                      L"Configuring shortcuts and startup..."));
    SetAutoStart(drv_path, autostart);
    if (create_shortcut) {
        CreateDesktopShortcut(drv_path, install_dir);
    }

    g_installed_dir = install_dir;
    const wchar_t* ok_msg = dev_present
        ? Tr(L"Tudo instalado corretamente! Clique em Finalizar para iniciar no systray.",
             L"Everything installed successfully! Click Finish to start in the systray.")
        : Tr(L"Arquivos e ViGEmBus instalados! Conecte o controle USB e clique em Finalizar.",
             L"Files and ViGEmBus installed! Plug in your USB controller and click Finish.");

    PostStatus(100, ok_msg);
    PostMessageW(g_hwnd, WM_INSTALL_DONE, TRUE, reinterpret_cast<LPARAM>(_wcsdup(ok_msg)));
    CoUninitialize();
}

void BrowseFolder(HWND hwnd) {
    BROWSEINFOW bi{};
    bi.hwndOwner = hwnd;
    bi.lpszTitle = L"Selecione a pasta de instalacao:";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (pidl) {
        wchar_t path[MAX_PATH]{};
        if (SHGetPathFromIDListW(pidl, path)) {
            fs::path p = fs::path(path) / L"XboxClassicDriver";
            SetWindowTextW(g_path_edit, p.wstring().c_str());
        }
        CoTaskMemFree(pidl);
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g_font = CreateFontW(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
            g_title_font = CreateFontW(20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

            g_title_lbl = CreateWindowW(L"STATIC", L"Xbox Classic Controller Driver - Instalacao",
                                       WS_CHILD | WS_VISIBLE, 22, 18, 410, 28, hwnd, nullptr, nullptr, nullptr);
            SendMessageW(g_title_lbl, WM_SETFONT, reinterpret_cast<WPARAM>(g_title_font), TRUE);

            g_english_chk = CreateWindowW(L"BUTTON", L"English",
                                          WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                          440, 20, 76, 22, hwnd,
                                          reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdEnglishChk)), nullptr, nullptr);
            SendMessageW(g_english_chk, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);

            g_sub_lbl = CreateWindowW(L"STATIC", L"Pasta de instalacao:",
                                     WS_CHILD | WS_VISIBLE, 22, 62, 200, 20, hwnd, nullptr, nullptr, nullptr);
            SendMessageW(g_sub_lbl, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);

            wchar_t prog_files[MAX_PATH]{};
            GetEnvironmentVariableW(L"ProgramFiles", prog_files, MAX_PATH);
            std::wstring default_dir = std::wstring(prog_files[0] ? prog_files : L"C:\\Program Files") + L"\\XboxClassicDriver";

            g_path_edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", default_dir.c_str(),
                                          WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                          22, 86, 390, 26, hwnd,
                                          reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdPathEdit)), nullptr, nullptr);
            SendMessageW(g_path_edit, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);

            g_browse_btn = CreateWindowW(L"BUTTON", L"Procurar...",
                                         WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                         422, 85, 92, 28, hwnd,
                                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBrowseBtn)), nullptr, nullptr);
            SendMessageW(g_browse_btn, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);

            g_autostart_chk = CreateWindowW(L"BUTTON", L"Iniciar automaticamente com o Windows",
                                            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                            22, 128, 360, 22, hwnd,
                                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdAutoStartChk)), nullptr, nullptr);
            SendMessageW(g_autostart_chk, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
            SendMessageW(g_autostart_chk, BM_SETCHECK, BST_CHECKED, 0);

            g_shortcut_chk = CreateWindowW(L"BUTTON", L"Criar atalho na Area de Trabalho",
                                           WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                           22, 156, 360, 22, hwnd,
                                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdShortcutChk)), nullptr, nullptr);
            SendMessageW(g_shortcut_chk, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
            SendMessageW(g_shortcut_chk, BM_SETCHECK, BST_CHECKED, 0);

            g_status_lbl = CreateWindowW(L"STATIC", L"Pronto para instalar os arquivos e drivers.",
                                         WS_CHILD | WS_VISIBLE,
                                         22, 200, 492, 22, hwnd,
                                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdStatusLbl)), nullptr, nullptr);
            SendMessageW(g_status_lbl, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);

            g_progress = CreateWindowExW(0, PROGRESS_CLASSW, nullptr,
                                         WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
                                         22, 228, 492, 22, hwnd,
                                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdProgress)), nullptr, nullptr);
            SendMessageW(g_progress, PBM_SETRANGE, 0, MAKELPARAM(0, 100));

            g_action_btn = CreateWindowW(L"BUTTON", L"Instalar",
                                         WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                                         310, 274, 100, 32, hwnd,
                                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdActionBtn)), nullptr, nullptr);
            SendMessageW(g_action_btn, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);

            g_cancel_btn = CreateWindowW(L"BUTTON", L"Cancelar",
                                         WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                         418, 274, 96, 32, hwnd,
                                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdCancelBtn)), nullptr, nullptr);
            SendMessageW(g_cancel_btn, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
            return 0;
        }

        case WM_COMMAND: {
            int id = LOWORD(wp);
            if (id == kIdEnglishChk) {
                g_lang_en = (SendMessageW(g_english_chk, BM_GETCHECK, 0, 0) == BST_CHECKED);
                ApplyInstallerLanguage();
            } else if (id == kIdBrowseBtn && !g_installing) {
                BrowseFolder(hwnd);
            } else if (id == kIdCancelBtn && !g_installing) {
                PostQuitMessage(0);
            } else if (id == kIdActionBtn) {
                if (g_install_finished) {
                    fs::path drv = g_installed_dir / "xbox_classic_driver.exe";
                    std::wstring drv_w = drv.wstring();
                    std::wstring dir_w = g_installed_dir.wstring();
                    ShellExecuteW(nullptr, L"open", drv_w.c_str(), nullptr, dir_w.c_str(), SW_SHOWNORMAL);
                    PostQuitMessage(0);
                } else if (!g_installing) {
                    wchar_t dir_buf[MAX_PATH]{};
                    GetWindowTextW(g_path_edit, dir_buf, MAX_PATH);
                    if (dir_buf[0] == L'\0') break;

                    g_installing = true;
                    EnableWindow(g_path_edit, FALSE);
                    EnableWindow(g_browse_btn, FALSE);
                    EnableWindow(g_autostart_chk, FALSE);
                    EnableWindow(g_shortcut_chk, FALSE);
                    EnableWindow(g_action_btn, FALSE);
                    EnableWindow(g_cancel_btn, FALSE);

                    bool autostart = (SendMessageW(g_autostart_chk, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    bool shortcut = (SendMessageW(g_shortcut_chk, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    std::thread(RunInstallWorker, fs::path(dir_buf), autostart, shortcut).detach();
                }
            }
            return 0;
        }

        case WM_INSTALL_PROGRESS: {
            SendMessageW(g_progress, PBM_SETPOS, wp, 0);
            auto* text = reinterpret_cast<wchar_t*>(lp);
            if (text) {
                SetWindowTextW(g_status_lbl, text);
                free(text);
            }
            return 0;
        }

        case WM_INSTALL_DONE: {
            g_installing = false;
            auto* text = reinterpret_cast<wchar_t*>(lp);
            if (wp == TRUE) {
                g_install_finished = true;
                if (text) SetWindowTextW(g_status_lbl, text);
                SetWindowTextW(g_action_btn, Tr(L"Finalizar", L"Finish"));
                EnableWindow(g_action_btn, TRUE);
                ShowWindow(g_cancel_btn, SW_HIDE);
            } else {
                if (text) {
                    SetWindowTextW(g_status_lbl, text);
                    MessageBoxW(hwnd, text, Tr(L"Erro na Instalacao", L"Installation Error"), MB_OK | MB_ICONERROR);
                }
                EnableWindow(g_path_edit, TRUE);
                EnableWindow(g_browse_btn, TRUE);
                EnableWindow(g_autostart_chk, TRUE);
                EnableWindow(g_shortcut_chk, TRUE);
                EnableWindow(g_action_btn, TRUE);
                EnableWindow(g_cancel_btn, TRUE);
            }
            if (text) free(text);
            return 0;
        }

        case WM_DESTROY:
            if (g_font) DeleteObject(g_font);
            if (g_title_font) DeleteObject(g_title_font);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int nCmdShow) {
    int argc = 0;
    LPWSTR* argv_w = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool check_only = false;
    for (int i = 1; i < argc; ++i) {
        if (std::wstring(argv_w[i]) == L"--check") check_only = true;
    }
    if (argv_w) LocalFree(argv_w);

    if (check_only) {
        bool vigem_ok = IsViGEmBusInstalled();
        bool dev_present = false, has_winusb = false;
        std::string hw_id;
        CheckControllerWinUSB(dev_present, has_winusb, hw_id);
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE* f = nullptr;
            freopen_s(&f, "CONOUT$", "w", stdout);
        }
        std::printf("ViGEmBus: %s | Controle: %s | WinUSB: %s\n",
                    vigem_ok ? "INSTALADO" : "NAO",
                    dev_present ? "CONECTADO" : "NAO",
                    has_winusb ? "VINCULADO" : "NAO");
        return (vigem_ok && (!dev_present || has_winusb)) ? 0 : 1;
    }

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(1));
    wc.hIconSm = LoadIconW(hInstance, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"XboxClassicInstallerClass";
    RegisterClassExW(&wc);

    RECT wr{0, 0, 540, 330};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&wr, style, FALSE);

    g_hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"Instalador - Xbox Classic Controller Driver",
        style, CW_USEDEFAULT, CW_USEDEFAULT,
        wr.right - wr.left, wr.bottom - wr.top,
        nullptr, nullptr, hInstance, nullptr);

    ShowWindow(g_hwnd, nCmdShow);
    UpdateWindow(g_hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
