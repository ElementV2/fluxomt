#include "update.h"
#include "ui.h"
#include "version.h"

#include <winhttp.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <ctime>
#include <mutex>
#include <thread>

namespace {

// Where the releases are. The installer is only ever taken from this repository's releases.
const wchar_t* const kLatestRelease = L"https://api.github.com/repos/ElementV2/fluxomt/releases/latest";
const wchar_t* const kDownloadPrefix = L"https://github.com/ElementV2/fluxomt/releases/download/";
const wchar_t* const kReleasesPage = L"https://github.com/ElementV2/fluxomt/releases/latest";
const wchar_t* const kUserAgent = L"FluxOMT/" FLUXOMT_VERSION_W;
constexpr uint64_t kMaxInstaller = 200ull << 20;        // nothing bigger is accepted

// ------------------------------------------------------------------ small helpers

std::wstring Wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring AppFolder() {
    std::wstring path(1024, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), (DWORD)path.size()));
    return path.substr(0, path.find_last_of(L"\\/"));
}

// A copy put there by the installer has its uninstaller beside it: only that one is updated in
// place. A copy unzipped somewhere is left alone (the installer would install a second one).
bool InstalledBySetup() {
    return GetFileAttributesW((AppFolder() + L"\\unins000.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring PrefsPath() {
    static std::wstring path;
    if (!path.empty()) return path;
    wchar_t* appdata = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata))) {
        path = std::wstring(appdata) + L"\\FluxOMT";
        CreateDirectoryW(path.c_str(), nullptr);
        path += L"\\update.ini";
    }
    CoTaskMemFree(appdata);
    return path;
}
std::wstring PrefGet(const wchar_t* key, const wchar_t* fallback) {
    wchar_t buf[256] = {};
    GetPrivateProfileStringW(L"update", key, fallback, buf, ARRAYSIZE(buf), PrefsPath().c_str());
    return buf;
}
void PrefSet(const wchar_t* key, const std::wstring& value) {
    WritePrivateProfileStringW(L"update", key, value.c_str(), PrefsPath().c_str());
}

// ------------------------------------------------------------------ HTTPS (WinHTTP)

struct Internet {
    HINTERNET h = nullptr;
    ~Internet() { if (h) WinHttpCloseHandle(h); }
};

// GET over HTTPS. `sink` receives the body piece by piece and returns false to stop. False when
// the request fails, is not answered with 200, or was stopped.
bool HttpsGet(const std::wstring& url, const wchar_t* accept, const std::function<bool(const BYTE*, DWORD)>& sink, uint64_t* length = nullptr) {
    URL_COMPONENTS parts{ sizeof(parts) };
    wchar_t host[256] = {}, path[2048] = {};
    parts.lpszHostName = host; parts.dwHostNameLength = ARRAYSIZE(host);
    parts.lpszUrlPath = path; parts.dwUrlPathLength = ARRAYSIZE(path);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS) return false;

    Internet session, connection, request;
    session.h = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session.h) return false;
    WinHttpSetTimeouts(session.h, 8000, 8000, 8000, 20000);
    connection.h = WinHttpConnect(session.h, host, parts.nPort, 0);
    if (!connection.h) return false;
    request.h = WinHttpOpenRequest(connection.h, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!request.h) return false;
    // a redirection may go to another GitHub host, never down to plain HTTP
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
    const std::wstring headers = std::wstring(L"Accept: ") + accept + L"\r\n";
    if (!WinHttpSendRequest(request.h, headers.c_str(), (DWORD)headers.size(), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.h, nullptr)) return false;
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                             WINHTTP_NO_HEADER_INDEX) || status != 200) return false;
    if (length) {
        wchar_t text[32] = {};
        DWORD bytes = sizeof(text);
        *length = WinHttpQueryHeaders(request.h, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, text, &bytes, WINHTTP_NO_HEADER_INDEX)
                      ? _wcstoui64(text, nullptr, 10) : 0;
    }
    std::vector<BYTE> buffer(64 * 1024);
    for (;;) {
        DWORD got = 0;
        if (!WinHttpReadData(request.h, buffer.data(), (DWORD)buffer.size(), &got)) return false;
        if (got == 0) return true;
        if (!sink(buffer.data(), got)) return false;
    }
}

