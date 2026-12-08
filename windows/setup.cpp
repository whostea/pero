// Pero setup: per-user installer + uninstaller for the Windows host (no admin rights needed).
//   PeroSetup.exe                 interactive install
//   PeroSetup.exe /S [/AUTOSTART] [/D=<dir>]   silent install
//   uninstall.exe --uninstall [/S]             remove (registered in Settings > Apps)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <commctrl.h>
#include <tlhelp32.h>
#include <string>
#include <cstdio>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

static const wchar_t* kVersion = L"1.0.0";
static const wchar_t* kUninstKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Pero";
static const wchar_t* kAppleDevicesUrl = L"ms-windows-store://pdp/?productid=9NP83LWLPZ9K";

static void slog(const std::wstring& m) { // %TEMP%\pero-setup.log, for troubleshooting installs
    wchar_t t[MAX_PATH]; GetTempPathW(MAX_PATH, t);
    FILE* f = nullptr; _wfopen_s(&f, (std::wstring(t) + L"pero-setup.log").c_str(), L"a, ccs=UTF-8");
    if (f) { fwprintf(f, L"%s\n", m.c_str()); fclose(f); }
}
static std::wstring knownFolder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr; std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p))) r = p;
    CoTaskMemFree(p); return r;
}
static std::wstring selfPath() { wchar_t b[MAX_PATH]; GetModuleFileNameW(nullptr, b, MAX_PATH); return b; }
static std::wstring dirOf(const std::wstring& p) { return p.substr(0, p.find_last_of(L'\\')); }
static std::wstring startMenuLink() { return knownFolder(FOLDERID_Programs) + L"\\Pero.lnk"; }
static std::wstring startupLink() { return knownFolder(FOLDERID_Startup) + L"\\Pero.lnk"; } // same name the app's autostart toggle uses
static std::wstring oldStartupLink() { return knownFolder(FOLDERID_Startup) + L"\\Pero host.lnk"; } // pre-1.0 builds

static bool makeShortcut(const std::wstring& lnk, const std::wstring& target, const std::wstring& desc, const wchar_t* args = L"") {
    IShellLinkW* sl = nullptr; bool ok = false;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) return false;
    sl->SetPath(target.c_str()); sl->SetArguments(args); sl->SetWorkingDirectory(dirOf(target).c_str()); sl->SetDescription(desc.c_str());
    IPersistFile* pf = nullptr;
    if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf)))) { ok = SUCCEEDED(pf->Save(lnk.c_str(), TRUE)); pf->Release(); }
    sl->Release(); return ok;
}

// Ask a running host to quit (tray window), then make sure the app and its engine are gone.
static void stopHost() {
    for (HWND w = nullptr; (w = FindWindowExW(nullptr, w, L"PeroTray", nullptr)) != nullptr;) PostMessageW(w, WM_CLOSE, 0, 0);
    for (int i = 0; i < 30 && FindWindowW(L"PeroTray", nullptr); i++) Sleep(100);
    // The C# app has no window class we can rely on: kill it by name first (so it can't respawn
    // its engine), then any engine that is left.
    for (const wchar_t* name : { L"Pero.exe", L"pero-host.exe" }) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        PROCESSENTRY32W pe{ sizeof pe };
        if (snap != INVALID_HANDLE_VALUE && Process32FirstW(snap, &pe)) do {
            if (_wcsicmp(pe.szExeFile, name) == 0) {
                HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                if (h) { TerminateProcess(h, 0); WaitForSingleObject(h, 2000); CloseHandle(h); }
            }
        } while (Process32NextW(snap, &pe));
        if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
    }
}

static bool writeEmbedded(int id, const std::wstring& path) {
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA); if (!r) return false;
    HGLOBAL g = LoadResource(nullptr, r); DWORD n = SizeofResource(nullptr, r); const void* d = LockResource(g);
    for (int attempt = 0; attempt < 20; attempt++) { // the old exe may take a moment to unlock
        HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) { DWORD w = 0; BOOL ok = WriteFile(f, d, n, &w, nullptr); CloseHandle(f); return ok && w == n; }
        Sleep(150);
    }
    return false;
}

static void regStr(HKEY k, const wchar_t* name, const std::wstring& v) {
    RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
}
static void regDword(HKEY k, const wchar_t* name, DWORD v) { RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&v, sizeof v); }

