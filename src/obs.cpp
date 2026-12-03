#include "obs.h"
#include "plugin_hashes.h"

#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <algorithm>
#include <cwctype>
#include <fstream>
#include <sstream>

namespace {

constexpr int kMinObsMajor = 31;

// Exit codes of the elevated helper, on top of ordinary Win32 errors.
constexpr DWORD kExitAltered = ERROR_INVALID_IMAGE_HASH;    // source files differ from the shipped ones
constexpr DWORD kExitInUse = ERROR_SHARING_VIOLATION;       // OBS has the plugin loaded

std::wstring ModulePath() {
    std::wstring path(512, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, path.data(), (DWORD)path.size());
        if (n == 0) return {};
        if (n < path.size()) { path.resize(n); return path; }
        path.resize(path.size() * 2);
    }
}

bool Exists(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}
bool DirExists(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    wchar_t* p = nullptr;
    std::wstring s;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p))) s = p;
    CoTaskMemFree(p);
    return s;
}
std::wstring PluginRoot() { return KnownFolder(FOLDERID_ProgramData) + L"\\obs-studio\\plugins\\omtplugin"; }
std::wstring PluginDir() { return PluginRoot() + L"\\bin\\64bit"; }

std::wstring RegString(HKEY root, const wchar_t* key, const wchar_t* value, REGSAM view) {
    HKEY h = nullptr;
    if (RegOpenKeyExW(root, key, 0, KEY_READ | view, &h) != ERROR_SUCCESS) return {};
    std::wstring out;
    DWORD type = 0, size = 0;
    if (RegQueryValueExW(h, value, nullptr, &type, nullptr, &size) == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && size) {
        std::wstring buf(size / sizeof(wchar_t) + 1, L'\0');
        if (RegQueryValueExW(h, value, nullptr, &type, reinterpret_cast<BYTE*>(buf.data()), &size) == ERROR_SUCCESS) {
            buf.resize(wcsnlen(buf.c_str(), buf.size()));
            out = buf;
        }
    }
    RegCloseKey(h);
    while (!out.empty() && (out.back() == L'\\' || out.back() == L'/')) out.pop_back();
    return out;
}

bool IsObsDir(const std::wstring& dir) { return !dir.empty() && Exists(dir + L"\\bin\\64bit\\obs64.exe"); }

// Steam libraries listed in libraryfolders.vdf ("path" entries).
std::vector<std::wstring> SteamLibraries() {
    std::vector<std::wstring> libs;
    std::wstring steam = RegString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath", KEY_WOW64_32KEY);
    if (steam.empty()) steam = RegString(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", 0);
    if (steam.empty()) return libs;
    std::replace(steam.begin(), steam.end(), L'/', L'\\');
    libs.push_back(steam);
    std::ifstream f(steam + L"\\steamapps\\libraryfolders.vdf");
    std::string line;
    while (std::getline(f, line)) {
        const size_t key = line.find("\"path\"");
        if (key == std::string::npos) continue;
        const size_t a = line.find('"', key + 6), b = a == std::string::npos ? a : line.find('"', a + 1);
        if (a == std::string::npos || b == std::string::npos) continue;
        std::string raw = line.substr(a + 1, b - a - 1), path;
        for (size_t i = 0; i < raw.size(); i++) {            // vdf escapes backslashes
            if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == '\\') i++;
            path += raw[i];
        }
        const int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), (int)path.size(), nullptr, 0);
        std::wstring w(n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), (int)path.size(), w.data(), n);
        libs.push_back(w);
    }
    return libs;
}