// ------------------------------------------------------------------ the little JSON that is needed

// The string value of the first `"key":` at or after `from` (and before `until`), unescaped.
// npos in `at` when there is none.
std::string JsonString(const std::string& json, const char* key, size_t from, size_t until, size_t* at = nullptr) {
    const std::string needle = std::string("\"") + key + "\"";
    size_t p = json.find(needle, from);
    if (at) *at = std::string::npos;
    if (p == std::string::npos || p >= until) return {};
    size_t q = p + needle.size();
    while (q < json.size() && (json[q] == ' ' || json[q] == '\t' || json[q] == '\r' || json[q] == '\n')) q++;
    if (q >= json.size() || json[q] != ':') return {};
    q++;
    while (q < json.size() && (json[q] == ' ' || json[q] == '\t' || json[q] == '\r' || json[q] == '\n')) q++;
    if (q >= json.size() || json[q] != '"') return {};     // null, a number, an object: not a string
    std::string out;
    for (q++; q < json.size() && json[q] != '"'; q++) {
        if (json[q] != '\\') { out += json[q]; continue; }
        if (++q >= json.size()) break;
        switch (json[q]) {
        case 'n': out += '\n'; break;
        case 'r': break;
        case 't': out += ' '; break;
        case 'u': {
            if (q + 4 >= json.size()) break;
            const unsigned code = (unsigned)strtoul(json.substr(q + 1, 4).c_str(), nullptr, 16);
            q += 4;
            wchar_t w[2] = { (wchar_t)code, 0 };
            char utf8[8] = {};
            const int n = WideCharToMultiByte(CP_UTF8, 0, w, 1, utf8, sizeof(utf8), nullptr, nullptr);
            out.append(utf8, n > 0 ? n : 0);
            break;
        }
        default: out += json[q]; break;        // \" \\ \/
        }
    }
    if (at) *at = p;
    return out;
}

// The number after the last `"key":` before `before`.
uint64_t JsonNumberBefore(const std::string& json, const char* key, size_t from, size_t before) {
    const std::string needle = std::string("\"") + key + "\"";
    const size_t p = json.rfind(needle, before);
    if (p == std::string::npos || p < from) return 0;
    size_t q = p + needle.size();
    while (q < json.size() && (json[q] == ' ' || json[q] == ':')) q++;
    return _strtoui64(json.c_str() + q, nullptr, 10);
}

// Release notes are Markdown, written with what is new first: keep the first lines as plain text.
std::wstring PlainNotes(const std::string& body) {
    std::wstring text = Wide(body), out;
    int lines = 0;
    size_t start = 0;
    while (start < text.size() && lines < 6 && out.size() < 360) {
        size_t end = text.find(L'\n', start);
        if (end == std::wstring::npos) end = text.size();
        std::wstring line = text.substr(start, end - start);
        start = end + 1;
        size_t first = line.find_first_not_of(L" \t>");
        if (first == std::wstring::npos) continue;
        // a heading ends what is new (the notes go on with "Installation" and the like)
        if (line[first] == L'#') { if (!out.empty()) break; continue; }
        line = line.substr(first);
        if (line.rfind(L"- ", 0) == 0 || line.rfind(L"* ", 0) == 0) line = L"• " + line.substr(2);
        std::wstring clean;
        for (wchar_t c : line) if (c != L'*' && c != L'`' && c != L'_') clean += c;
        out += (out.empty() ? L"" : L"\n") + clean;
        lines++;
    }
    return out;
}