static std::wstring installedDir() {
    wchar_t b[MAX_PATH]; DWORD n = sizeof b;
    if (RegGetValueW(HKEY_CURRENT_USER, kUninstKey, L"InstallLocation", RRF_RT_REG_SZ, nullptr, b, &n) == ERROR_SUCCESS) return b;
    return {};
}

static HRESULT CALLBACK linkCb(HWND, UINT msg, WPARAM, LPARAM lp, LONG_PTR) {
    if (msg == TDN_HYPERLINK_CLICKED) ShellExecuteW(nullptr, L"open", (LPCWSTR)lp, nullptr, nullptr, SW_SHOWNORMAL);
    return S_OK;
}

static int install(std::wstring dir, bool autostart, bool silent) {
    if (!silent) {
        TASKDIALOG_BUTTON btn[] = { { 100, L"Install" } };
        TASKDIALOGCONFIG tc{ sizeof tc };
        tc.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_ENABLE_HYPERLINKS | TDF_USE_HICON_MAIN;
        tc.hMainIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
        tc.pszWindowTitle = L"Pero setup";
        tc.pszMainInstruction = L"Install Pero for Windows";
        std::wstring content = L"Turns your iPad + Apple Pencil into a Windows pen tablet: pressure, tilt, hover, eraser.\n\n"
                               L"Installs for the current user to:\n" + dir + L"\n\nNo admin rights needed. "
                               L"Pero runs in the tray and connects to the Pero iPad app over Wi-Fi or USB.";
        tc.pszContent = content.c_str();
        tc.pButtons = btn; tc.cButtons = 1; tc.dwCommonButtons = TDCBF_CANCEL_BUTTON; tc.nDefaultButton = 100;
        tc.pszVerificationText = L"Start Pero automatically with Windows";
        tc.pfCallback = linkCb;
        int pressed = 0; BOOL verify = TRUE;
        tc.dwFlags |= TDF_VERIFICATION_FLAG_CHECKED;
        if (FAILED(TaskDialogIndirect(&tc, &pressed, nullptr, &verify)) || pressed != 100) return 1;
        autostart = verify != FALSE;
    }
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    stopHost();
    std::wstring host = dir + L"\\pero-host.exe", app = dir + L"\\Pero.exe", uninst = dir + L"\\uninstall.exe";
    if (!writeEmbedded(101, host) || !writeEmbedded(102, app)) {
        slog(L"install: could not write to " + dir);
        if (!silent) MessageBoxW(nullptr, (L"Could not write to " + dir).c_str(), L"Pero setup", MB_ICONERROR);
        return 2;
    }
    CopyFileW(selfPath().c_str(), uninst.c_str(), FALSE);
    makeShortcut(startMenuLink(), app, L"Pero: iPad as a pen tablet");
    DeleteFileW(oldStartupLink().c_str());
    if (autostart) makeShortcut(startupLink(), app, L"Pero: iPad as a pen tablet", L"--tray"); else DeleteFileW(startupLink().c_str());

    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kUninstKey, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        regStr(k, L"DisplayName", L"Pero (iPad pen tablet)");
        regStr(k, L"DisplayVersion", kVersion);
        regStr(k, L"Publisher", L"Pero contributors");
        regStr(k, L"DisplayIcon", app);
        regStr(k, L"InstallLocation", dir);
        regStr(k, L"UninstallString", L"\"" + uninst + L"\" --uninstall");
        regStr(k, L"QuietUninstallString", L"\"" + uninst + L"\" --uninstall /S");
        regStr(k, L"URLInfoAbout", L"https://github.com/whostea/pero");
        regDword(k, L"NoModify", 1); regDword(k, L"NoRepair", 1); regDword(k, L"EstimatedSize", 72000);
        RegCloseKey(k);
    }
    ShellExecuteW(nullptr, L"open", app.c_str(), silent ? L"--tray" : nullptr, dir.c_str(), SW_SHOWNORMAL);

    if (!silent) {
        TASKDIALOGCONFIG tc{ sizeof tc };
        tc.dwFlags = TDF_ENABLE_HYPERLINKS | TDF_USE_HICON_MAIN;
        tc.hMainIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
        tc.pszWindowTitle = L"Pero setup";
        tc.pszMainInstruction = L"Pero is installed and running";
        tc.pszContent = L"The Pero window is open; closing it keeps Pero running in the tray.\n\n"
                        L"Open the Pero app on your iPad:\n"
                        L"• Wi-Fi: same network, it connects by itself.\n"
                        L"• USB: needs Apple's driver service — install <a href=\"ms-windows-store://pdp/?productid=9NP83LWLPZ9K\">Apple Devices</a> "
                        L"from the Microsoft Store, plug the iPad in and tap Trust.";
        tc.dwCommonButtons = TDCBF_OK_BUTTON; tc.pfCallback = linkCb;
        TaskDialogIndirect(&tc, nullptr, nullptr, nullptr);
    }
    return 0;
}

