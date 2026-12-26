@echo off
title Bt-Bridge
cd /d "%~dp0"
if not exist ".venv\Scripts\python.exe" (
    echo Creating virtual environment...
    py -3.14 -m venv .venv
    .venv\Scripts\python.exe -m pip install -q -r requirements.txt
)
start "" ".venv\Scripts\pythonw.exe" server.py
