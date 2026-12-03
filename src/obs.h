// FluxOMT - detection of OBS Studio and installation of the official OMT plugin for it,
// so that the receiving side can be set up from this application in one click.
#pragma once
#include "common.h"

struct ObsInfo {
    bool installed = false;         // OBS Studio found on this PC
    std::wstring version;           // e.g. "32.2.2"
    int  major = 0;
    bool compatible = false;        // the OMT plugin needs OBS 31 or newer
    bool pluginInstalled = false;
    bool running = false;           // OBS must be restarted to load a freshly installed plugin
};
ObsInfo DetectObs();

enum class PluginInstall { Done, Cancelled, FilesMissing, ObsLocksFile, Failed };

// Copies omtplugin.dll + libvmx.dll into OBS's per-machine plugin folder. When the folder is not
// writable, relaunches this executable elevated (one UAC prompt) to finish the copy.
PluginInstall InstallObsPlugin(HWND owner);

// Entry point of the elevated helper ("FluxOMT.exe --install-obs-plugin"); returns the exit code.
int InstallObsPluginElevatedMain();
