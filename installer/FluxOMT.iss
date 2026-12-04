; FluxOMT - installer (Inno Setup 6).
; Built by:  .\build.ps1 -Installer      (ISCC /DAppVersion=x.y.z installer\FluxOMT.iss)
; Output:    build\installer\FluxOMT-Setup-x.y.z.exe, the file attached to a GitHub release.
;
; Installs for the current user by default (no administrator rights, so the application can
; update itself); "for all users" remains possible from the first dialog.
; The application updates itself by running this installer with
;   /SILENT /NORESTART /RELAUNCH=FluxOMT.exe
; which closes the running applications, replaces the files and starts the named one again.

#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
; where the files to install are, and where the installer goes (overridden for tests)
#ifndef SourceDir
  #define SourceDir "..\dist"
#endif
#ifndef OutputDir
  #define OutputDir "..\build\installer"
#endif

[Setup]
; identifies the application across versions: never change it
AppId={{91DB2032-9CB8-4748-A370-13C5A0E882A9}
AppName=FluxOMT
AppVersion={#AppVersion}
AppVerName=FluxOMT {#AppVersion}
AppPublisher=FluxOMT
AppPublisherURL=https://github.com/ElementV2/fluxomt
AppSupportURL=https://github.com/ElementV2/fluxomt/issues
AppUpdatesURL=https://github.com/ElementV2/fluxomt/releases
VersionInfoVersion={#AppVersion}
DefaultDirName={autopf}\FluxOMT
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
OutputDir={#OutputDir}
OutputBaseFilename=FluxOMT-Setup-{#AppVersion}
SetupIconFile=..\src\app.ico
UninstallDisplayIcon={app}\FluxOMT.exe
UninstallDisplayName=FluxOMT
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
; the running applications are closed before their files are replaced
CloseApplications=yes
RestartApplications=no

[Languages]
Name: "french"; MessagesFile: "compiler:Languages\French.isl"
Name: "english"; MessagesFile: "compiler:Default.isl"

[CustomMessages]
french.MultiviewerDesktopIcon=Créer une icône du Multiviewer sur le bureau
english.MultiviewerDesktopIcon=Create a desktop shortcut for the Multiviewer

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked
Name: "desktopiconmv"; Description: "{cm:MultiviewerDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#SourceDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\FluxOMT"; Filename: "{app}\FluxOMT.exe"
Name: "{autoprograms}\FluxOMT Multiviewer"; Filename: "{app}\FluxOMTMultiviewer.exe"
Name: "{autodesktop}\FluxOMT"; Filename: "{app}\FluxOMT.exe"; Tasks: desktopicon
Name: "{autodesktop}\FluxOMT Multiviewer"; Filename: "{app}\FluxOMTMultiviewer.exe"; Tasks: desktopiconmv

[Registry]
; "Lancer FluxOMT au démarrage de Windows" (set by the application): gone with the application
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueName: "FluxOMT"; ValueType: none; Flags: uninsdeletevalue dontcreatekey

[Run]
; installed by hand: offer to start it
Filename: "{app}\FluxOMT.exe"; Description: "{cm:LaunchProgram,FluxOMT}"; Flags: nowait postinstall skipifsilent
; update started by the application: start again the one that asked
Filename: "{app}\{code:RelaunchName}"; Flags: nowait; Check: ShouldRelaunch

[Code]
// The executable named by /RELAUNCH=, only if it is one of ours.
function RelaunchName(Param: String): String;
var
  Name: String;
begin
  Name := ExpandConstant('{param:RELAUNCH|}');
  if (CompareText(Name, 'FluxOMT.exe') = 0) or (CompareText(Name, 'FluxOMTMultiviewer.exe') = 0) then
    Result := Name
  else
    Result := '';
end;

function ShouldRelaunch: Boolean;
begin
  Result := WizardSilent and (RelaunchName('') <> '');
end;