UpdateResult CheckLatest(UpdateInfo& info) {
    std::string json;
    const bool ok = HttpsGet(kLatestRelease, L"application/vnd.github+json", [&](const BYTE* data, DWORD n) {
        json.append(reinterpret_cast<const char*>(data), n);
        return json.size() < (2u << 20);
    });
    if (!ok) return UpdateResult::Failed;
    std::string tag = JsonString(json, "tag_name", 0, json.size());
    if (tag.empty()) return UpdateResult::Failed;
    if (tag[0] == 'v' || tag[0] == 'V') tag.erase(0, 1);
    info = {};
    info.version = Wide(tag);
    info.page = Wide(JsonString(json, "html_url", 0, json.size()));
    if (info.page.rfind(L"https://github.com/", 0) != 0) info.page = kReleasesPage;
    info.notes = PlainNotes(JsonString(json, "body", 0, json.size()));

    // the installer among the files attached to the release: "FluxOMT-Setup-x.y.z.exe"
    const size_t assets = json.find("\"assets\"");
    size_t from = assets == std::string::npos ? json.size() : assets;
    for (;;) {
        size_t at = std::string::npos;
        const std::string url = JsonString(json, "browser_download_url", from, json.size(), &at);
        if (at == std::string::npos) break;
        const std::wstring w = Wide(url);
        const bool setup = w.rfind(kDownloadPrefix, 0) == 0 && w.find(L"Setup") != std::wstring::npos &&
                           w.size() > 4 && _wcsicmp(w.c_str() + w.size() - 4, L".exe") == 0;
        if (setup) {
            info.url = w;
            // size and digest come before the address inside the same asset
            info.size = JsonNumberBefore(json, "size", from, at);
            const size_t d = json.rfind("\"digest\"", at);
            if (d != std::string::npos && d >= from) {
                const std::string digest = JsonString(json, "digest", d, at);
                if (digest.rfind("sha256:", 0) == 0 && digest.size() == 7 + 64) info.sha256 = digest.substr(7);
            }
            break;
        }
        from = at + 1;
    }
    return CompareVersions(info.version, FLUXOMT_VERSION_W) > 0 ? UpdateResult::Available : UpdateResult::UpToDate;
}

// ------------------------------------------------------------------ download

struct Sha256 {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    Sha256() {
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0);
    }
    ~Sha256() {
        if (hash) BCryptDestroyHash(hash);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
    void Add(const BYTE* data, DWORD n) { if (hash) BCryptHashData(hash, const_cast<PUCHAR>(data), n, 0); }
    std::string Hex() {
        BYTE digest[32] = {};
        if (!hash || BCryptFinishHash(hash, digest, sizeof(digest), 0) != 0) return {};
        static const char* const h = "0123456789abcdef";
        std::string out;
        for (BYTE b : digest) { out += h[b >> 4]; out += h[b & 15]; }
        return out;
    }
};

// Downloads the installer into the user's temporary folder and checks it. Returns the path, or
// an empty string with `error` set. `progress` returns false to cancel.
std::wstring Download(const UpdateInfo& info, const std::function<bool(uint64_t, uint64_t)>& progress, std::wstring& error) {
    if (info.url.rfind(kDownloadPrefix, 0) != 0) { error = L"Cette version n'a pas d'installateur."; return {}; }
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring folder = std::wstring(temp) + L"FluxOMT-Update";
    CreateDirectoryW(folder.c_str(), nullptr);
    const std::wstring path = folder + L"\\FluxOMT-Setup-" + info.version + L".exe";
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) { error = L"Impossible d'écrire dans le dossier temporaire."; return {}; }

    Sha256 sha;
    uint64_t done = 0, total = info.size;
    bool cancelled = false, written = true;
    const bool ok = HttpsGet(info.url, L"application/octet-stream", [&](const BYTE* data, DWORD n) {
        DWORD put = 0;
        if (!WriteFile(file, data, n, &put, nullptr) || put != n) { written = false; return false; }
        sha.Add(data, n);
        done += n;
        if (done > kMaxInstaller) return false;
        if (!progress(done, total)) { cancelled = true; return false; }
        return true;
    }, info.size ? nullptr : &total);
    CloseHandle(file);

    if (cancelled) error.clear();
    else if (!written) error = L"Le disque est plein ou le fichier n'a pas pu être écrit.";
    else if (!ok) error = L"Le téléchargement a échoué. Vérifiez la connexion à Internet.";
    else if (info.size && done != info.size) error = L"Le fichier reçu est incomplet.";
    else if (!info.sha256.empty() && sha.Hex() != info.sha256) error = L"Le fichier reçu ne correspond pas à celui qui a été publié.";
    else return path;
    DeleteFileW(path.c_str());
    return {};
}

