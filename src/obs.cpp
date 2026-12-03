#include "obs.h"

#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

namespace {

constexpr int kMinObsMajor = 31;

std::wstring AppDir() {
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    std::wstring s(path, n);
    const size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : s.substr(0, slash);
}

bool Exists(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring ProgramData() {
    wchar_t* p = nullptr;
    std::wstring s;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &p))) s = p;
    CoTaskMemFree(p);
    return s;
}
std::wstring PluginDir() { return ProgramData() + L"\\obs-studio\\plugins\\omtplugin\\bin\\64bit"; }

std::wstring ObsInstallDir() {
    for (REGSAM view : { KEY_WOW64_64KEY, KEY_WOW64_32KEY }) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\OBS Studio", 0, KEY_READ | view, &key) != ERROR_SUCCESS) continue;
        wchar_t buf[MAX_PATH] = {};
        DWORD size = sizeof(buf) - sizeof(wchar_t), type = 0;
        const LSTATUS st = RegQueryValueExW(key, nullptr, nullptr, &type, reinterpret_cast<BYTE*>(buf), &size);
        RegCloseKey(key);
        if (st == ERROR_SUCCESS && type == REG_SZ) {
            const std::wstring dir(buf);
            if (Exists(dir + L"\\bin\\64bit\\obs64.exe")) return dir;
        }
    }
    wchar_t* pf = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFilesX64, 0, nullptr, &pf))) dir = std::wstring(pf) + L"\\obs-studio";
    CoTaskMemFree(pf);
    return Exists(dir + L"\\bin\\64bit\\obs64.exe") ? dir : std::wstring();
}

bool FileVersion(const std::wstring& path, int& major, std::wstring& text) {
    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (!size) return false;
    std::vector<BYTE> data(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data())) return false;
    VS_FIXEDFILEINFO* info = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) || !info) return false;
    major = HIWORD(info->dwFileVersionMS);
    text = std::to_wstring(major) + L"." + std::to_wstring(LOWORD(info->dwFileVersionMS)) + L"." +
           std::to_wstring(HIWORD(info->dwFileVersionLS));
    return true;
}

bool ProcessRunning(const wchar_t* exe) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{ sizeof(pe) };
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (_wcsicmp(pe.szExeFile, exe) == 0) { found = true; break; }
    CloseHandle(snap);
    return found;
}

// Returns a Win32 error code (ERROR_SUCCESS when both files are in place).
DWORD CopyPluginFiles() {
    const std::wstring app = AppDir(), dest = PluginDir();
    const std::wstring plugin = app + L"\\obs-plugin\\omtplugin.dll", codec = app + L"\\libvmx.dll";
    if (!Exists(plugin) || !Exists(codec)) return ERROR_FILE_NOT_FOUND;
    const int made = SHCreateDirectoryExW(nullptr, dest.c_str(), nullptr);
    if (made != ERROR_SUCCESS && made != ERROR_ALREADY_EXISTS && made != ERROR_FILE_EXISTS) return (DWORD)made;
    if (!CopyFileW(plugin.c_str(), (dest + L"\\omtplugin.dll").c_str(), FALSE)) return GetLastError();
    if (!CopyFileW(codec.c_str(), (dest + L"\\libvmx.dll").c_str(), FALSE)) return GetLastError();
    return ERROR_SUCCESS;
}

bool IsLocked(DWORD err) {
    return err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION || err == ERROR_USER_MAPPED_FILE;
}

} // namespace

ObsInfo DetectObs() {
    ObsInfo info;
    const std::wstring dir = ObsInstallDir();
    if (!dir.empty()) {
        info.installed = true;
        FileVersion(dir + L"\\bin\\64bit\\obs64.exe", info.major, info.version);
        info.compatible = info.major >= kMinObsMajor;
    }
    info.pluginInstalled = Exists(PluginDir() + L"\\omtplugin.dll") ||
                           (!dir.empty() && Exists(dir + L"\\obs-plugins\\64bit\\omtplugin.dll"));
    info.running = ProcessRunning(L"obs64.exe");
    return info;
}

PluginInstall InstallObsPlugin(HWND owner) {
    const DWORD err = CopyPluginFiles();
    if (err == ERROR_SUCCESS) return PluginInstall::Done;
    if (err == ERROR_FILE_NOT_FOUND) return PluginInstall::FilesMissing;
    if (IsLocked(err)) return PluginInstall::ObsLocksFile;
    if (err != ERROR_ACCESS_DENIED) return PluginInstall::Failed;

    // The folder belongs to an administrator: finish the copy from an elevated instance.
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, ARRAYSIZE(self));
    SHELLEXECUTEINFOW sei{ sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.hwnd = owner;
    sei.lpVerb = L"runas";
    sei.lpFile = self;
    sei.lpParameters = L"--install-obs-plugin";
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess)
        return GetLastError() == ERROR_CANCELLED ? PluginInstall::Cancelled : PluginInstall::Failed;
    WaitForSingleObject(sei.hProcess, 60'000);
    DWORD code = 1;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    if (code == ERROR_SUCCESS) return PluginInstall::Done;
    return IsLocked(code) ? PluginInstall::ObsLocksFile : PluginInstall::Failed;
}

int InstallObsPluginElevatedMain() { return (int)CopyPluginFiles(); }