static int uninstall(bool silent, const std::wstring& fromTempDir) {
    std::wstring dir = fromTempDir.empty() ? installedDir() : fromTempDir;
    if (dir.empty()) dir = dirOf(selfPath());
    slog(L"uninstall: self=" + selfPath() + L" dir=" + dir + L" fromTemp=" + fromTempDir);
    // We can't delete our own exe while it runs: re-launch a temp copy that does the work.
    if (fromTempDir.empty() && _wcsicmp(dirOf(selfPath()).c_str(), dir.c_str()) == 0) {
        wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
        std::wstring copy = std::wstring(tmp) + L"pero-uninstall.exe";
        BOOL c = CopyFileW(selfPath().c_str(), copy.c_str(), FALSE);
        slog(L"copy to " + copy + (c ? L" ok" : L" FAILED " + std::to_wstring(GetLastError())));
        std::wstring args = L"--uninstall --from-temp=\"" + dir + L"\"" + (silent ? L" /S" : L"");
        ShellExecuteW(nullptr, L"open", copy.c_str(), args.c_str(), tmp, SW_SHOWNORMAL);
        return 0;
    }
    if (!silent && MessageBoxW(nullptr, L"Remove Pero from this PC?", L"Pero", MB_YESNO | MB_ICONQUESTION) != IDYES) return 1;
    stopHost();
    for (const wchar_t* f : { L"Pero.exe", L"pero-host.exe", L"uninstall.exe", L"pero-host.ini", L"pero-host.log" }) DeleteFileW((dir + L"\\" + f).c_str());
    RemoveDirectoryW(dir.c_str());
    DeleteFileW(startMenuLink().c_str());
    DeleteFileW(startupLink().c_str());
    DeleteFileW(oldStartupLink().c_str());
    // settings live in %APPDATA%\Pero; keep them unless the user says otherwise
    std::wstring cfg = knownFolder(FOLDERID_RoamingAppData) + L"\\Pero";
    if (!silent && GetFileAttributesW(cfg.c_str()) != INVALID_FILE_ATTRIBUTES &&
        MessageBoxW(nullptr, L"Also delete your Pero settings (pressure curve, buttons, gestures)?", L"Pero", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES) {
        for (const wchar_t* f : { L"pero.ini", L"pero-engine.log", L"pero-engine.log.old" }) DeleteFileW((cfg + L"\\" + f).c_str());
        RemoveDirectoryW(cfg.c_str());
    }
    RegDeleteKeyW(HKEY_CURRENT_USER, kUninstKey);
    if (!fromTempDir.empty()) MoveFileExW(selfPath().c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    if (!silent) MessageBoxW(nullptr, L"Pero was removed.", L"Pero", MB_ICONINFORMATION);
    return 0;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR cmd, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::wstring a = cmd ? cmd : L"";
    bool silent = a.find(L"/S") != std::wstring::npos;
    if (a.find(L"--uninstall") != std::wstring::npos) {
        std::wstring from; size_t p = a.find(L"--from-temp=\"");
        if (p != std::wstring::npos) { p += 13; from = a.substr(p, a.find(L'"', p) - p); }
        return uninstall(silent, from);
    }
    std::wstring dir = knownFolder(FOLDERID_UserProgramFiles) + L"\\Pero";
    size_t d = a.find(L"/D=");
    if (d != std::wstring::npos) { dir = a.substr(d + 3); while (!dir.empty() && (dir.back() == L' ' || dir.back() == L'"')) dir.pop_back(); if (!dir.empty() && dir[0] == L'"') dir.erase(0, 1); }
    return install(dir, a.find(L"/AUTOSTART") != std::wstring::npos, silent);
}