std::wstring ObsInstallDir() {
    for (REGSAM view : { KEY_WOW64_64KEY, KEY_WOW64_32KEY }) {
        const std::wstring dir = RegString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\OBS Studio", nullptr, view);
        if (IsObsDir(dir)) return dir;
        const std::wstring uninst = RegString(HKEY_LOCAL_MACHINE,
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\OBS Studio", L"InstallLocation", view);
        if (IsObsDir(uninst)) return uninst;
    }
    const std::wstring pf = KnownFolder(FOLDERID_ProgramFilesX64) + L"\\obs-studio";
    if (IsObsDir(pf)) return pf;
    for (const auto& lib : SteamLibraries()) {
        const std::wstring dir = lib + L"\\steamapps\\common\\OBS Studio";
        if (IsObsDir(dir)) return dir;
    }
    return {};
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
    return major > 0;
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

std::string Sha256Hex(const std::vector<uint8_t>& data) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    uint8_t digest[32] = {};
    std::string hex;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
        BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0 &&
        BCryptHashData(hash, const_cast<PUCHAR>(data.data()), (ULONG)data.size(), 0) == 0 &&
        BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
        static const char* digits = "0123456789abcdef";
        for (uint8_t b : digest) { hex += digits[b >> 4]; hex += digits[b & 15]; }
    }
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return hex;
}

bool SameHash(const std::string& a, const char* b) {
    if (a.size() != strlen(b)) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
    return true;
}

// Reads a whole file through a handle that nobody else may write or delete while we hold it,
// refusing links and junctions: what is hashed is exactly what gets copied.
DWORD ReadLocked(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD err = ERROR_SUCCESS;
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER size{};
    if (!GetFileInformationByHandle(f, &info) || (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
        !GetFileSizeEx(f, &size) || size.QuadPart <= 0 || size.QuadPart > 256ll * 1024 * 1024) {
        err = ERROR_BAD_FORMAT;
    } else {
        out.resize((size_t)size.QuadPart);
        DWORD got = 0;
        if (!ReadFile(f, out.data(), (DWORD)out.size(), &got, nullptr) || got != out.size()) err = ERROR_READ_FAULT;
    }
    CloseHandle(f);
    return err;
}

// Writes `data` next to `dest`, then swaps it in. Fails with kExitInUse when OBS has `dest` loaded.
DWORD Replace(const std::wstring& dest, const std::vector<uint8_t>& data) {
    const std::wstring temp = dest + L".new";
    HANDLE f = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD put = 0;
    const BOOL ok = WriteFile(f, data.data(), (DWORD)data.size(), &put, nullptr) && put == data.size() && FlushFileBuffers(f);
    const DWORD writeErr = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(f);
    if (!ok) { DeleteFileW(temp.c_str()); return writeErr ? writeErr : ERROR_WRITE_FAULT; }
    if (MoveFileExW(temp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return ERROR_SUCCESS;
    const DWORD err = GetLastError();
    DeleteFileW(temp.c_str());
    return (err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION || err == ERROR_USER_MAPPED_FILE) && ProcessRunning(L"obs64.exe")
        ? kExitInUse : err;
}

// SYSTEM and Administrators: full control. Users: read and execute. Owner: Administrators.
// Protected, so nothing inherited from ProgramData (where every user may create files) applies.
DWORD LockDown(const std::wstring& root) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)", SDDL_REVISION_1, &sd, nullptr))
        return GetLastError();
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = nullptr;
    PSID owner = nullptr;
    GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted);
    GetSecurityDescriptorOwner(sd, &owner, &defaulted);
    std::wstring path = root;
    DWORD err = TreeResetNamedSecurityInfoW(path.data(), SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
        owner, nullptr, dacl, nullptr, FALSE, nullptr, ProgressInvokeNever, nullptr);
    LocalFree(sd);
    return err;
}

} // namespace

std::wstring AppDir() {
    const std::wstring s = ModulePath();
    const size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : s.substr(0, slash);
}