// Starts the installer without its wizard pages; it closes the applications, replaces the files
// and starts `relaunch` again.
bool RunInstaller(const std::wstring& path, const wchar_t* relaunch) {
    // kept open (readable) while the process is created: the file that was checked is the one that runs
    HANDLE hold = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (hold == INVALID_HANDLE_VALUE) return false;
    std::wstring command = L"\"" + path + L"\" /SILENT /NORESTART /RELAUNCH=" + relaunch;
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    CloseHandle(hold);
    if (!started) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// ------------------------------------------------------------------ download window

struct ProgressBar : ui::Control {
    float value = 0;        // 0..1
    void paint(ui::Canvas& c) override {
        c.fillRound(r, r.h / 2, ui::T.track);
        if (value > 0) c.fillRound({ r.x, r.y, std::max(r.h, r.w * std::min(1.0f, value)), r.h }, r.h / 2, ui::T.accent);
    }
    DWORD accRole() const override { return ROLE_SYSTEM_PROGRESSBAR; }
    std::wstring accValue() const override { return std::to_wstring((int)(value * 100)) + L" %"; }
};

struct DownloadView : ui::View {
    std::atomic<uint64_t> done{ 0 }, total{ 0 };
    std::atomic<int> state{ 0 };            // 0 running, 1 finished, 2 failed or cancelled
    std::atomic<bool> cancel{ false };
    ProgressBar* bar = nullptr;
    ui::Label* text = nullptr;

    DownloadView(ui::View* owner, const std::wstring& version) : ui::View(owner, L"Mise à jour", 400, 150, false) {
        label(L"Téléchargement de FluxOMT " + version + L"…", { 24, kBar + 4, 352, 22 }, ui::Font{ 13.0f, ui::Weight::Semibold });
        bar = add(new ProgressBar);
        bar->r = { 24, kBar + 36, 352, 6 };
        bar->accName = L"Téléchargement";
        text = label(L"", { 24, kBar + 48, 352, 20 }, ui::Font{ 12.0f, ui::Weight::Regular, true }, true);
        auto* stop = add(new ui::Button);
        stop->text = L"Annuler";
        stop->accName = L"Annuler";
        stop->r = { 400 - 24 - 90, kBar + 74, 90, 28 };
        stop->clicked = [this] { cancel = true; };
        canClose = [this] { cancel = true; return false; };       // closing the window cancels; the thread ends it
        setTimer(1, 100);
    }
    void onTimer(UINT_PTR) override {
        const uint64_t d = done, t = total;
        bar->value = t ? (float)((double)d / (double)t) : 0.0f;
        wchar_t buf[64];
        if (t) swprintf_s(buf, L"%.1f Mo sur %.1f Mo", d / 1048576.0, t / 1048576.0);
        else swprintf_s(buf, L"%.1f Mo", d / 1048576.0);
        for (wchar_t* p = buf; *p; p++) if (*p == L'.') *p = L',';
        text->text = buf;
        repaint();
        if (state) endModal(state);
    }
};

} // namespace

// ------------------------------------------------------------------ public

int CompareVersions(const std::wstring& a, const std::wstring& b) {
    auto parts = [](const std::wstring& s) {
        std::vector<int> v;
        size_t i = !s.empty() && (s[0] == L'v' || s[0] == L'V') ? 1 : 0;
        while (i < s.size()) {
            int n = 0;
            bool digits = false;
            while (i < s.size() && iswdigit(s[i])) { n = n * 10 + (s[i] - L'0'); i++; digits = true; }
            if (!digits) break;
            v.push_back(n);
            if (i < s.size() && s[i] == L'.') i++; else break;
        }
        return v;
    };
    std::vector<int> x = parts(a), y = parts(b);
    x.resize(std::max(x.size(), y.size()), 0);
    y.resize(x.size(), 0);
    for (size_t i = 0; i < x.size(); i++)
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return 0;
}

struct Updater::State {
    std::mutex mx;
    UpdateInfo info;
    std::atomic<bool> busy{ false };
};

Updater::Updater() : state_(std::make_shared<State>()) {}

