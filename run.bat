@echo off
title Bt-Bridge - Dual Earbud Audio Bridge
cd /d "%~dp0"
if not exist ".venv\Scripts\python.exe" (
    echo Creating virtual environment...
    py -3.14 -m venv .venv
    .venv\Scripts\python.exe -m pip install -q PyAudioWPatch numpy
)
start "" "http://localhost:8765"
.venv\Scripts\python.exe server.py
pause
