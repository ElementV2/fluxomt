@echo off
rem Lance FluxOMT avec le journal detaille de la mesure de synchro (ecrit a cote de ce fichier).
tasklist /fi "imagename eq FluxOMT.exe" | find /i "FluxOMT.exe" >nul
if not errorlevel 1 (
  echo FluxOMT est deja ouvert : quittez-le d abord ^(icone pres de l horloge, puis Quitter^), puis relancez ce fichier.
  pause
  exit /b
)
set "EXE=%LOCALAPPDATA%\Programs\FluxOMT\FluxOMT.exe"
if not exist "%EXE%" (
  echo FluxOMT n est pas installe a l endroit habituel : %EXE%
  pause
  exit /b
)
set "FLUXOMT_SYNC_LOG=%~dp0synchro-%COMPUTERNAME%.txt"
echo === %DATE% %TIME% >> "%FLUXOMT_SYNC_LOG%"
start "" "%EXE%"
