# Sets up MSVC 14.50 + ScopeCppSDK vc15 + CMake + Android SDK in the current PowerShell session.
$msvc = "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.50.35717"
$sdk  = "C:\Program Files\Microsoft Visual Studio\18\Community\SDK\ScopeCppSDK\vc15"
$cmake = "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"

if (-not (Test-Path "$msvc\bin\Hostx64\x64\cl.exe")) {
    throw "MSVC compiler not found at $msvc"
}
if (-not (Test-Path "$sdk\SDK\lib\kernel32.Lib")) {
    throw "Windows SDK libs not found at $sdk"
}

$env:PATH = "$msvc\bin\Hostx64\x64;$sdk\SDK\bin;$cmake;$env:PATH"
$env:LIB = "$msvc\lib\x64;$sdk\SDK\lib;$sdk\VC\lib"
$env:INCLUDE = "$msvc\include;$sdk\SDK\include\ucrt;$sdk\SDK\include\um;$sdk\SDK\include\shared"
$env:ANDROID_HOME = "$env:LOCALAPPDATA\Android\Sdk"
$env:ANDROID_SDK_ROOT = $env:ANDROID_HOME

Write-Host "Screenly Windows build environment initialized (MSVC 14.50 + ScopeCppSDK vc15 + CMake)."