void Updater::check(HWND window, UINT message, bool manual, int delayMs) {
    if (state_->busy.exchange(true)) return;
    // installers downloaded by earlier updates are not kept (one still running stays: it is locked)
    {
        wchar_t temp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, temp);
        const std::wstring folder = std::wstring(temp) + L"FluxOMT-Update";
        WIN32_FIND_DATAW fd;
        HANDLE find = FindFirstFileW((folder + L"\\FluxOMT-Setup-*.exe").c_str(), &fd);
        if (find != INVALID_HANDLE_VALUE) {
            do DeleteFileW((folder + L"\\" + fd.cFileName).c_str()); while (FindNextFileW(find, &fd));
            FindClose(find);
        }
        RemoveDirectoryW(folder.c_str());
    }
    // detached: a slow network must never hold the application back when it closes
    std::thread([state = state_, window, message, manual, delayMs] {
        SetThreadDescription(GetCurrentThread(), L"FluxOMT update check");
        if (delayMs > 0) Sleep(delayMs);
        UpdateInfo found;
        const UpdateResult result = CheckLatest(found);
        if (result != UpdateResult::Failed) PrefSet(L"lastCheck", std::to_wstring((long long)time(nullptr)));
        { std::lock_guard<std::mutex> lock(state->mx); state->info = std::move(found); }
        state->busy = false;
        PostMessageW(window, message, (WPARAM)result, manual ? 1 : 0);
    }).detach();
}

UpdateInfo Updater::info() const {
    std::lock_guard<std::mutex> lock(state_->mx);
    return state_->info;
}
bool Updater::busy() const { return state_->busy; }

bool Updater::AutomaticCheck() { return PrefGet(L"automatic", L"1") != L"0"; }
void Updater::SetAutomaticCheck(bool on) { PrefSet(L"automatic", on ? L"1" : L"0"); }
bool Updater::DueForAutomaticCheck() {
    if (!AutomaticCheck()) return false;
    const long long last = _wtoi64(PrefGet(L"lastCheck", L"0").c_str());
    return time(nullptr) - last > 24 * 3600 || last > time(nullptr);
}
std::wstring Updater::Skipped() { return PrefGet(L"skip", L""); }
void Updater::Skip(const std::wstring& version) { PrefSet(L"skip", version); }

bool OfferUpdate(ui::View* owner, const UpdateInfo& info, const wchar_t* relaunch, const std::wstring& note) {
    const bool installable = InstalledBySetup() && !info.url.empty();
    std::wstring text = L"Vous utilisez la version " FLUXOMT_VERSION_W L".";
    if (!info.notes.empty()) text += L"\n\n" + info.notes;
    if (!installable) text += L"\n\nCette copie n'a pas été installée par l'installateur : la mise à jour se télécharge depuis la page de la version.";
    else if (!note.empty()) text += L"\n\n" + note;
    bool skip = false;
    const int choice = ui::Alert(owner, L"FluxOMT " + info.version + L" est disponible", text,
                                 { L"Plus tard", installable ? L"Installer" : L"Ouvrir la page" }, 1,
                                 &skip, L"Ne plus me proposer cette version");
    if (choice != 1) {
        if (skip) Updater::Skip(info.version);
        return false;
    }
    if (!installable) {
        ShellExecuteW(nullptr, L"open", info.page.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return false;
    }

    std::wstring path, error;
    {
        DownloadView view(owner, info.version);
        view.total = info.size;
        std::thread worker([&] {
            path = Download(info, [&](uint64_t done, uint64_t total) {
                view.done = done; view.total = total;
                return !view.cancel.load();
            }, error);
            view.state = path.empty() ? 2 : 1;
        });
        view.runModal();
        view.cancel = true;         // the window was closed some other way: do not wait for the whole file
        worker.join();
    }
    if (path.empty()) {
        if (error.empty()) return false;        // cancelled
        if (ui::Alert(owner, L"La mise à jour n'a pas pu être téléchargée", error, { L"Fermer", L"Ouvrir la page" }, 1) == 1)
            ShellExecuteW(nullptr, L"open", info.page.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return false;
    }
    if (!RunInstaller(path, relaunch)) {
        ui::Alert(owner, L"L'installateur n'a pas pu être lancé", L"Le fichier téléchargé se trouve ici :\n" + path, { L"OK" });
        return false;
    }
    return true;
}