ObsInfo DetectObs() {
    ObsInfo info;
    const std::wstring dir = ObsInstallDir();
    if (!dir.empty()) {
        info.installed = true;
        const bool known = FileVersion(dir + L"\\bin\\64bit\\obs64.exe", info.major, info.version);
        if (!known) info.version.clear();
        info.compatible = !known || info.major >= kMinObsMajor;
    }
    const std::wstring plugin = PluginDir() + L"\\omtplugin.dll", codec = PluginDir() + L"\\libvmx.dll";
    info.pluginInstalled = (Exists(plugin) && Exists(codec)) ||
                           (!dir.empty() && Exists(dir + L"\\obs-plugins\\64bit\\omtplugin.dll"));
    if (Exists(plugin) && Exists(codec)) {
        std::vector<uint8_t> a, b;
        info.pluginCurrent = ReadLocked(plugin, a) == ERROR_SUCCESS && ReadLocked(codec, b) == ERROR_SUCCESS &&
                             SameHash(Sha256Hex(a), FLUXOMT_PLUGIN_SHA256) && SameHash(Sha256Hex(b), FLUXOMT_CODEC_SHA256);
    }
    info.running = ProcessRunning(L"obs64.exe");
    return info;
}

PluginResult InstallObsPlugin(HWND owner) {
    PluginResult result;
    const std::wstring app = AppDir();
    if (!Exists(app + L"\\obs-plugin\\omtplugin.dll") || !Exists(app + L"\\libvmx.dll")) {
        result.status = PluginInstall::FilesMissing;
        return result;
    }
    // A running OBS keeps the plugin loaded: ask for it to be closed before any UAC prompt.
    if (ProcessRunning(L"obs64.exe") && (Exists(PluginDir() + L"\\omtplugin.dll") || Exists(PluginDir() + L"\\libvmx.dll"))) {
        result.status = PluginInstall::ObsRunning;
        return result;
    }
    const std::wstring self = ModulePath();
    SHELLEXECUTEINFOW sei{ sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.hwnd = owner;
    sei.lpVerb = L"runas";
    sei.lpFile = self.c_str();
    sei.lpParameters = L"--install-obs-plugin";
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
        result.code = GetLastError();
        result.status = result.code == ERROR_CANCELLED ? PluginInstall::Cancelled : PluginInstall::Failed;
        return result;
    }
    DWORD code = ERROR_TIMEOUT;
    if (WaitForSingleObject(sei.hProcess, 5 * 60 * 1000) == WAIT_OBJECT_0) GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    result.code = code;
    result.status = code == ERROR_SUCCESS ? PluginInstall::Done
        : code == kExitInUse ? PluginInstall::ObsRunning
        : code == kExitAltered ? PluginInstall::FilesAltered
        : code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND ? PluginInstall::FilesMissing
        : PluginInstall::Failed;
    return result;
}

int InstallObsPluginElevatedMain() {
    // 1. the source files, held open and checked against the hashes compiled into this program
    const std::wstring app = AppDir();
    std::vector<uint8_t> plugin, codec;
    DWORD err = ReadLocked(app + L"\\obs-plugin\\omtplugin.dll", plugin);
    if (err == ERROR_SUCCESS) err = ReadLocked(app + L"\\libvmx.dll", codec);
    if (err != ERROR_SUCCESS) return (int)err;
    if (!SameHash(Sha256Hex(plugin), FLUXOMT_PLUGIN_SHA256) || !SameHash(Sha256Hex(codec), FLUXOMT_CODEC_SHA256))
        return (int)kExitAltered;

    // 2. the destination, owned by the administrators and closed to everyone else
    const std::wstring root = PluginRoot(), dir = PluginDir();
    const int made = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    if (made != ERROR_SUCCESS && made != ERROR_ALREADY_EXISTS && made != ERROR_FILE_EXISTS) return made;
    if ((err = LockDown(root)) != ERROR_SUCCESS) return (int)err;

    // 3. nothing else may sit next to the plugin: a stray DLL there would be loaded by OBS
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW((dir + L"\\*.dll").c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (_wcsicmp(fd.cFileName, L"omtplugin.dll") != 0 && _wcsicmp(fd.cFileName, L"libvmx.dll") != 0)
                DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }

    // 4. codec first, then the plugin that needs it; each swapped in atomically
    if ((err = Replace(dir + L"\\libvmx.dll", codec)) != ERROR_SUCCESS) return (int)err;
    return (int)Replace(dir + L"\\omtplugin.dll", plugin);
}
