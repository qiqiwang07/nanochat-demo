@echo off
chcp 65001 >nul
title 会思考的本地 AI
setlocal

rem ===== 路径配置 =====
set LLAMA=C:\Users\Lenovo\ai\llama.cpp\build\bin\llama-server.exe
set MODEL=C:\Users\Lenovo\ai\models\qwen7b\qwen2.5-7b-instruct-q4_k_m-00001-of-00002.gguf
set APPDIR=%~dp0
rem 从桌面快捷方式启动时 %~dp0 指向桌面，回退到安装目录
if not exist "%APPDIR%think.py" set APPDIR=C:\Users\Lenovo\ai\think-ai\
set PORT=8099

set PY=python
where python >nul 2>&1 || set PY=C:\Python314\python.exe

rem ===== 1. 推理服务 =====
curl -s -m 2 http://127.0.0.1:8080/health | findstr /C:"ok" >nul 2>&1
if errorlevel 1 (
    echo [1/3] 正在启动推理服务...
    start "llama-server" /min "%LLAMA%" -m "%MODEL%" --host 127.0.0.1 --port 8080 -c 8192 -t 20
) else (
    echo [1/3] 推理服务已在运行，复用
)

rem ===== 2. 等待模型加载 =====
echo [2/3] 等待模型加载（首次约 5~20 秒）...
set /a n=0
:wait
curl -s -m 2 http://127.0.0.1:8080/health | findstr /C:"ok" >nul 2>&1
if not errorlevel 1 goto ready
set /a n+=1
if %n% gtr 60 goto fail
timeout /t 2 >nul
goto wait

:ready
rem ===== 3. 网页 =====
echo [3/3] 打开界面...
start "think-web" "%PY%" "%APPDIR%think.py" serve --port %PORT%
timeout /t 3 >nul
start "" http://127.0.0.1:%PORT%
exit /b 0

:fail
echo.
echo 模型加载超时。看一眼标题为 llama-server 的那个窗口里的红色报错。
pause
exit /b 1
