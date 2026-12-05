@echo off
rem Diagnostic FluxOMT : ecrit rapport.txt dans ce dossier et l ouvre. Ne modifie rien.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0diagnostic.ps1"
