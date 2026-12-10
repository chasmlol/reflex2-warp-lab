@echo off
rem Downloads only the NVIDIA / Reflex 2 files of THE FINALS (Steam app 2073850) into finals-reflex2\,
rem about 107 MB instead of the 90 GB game. THE FINALS must be in your Steam library; it does not
rem need to be installed. Sign-in is by QR code, so no password is typed anywhere.
setlocal

set "DD="
for /f "delims=" %%i in ('where DepotDownloader 2^>nul') do if not defined DD set "DD=%%i"
if not defined DD for /d %%d in ("%LOCALAPPDATA%\Microsoft\WinGet\Packages\SteamRE.DepotDownloader*") do if exist "%%d\DepotDownloader.exe" set "DD=%%d\DepotDownloader.exe"
if not defined DD (
    echo DepotDownloader was not found. Install it with:
    echo.
    echo     winget install SteamRE.DepotDownloader
    echo.
    echo then open a new terminal and run this script again.
    pause
    exit /b 1
)

rem Black-on-white console: the QR code only scans with normal polarity.
color F0
mode con: cols=110 lines=60
title Steam sign-in - scan with the Steam mobile app
echo Downloading only the NVIDIA / Reflex 2 files from THE FINALS.
echo Scan the QR code below with the Steam mobile app and approve the sign-in.
echo.
"%DD%" -app 2073850 -qr -filelist "%~dp0reflex2-files.txt" -dir "%~dp0..\finals-reflex2"
set "RC=%errorlevel%"
echo.
echo Finished with exit code %RC%.
pause
exit /b %RC%
