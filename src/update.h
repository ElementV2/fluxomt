// FluxOMT - updates: looks for a newer release on GitHub and installs it.
//
// The usual scheme of desktop applications that publish on GitHub: ask the releases API for the
// latest release, compare its tag with the running version, and offer to install it. The
// installer attached to the release is downloaded over HTTPS, checked against the size and the
// SHA-256 the API publishes for it, run, and the application closes; the installer starts it
// again. A copy that was not installed by the installer (unzipped somewhere) is only shown the
// download page.
//
// Shared by FluxOMT and the Multiviewer. The preferences (automatic check, last check, version
// to skip) are in %APPDATA%\FluxOMT\update.ini, common to both.
#pragma once
#include "common.h"
#include <functional>
#include <memory>

namespace ui { class View; }

struct UpdateInfo {
    std::wstring version;       // "1.4.1"
    std::wstring notes;         // what the release says about itself (plain text, shortened)
    std::wstring page;          // the release's page
    std::wstring url;           // the installer; empty when the release has none
    uint64_t     size = 0;      // of the installer, in bytes
    std::string  sha256;        // of the installer, lower-case hexadecimal; empty when not published
};

enum class UpdateResult { UpToDate = 0, Available = 1, Failed = 2 };

// Checks in the background and posts `message` to `window` when done: wParam is the UpdateResult,
// lParam is 1 for a check the user asked for. One check at a time.
class Updater {
public:
    Updater();
    void check(HWND window, UINT message, bool manual, int delayMs = 0);
    UpdateInfo info() const;            // valid after UpdateResult::Available
    bool busy() const;

    // Preferences, shared by the two applications.
    static bool AutomaticCheck();
    static void SetAutomaticCheck(bool on);
    static bool DueForAutomaticCheck();     // enabled, and more than a day since the last one
    static std::wstring Skipped();          // the version the user chose to ignore
    static void Skip(const std::wstring& version);

private:
    struct State;
    std::shared_ptr<State> state_;
};

// Tells the user about `info` and, on request, downloads and starts the installer. Returns true
// when the installer was started: the application must then close at once. `relaunch` is the
// executable (name only) the installer starts again afterwards. `note`, when given, is added to
// the text (what installing now would interrupt).
bool OfferUpdate(ui::View* owner, const UpdateInfo& info, const wchar_t* relaunch, const std::wstring& note = L"");

// -1, 0, 1: a < b, a == b, a > b ("1.10.0" is newer than "1.9.3"; a leading "v" is ignored).
int CompareVersions(const std::wstring& a, const std::wstring& b);
