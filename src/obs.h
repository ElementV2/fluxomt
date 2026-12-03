// FluxOMT - detection of OBS Studio and installation of the official OMT plugin for it,
// so that the receiving side can be set up from this application in one click.
#pragma once
#include "common.h"

struct ObsInfo {
    bool installed = false;         // OBS Studio found on this PC
    std::wstring version;           // e.g. "32.2.2"; empty when it could not be read
    int  major = 0;
    bool compatible = false;        // the OMT plugin needs OBS 31 or newer (true when the version is unknown)
    bool pluginInstalled = false;   // both plugin files are present
    bool pluginCurrent = false;     // ... and they are exactly the ones shipped with this build
    bool running = false;           // OBS must be restarted to load a freshly installed plugin
};
ObsInfo DetectObs();

enum class PluginInstall { Done, Cancelled, FilesMissing, FilesAltered, ObsRunning, Failed };
struct PluginResult {
    PluginInstall status = PluginInstall::Failed;
    DWORD code = 0;                 // Win32 error, for the message shown on failure
};

// Installs omtplugin.dll + libvmx.dll into OBS's per-machine plugin folder. Always elevated
// (one UAC prompt): the folder is then owned by the administrators and writable by nobody else,
// because OBS loads code from it, also when OBS itself runs as administrator.
// Blocks until the elevated helper is done: call it from a worker thread.
PluginResult InstallObsPlugin(HWND owner);

// Entry point of the elevated helper ("FluxOMT.exe --install-obs-plugin"); returns the exit code.
int InstallObsPluginElevatedMain();

// Folder of FluxOMT.exe, without trailing separator.
std::wstring AppDir();
